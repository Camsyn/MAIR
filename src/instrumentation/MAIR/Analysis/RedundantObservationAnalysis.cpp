#include "MAIR/Analysis/RedundantObservationAnalysis.h"

#include "llvm/ADT/SCCIterator.h"
#include "llvm/ADT/SmallVector.h"

using namespace llvm;

namespace mair {

AnalysisKey RedundantObservationAnalysis::Key;

// Edges that iterate a cycle beyond this many distinct ones stay closed.
static constexpr unsigned MaxTrackedCycles = 63;

uint64_t RedundantObservationInfo::closedCycles(const Observation &Obs) const {
  uint64_t Closed = 0;
  for (unsigned I = 0; I < IteratedCycles.size(); ++I)
    if (!Obs.isInvariantIn(*IteratedCycles[I]))
      Closed |= uint64_t(1) << I;
  return Closed;
}

RedundantObservationInfo::Restrictions
RedundantObservationInfo::restrictions(const Observation &Obs) const {
  unsigned Profiles = RestrictedProfiles
                          ? (1u << Obs.getBarrierProfile()) & RestrictedProfiles
                          : 0;
  if (MarkedSlots.empty())
    return {Profiles, nullptr};
  const Value *Root = Obs.getBoundedAllocationRoot();
  if (!Root)
    return {Profiles | LifetimeRestriction, nullptr};
  return {Profiles, MarkedSlots.contains(Root) ? Root : nullptr};
}

bool RedundantObservationInfo::hasSlotPath(unsigned Source, unsigned Target,
                                           uint64_t Closed, unsigned Profiles,
                                           const Value *Slot,
                                           const Reachability &Reach) const {
  SmallVector<unsigned, 16> Queue{Target};
  SmallDenseSet<unsigned, 16> Seen;
  Seen.insert(Target);
  for (size_t Next = 0; Next < Queue.size(); ++Next) {
    for (const EnabledEdge &Edge : Predecessors[Queue[Next]]) {
      if (!Edge.isOpen(Closed, Profiles) ||
          llvm::is_contained(Edge.LifetimeSlots, Slot))
        continue;
      if (Edge.From == Source)
        return true;
      if (Seen.insert(Edge.From).second &&
          Reach.sourcesFor(Edge.From).test(Source))
        Queue.push_back(Edge.From);
    }
  }
  return false;
}

const Observation *RedundantObservationInfo::findWitness(
    const Observation &Obs,
    const DenseSet<const Observation *> &ExcludedSources,
    ScalarEvolution *SE) const {
  if (!Obs.isDeletable() || Obs.getMemoryObject().getNumUses() < 2)
    return nullptr;
  const uint64_t Closed = closedCycles(Obs);
  const unsigned TargetIndex = PointIndex.find(Obs.getParent())->second;
  const Restrictions TargetRestrictions = restrictions(Obs);
  const unsigned Profiles = TargetRestrictions.Profiles;
  const ProgramPoint *Target = Obs.getParent();
  const Reachability &Reach = getReachability(Closed, Profiles);
  const unsigned Component = Reach.ComponentOf[TargetIndex];
  const SparseBitVector<> &Sources = Reach.ReachingSources[Component];
  if (Sources.empty())
    return nullptr;
  auto Covers = [&](const Observation &Source, unsigned SourceIndex) {
    if (ExcludedSources.contains(&Source) || !Source.covers(Obs, SE).isFull() ||
        (closedCycles(Source) & ~Closed) != 0)
      return false;
    const unsigned Both = Profiles | restrictions(Source).Profiles;
    const Reachability &Joint =
        Both == Profiles ? Reach : getReachability(Closed, Both);
    if (Both != Profiles && !Joint.sourcesFor(TargetIndex).test(SourceIndex))
      return false;
    return !TargetRestrictions.MarkedSlot || (Both & LifetimeRestriction) ||
           hasSlotPath(SourceIndex, TargetIndex, Closed, Both,
                       TargetRestrictions.MarkedSlot, Joint);
  };

  // A witness is an observation of the same memory object at a reaching
  // program point. Enumerate whichever of the two sets is smaller: a hot
  // object can have thousands of uses that do not reach Target, and Target
  // can be reached by thousands of observations of other objects.
  const MemoryObject &Object = Obs.getMemoryObject();
  if (Reach.NumReachingObservations[Component] < Object.getNumUses()) {
    for (unsigned SourceIndex : Sources) {
      const ProgramPoint *SourcePoint = Points[SourceIndex];
      if (SourcePoint == Target)
        continue;
      for (const Observation &Source : *SourcePoint)
        if (&Source.getMemoryObject() == &Object && Covers(Source, SourceIndex))
          return &Source;
    }
    return nullptr;
  }
  // The use-list also holds observations of other scopes, which have no
  // index here.
  for (const Observation &Source : Object.users()) {
    const ProgramPoint *SourcePoint = Source.getParent();
    if (SourcePoint == Target)
      continue;
    auto It = PointIndex.find(SourcePoint);
    if (It != PointIndex.end() && Sources.test(It->second) &&
        Covers(Source, It->second))
      return &Source;
  }
  return nullptr;
}

namespace {

// A program point in the graph of enabled edges, with the edges reversed.
struct ReachNode {
  SmallVector<ReachNode *, 4> Preds;
};

} // namespace

} // namespace mair

namespace llvm {

template <> struct GraphTraits<mair::ReachNode *> {
  using NodeRef = mair::ReachNode *;
  using ChildIteratorType = SmallVectorImpl<mair::ReachNode *>::iterator;

  static NodeRef getEntryNode(NodeRef Node) { return Node; }
  static ChildIteratorType child_begin(NodeRef Node) {
    return Node->Preds.begin();
  }
  static ChildIteratorType child_end(NodeRef Node) { return Node->Preds.end(); }
};

} // namespace llvm

namespace mair {

namespace {

// PostDom coverage compares two uses of a value that dominates both. The
// value can denote different addresses when its definition and the earlier
// use are in one loop and the later use is outside that loop:
//
//   loop:
//     %p = getelementptr i32, ptr %base, i64 %i
//     %v = load i32, ptr %p        ; iteration 0 reads base[0]
//   exit:
//     %last = load i32, ptr %p     ; reads base[n-1]
//
// A PostDom edge may connect their program points. The observations are
// redundant only when both points are in the same loop. Two blocks outside
// every loop also match.
bool sameLoopForPostDom(const ProgramPoint &From, const ProgramPoint &To,
                        const llvm::LoopInfo &LI) {
  const BasicBlock *FromBB = From.getBasicBlock();
  const BasicBlock *ToBB = To.getBasicBlock();
  if (!FromBB || !ToBB)
    return false;
  return LI.getLoopFor(FromBB) == LI.getLoopFor(ToBB);
}

bool canPropagate(const MAIRGraph &G, const ProgramPoint &From,
                  const ProgramPointEdge &Edge) {
  // Some unit-test graphs are built without analyses. A graph that has no
  // LoopInfo keeps the previous coverage rule.
  return Edge.getKind() != PPEdgeKind::PostDom || !G.hasLoopInfo() ||
         sameLoopForPostDom(From, Edge.getNode(), G.getLoopInfo());
}

} // namespace

RedundantObservationInfo
RedundantObservationAnalysis::run(MAIRGraph &G, MAIRGraphAnalysisManager &) {
  RedundantObservationInfo Result;
  const unsigned NumPoints = G.size();
  unsigned Index = 0;
  Result.Points.reserve(NumPoints);
  for (const ProgramPoint &PP : G) {
    Result.PointIndex[&PP] = Index++;
    Result.Points.push_back(&PP);
  }

  Result.IsSource.resize(NumPoints);
  Result.Predecessors.resize(NumPoints);
  Index = 0;
  for (const ProgramPoint &PP : G) {
    // A guarded program point may not execute, so it cannot be a witness.
    if (PP.hasAlwaysGuard() && !PP.empty())
      Result.IsSource.set(Index);
    for (const ProgramPointEdge &Edge : PP.children()) {
      if (Edge.getBarrierKind() == BarrierKind::Always)
        continue;
      const BarrierSummary &Summary = Edge.getBarrierKind();
      unsigned BlockedProfiles = static_cast<unsigned>(Summary.Profiles);
      Result.MotionRestrictedProfiles |= BlockedProfiles;
      if (!Summary.LifetimeSlots.empty())
        Result.MotionRestrictedProfiles |=
            RedundantObservationInfo::LifetimeRestriction;
      if (!canPropagate(G, PP, Edge))
        continue;
      uint64_t Closed = 0;
      if (const Cycle *Iterated = Edge.getIteratedCycle()) {
        auto It = find(Result.IteratedCycles, Iterated);
        const unsigned CycleIndex = It - Result.IteratedCycles.begin();
        if (It == Result.IteratedCycles.end()) {
          if (CycleIndex >= MaxTrackedCycles)
            continue;
          Result.IteratedCycles.push_back(Iterated);
        }
        Closed = uint64_t(1) << CycleIndex;
      }
      Result.RestrictedProfiles |= BlockedProfiles;
      if (!Summary.LifetimeSlots.empty()) {
        BlockedProfiles |= RedundantObservationInfo::LifetimeRestriction;
        Result.MarkedSlots.insert(Summary.LifetimeSlots.begin(),
                                  Summary.LifetimeSlots.end());
      }
      Result.Predecessors[Result.PointIndex.lookup(&Edge.getNode())].push_back(
          {Index, BlockedProfiles, Closed, Summary.LifetimeSlots});
    }
    ++Index;
  }

  return Result;
}

const RedundantObservationInfo::Reachability &
RedundantObservationInfo::getReachability(uint64_t Closed,
                                          unsigned Profiles) const {
  auto [It, Inserted] = Cache.try_emplace({Closed, Profiles});
  Reachability &Reach = It->second;
  if (!Inserted)
    return Reach;
  const unsigned NumPoints = Points.size();
  // The extra node precedes every program point in the reversed graph, so
  // one traversal from it visits all of them.
  std::vector<ReachNode> Nodes(NumPoints + 1);
  ReachNode &Root = Nodes[NumPoints];
  for (unsigned Point = 0; Point < NumPoints; ++Point) {
    for (const EnabledEdge &Edge : Predecessors[Point])
      if (Edge.isOpen(Closed, Profiles))
        Nodes[Point].Preds.push_back(&Nodes[Edge.From]);
    Root.Preds.push_back(&Nodes[Point]);
  }

  // Components of the reversed graph come out with predecessors first, so
  // the set of every predecessor outside a component is final when read.
  Reach.ComponentOf.assign(NumPoints, 0);
  for (auto SCC = scc_begin(&Root); !SCC.isAtEnd(); ++SCC) {
    if (SCC->front() == &Root)
      continue;
    const unsigned Component = Reach.ReachingSources.size();
    for (const ReachNode *Node : *SCC)
      Reach.ComponentOf[Node - Nodes.data()] = Component;

    SparseBitVector<> Sources;
    const bool HasCycle = SCC.hasCycle();
    for (const ReachNode *Node : *SCC) {
      const unsigned Point = Node - Nodes.data();
      // A local observation becomes available only after its program
      // point, so a program point reaches itself only around a cycle.
      if (HasCycle && IsSource.test(Point))
        Sources.set(Point);
      for (const ReachNode *PredNode : Node->Preds) {
        const unsigned Pred = PredNode - Nodes.data();
        const unsigned PredComponent = Reach.ComponentOf[Pred];
        if (PredComponent == Component)
          continue;
        Sources |= Reach.ReachingSources[PredComponent];
        if (IsSource.test(Pred))
          Sources.set(Pred);
      }
    }
    unsigned NumObservations = 0;
    for (unsigned Source : Sources)
      NumObservations += Points[Source]->size();
    Reach.NumReachingObservations.push_back(NumObservations);
    Reach.ReachingSources.push_back(std::move(Sources));
  }
  return Reach;
}

} // namespace mair
