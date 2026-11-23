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

BarrierRestriction
RedundantObservationInfo::restrictionOf(const Observation &Obs) const {
  BarrierRestriction Restriction = Obs.getBarrierRestriction();
  Restriction.Blocked &= EdgeCauses;
  // Only a fact that some edge carries and that blocks can stop an object.
  switch (Restriction.Facts) {
  case FactScope::None:
    break;
  case FactScope::All:
    if (EdgeFactSlots.empty() && !EdgeHasUnnamedFact)
      Restriction.Facts = FactScope::None;
    break;
  case FactScope::OwnSlot:
    if (!EdgeFactSlots.contains(Restriction.Slot) &&
        !(Restriction.UnnamedFactsRestrict && EdgeHasUnnamedFact))
      Restriction.Facts = FactScope::None;
    break;
  }
  return Restriction;
}

RedundantObservationInfo::RelationKey
RedundantObservationInfo::relationKey(const Observation &Obs) const {
  BarrierRestriction Restriction = restrictionOf(Obs);
  const bool OwnSlot = Restriction.Facts == FactScope::OwnSlot;
  return {closedCycles(Obs), static_cast<uint8_t>(Restriction.Blocked),
          static_cast<uint8_t>(Restriction.Facts),
          OwnSlot ? Restriction.Slot : nullptr,
          OwnSlot && Restriction.UnnamedFactsRestrict};
}

// Only a deletable observation can be covered, and only by another
// observation of its memory object.
static bool mayBeCovered(const Observation &Obs) {
  return Obs.isDeletable() && Obs.getMemoryObject().getNumUses() >= 2;
}

bool RedundantObservationInfo::isCovered(
    const Observation &Obs,
    const DenseSet<const Observation *> &ExcludedSources,
    ScalarEvolution *SE) const {
  if (!mayBeCovered(Obs))
    return false;
  const ProgramPoint *Target = Obs.getParent();
  // Obs is reached along the edges open to it. A witness that names the same
  // bytes through the same values is invariant in the same cycles. A witness
  // at a constant distance through other values (SE) may not be, so it must
  // not be closed in a cycle that Obs is open in.
  const RelationKey Key = relationKey(Obs);
  const uint64_t Closed = std::get<0>(Key);
  auto RelationIt = Relations.find(Key);
  assert(RelationIt != Relations.end() &&
         "the analysis computes the relation of every coverable observation");
  const Reachability &Reach = RelationIt->second;
  const unsigned Component = Reach.ComponentOf[PointIndex.find(Target)->second];
  const SparseBitVector<> &Sources = Reach.ReachingSources[Component];
  if (Sources.empty())
    return false;
  auto Covers = [&](const Observation &Source) {
    return !ExcludedSources.contains(&Source) &&
           Source.covers(Obs, SE).isFull() &&
           (closedCycles(Source) & ~Closed) == 0;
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
        if (&Source.getMemoryObject() == &Object && Covers(Source))
          return true;
    }
    return false;
  }
  // The use-list also holds observations of other scopes, which have no
  // index here.
  for (const Observation &Source : Object.users()) {
    const ProgramPoint *SourcePoint = Source.getParent();
    if (SourcePoint == Target)
      continue;
    auto It = PointIndex.find(SourcePoint);
    if (It != PointIndex.end() && Sources.test(It->second) && Covers(Source))
      return true;
  }
  return false;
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
      const BarrierSummary &Barrier = Edge.getBarrier();
      if (Barrier.isAlways() || !canPropagate(G, PP, Edge))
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
      Result.EdgeCauses |= Barrier.getCauses();
      for (const BarrierFact &Fact : Barrier.getFacts()) {
        if (Fact.State == FactState::Clear)
          continue;
        if (Fact.Slot)
          Result.EdgeFactSlots.insert(Fact.Slot);
        else
          Result.EdgeHasUnnamedFact = true;
      }
      Result.Predecessors[Result.PointIndex.lookup(&Edge.getNode())].push_back(
          {Index, Closed, Barrier});
    }
    ++Index;
  }

  for (const ProgramPoint &PP : G)
    for (const Observation &Obs : PP) {
      if (!mayBeCovered(Obs))
        continue;
      RedundantObservationInfo::RelationKey Key = Result.relationKey(Obs);
      if (auto [It, Inserted] = Result.Relations.try_emplace(Key); Inserted)
        It->second = Result.computeReachability(std::get<0>(Key),
                                                Result.restrictionOf(Obs));
    }
  return Result;
}

RedundantObservationInfo::Reachability
RedundantObservationInfo::computeReachability(
    uint64_t Closed, const BarrierRestriction &Restriction) const {
  Reachability Reach;
  const unsigned NumPoints = Points.size();
  // The extra node precedes every program point in the reversed graph, so
  // one traversal from it visits all of them.
  std::vector<ReachNode> Nodes(NumPoints + 1);
  ReachNode &Root = Nodes[NumPoints];
  for (unsigned Point = 0; Point < NumPoints; ++Point) {
    for (const EnabledEdge &Edge : Predecessors[Point])
      if (!(Edge.ClosedCycle & Closed) && Restriction.admits(Edge.Barrier))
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
