#include "MAIR/Analysis/RedundantObservationAnalysis.h"
#include "MAIR/Analysis/SymbolicRangeOracle.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/MathExtras.h"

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
  // Only an edge that carries a fact can stop the object.
  Restriction.FactsRestrict &= EdgeHasFacts;
  return Restriction;
}

RedundantObservationInfo::RelationKey
RedundantObservationInfo::relationKey(const Observation &Obs) const {
  BarrierRestriction Restriction = restrictionOf(Obs);
  return {closedCycles(Obs), static_cast<uint8_t>(Restriction.Blocked),
          Restriction.FactsRestrict};
}

// Only a deletable observation can be covered, and only by another
// observation of its memory object.
static bool mayBeCovered(const Observation &Obs) {
  return Obs.isDeletable() && Obs.getMemoryObject().getNumUses() >= 2;
}

const RedundantObservationInfo::Reachability *
RedundantObservationInfo::findRelation(const RelationKey &Key) const {
  for (const auto &[EntryKey, Reach] : Relations)
    if (EntryKey == Key)
      return &Reach;
  return nullptr;
}

bool RedundantObservationInfo::isCovered(
    const Observation &Obs,
    const SmallPtrSetImpl<const Observation *> &ExcludedSources,
    ScalarEvolution *SE, SymbolicRangeOracle *Oracle) const {
  if (!mayBeCovered(Obs))
    return false;
  const ProgramPoint *Target = Obs.getParent();
  // Obs is reached along the edges open to it. A witness that names the same
  // bytes through the same values is invariant in the same cycles. A witness
  // at a constant distance through other values (SE) may not be, so it must
  // not be closed in a cycle that Obs is open in.
  const RelationKey Key = relationKey(Obs);
  const uint64_t Closed = std::get<0>(Key);
  const Reachability *ReachPtr = findRelation(Key);
  assert(ReachPtr &&
         "the analysis computes the relation of every coverable observation");
  const Reachability &Reach = *ReachPtr;
  const unsigned Component = Reach.ComponentOf[PointIndex.find(Target)->second];
  if (Reach.NumReachingObservations[Component] == 0)
    return false;

  const bool TargetConcrete = Obs.hasConcreteRange();
  unsigned SymbolicProbes = 0;
  const unsigned MaxSymbolicProbes =
      Oracle ? Oracle->getBudget().MaxCandidatesPerTarget : 0;

  auto Covers = [&](const Observation &Source) {
    // 1. Cheapest metadata & cycle-invariance filters run before any range or
    // symbolic solver query.
    if (ExcludedSources.contains(&Source) ||
        Source.getLevel() < Obs.getLevel() ||
        (closedCycles(Source) & ~Closed) != 0)
      return false;
    // 2. Concrete-vs-concrete fast path never touches SymbolicRangeOracle.
    if (TargetConcrete && Source.hasConcreteRange())
      return Source.covers(Obs).isFull();
    if (!Oracle)
      return Source.covers(Obs, SE).isFull();
    if (SymbolicProbes >= MaxSymbolicProbes)
      return Source.covers(Obs, SE).isFull();
    ++SymbolicProbes;
    return Oracle->covers(Source, Obs, &Target->getAnchor());
  };

  // A witness is an observation of the same memory object at a reaching
  // program point. Enumerate whichever of the two sets is smaller: a hot
  // object can have thousands of uses that do not reach Target, and Target
  // can be reached by thousands of observations of other objects.
  const MemoryObject &Object = Obs.getMemoryObject();
  if (Reach.NumReachingObservations[Component] < Object.getNumUses()) {
    const uint64_t *Words = Reach.componentBits(Component);
    for (unsigned W = 0; W < Reach.WordsPerComponent; ++W) {
      uint64_t Bits = Words[W];
      while (Bits) {
        const unsigned Bit = llvm::countr_zero(Bits);
        Bits &= Bits - 1;
        const unsigned SourceIndex = (W << 6) + Bit;
        const ProgramPoint *SourcePoint = Points[SourceIndex];
        if (SourcePoint == Target)
          continue;
        for (const Observation &Source : *SourcePoint)
          if (&Source.getMemoryObject() == &Object && Covers(Source))
            return true;
      }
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
    if (It != PointIndex.end() && Reach.reaches(Component, It->second) &&
        Covers(Source))
      return true;
  }
  return false;
}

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
  bool HasCoverable = false;
  for (const ProgramPoint &PP : G) {
    if (llvm::any_of(PP, mayBeCovered)) {
      HasCoverable = true;
      break;
    }
  }
  if (!HasCoverable)
    return Result;

  // 1. Assign a dense index to every program point in the scope.
  const unsigned NumPoints = G.size();
  unsigned Index = 0;
  Result.PointIndex.reserve(NumPoints);
  Result.Points.reserve(NumPoints);
  for (const ProgramPoint &PP : G) {
    Result.PointIndex[&PP] = Index++;
    Result.Points.push_back(&PP);
  }

  // 2. Record witness-eligible sources and reverse enabled coverage edges.
  Result.IsSource.resize(NumPoints);
  Result.Predecessors.resize(NumPoints);
  Index = 0;
  for (const ProgramPoint &PP : G) {
    // A guarded program point may not execute, so it cannot be a witness.
    if (PP.hasAlwaysGuard() && !PP.empty())
      Result.IsSource.set(Index);
    for (const ProgramPointEdge &Edge : PP.children()) {
      const BarrierSummary Barrier = Edge.getBarrier();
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
      Result.EdgeHasFacts |= Barrier.hasFact();
      Result.Predecessors[Result.PointIndex.lookup(&Edge.getNode())].push_back(
          {Index, Closed, Barrier});
    }
    ++Index;
  }

  // 3. Compute per-relation source reachability for coverable observations.
  for (const ProgramPoint &PP : G)
    for (const Observation &Obs : PP) {
      if (!mayBeCovered(Obs))
        continue;
      RedundantObservationInfo::RelationKey Key = Result.relationKey(Obs);
      if (!Result.findRelation(Key))
        Result.Relations.emplace_back(
            Key, Result.computeReachability(std::get<0>(Key),
                                            Result.restrictionOf(Obs)));
    }
  return Result;
}

RedundantObservationInfo::Reachability
RedundantObservationInfo::computeReachability(
    uint64_t Closed, const BarrierRestriction &Restriction) const {
  Reachability Reach;
  const unsigned NumPoints = Points.size();
  const unsigned WordsPerComp = (NumPoints + 63) / 64;
  Reach.WordsPerComponent = WordsPerComp;
  Reach.ComponentOf.assign(NumPoints, 0);
  if (NumPoints == 0)
    return Reach;

  auto IsOpen = [&](const EnabledEdge &Edge) {
    return !(Edge.ClosedCycle & Closed) && Restriction.admits(Edge.Barrier);
  };

  // 1. Condense strongly connected components of the reversed open-edge graph
  // via iterative Tarjan DFS, emitting predecessor components first.
  std::vector<unsigned> DFN(NumPoints, 0);
  std::vector<unsigned> Low(NumPoints, 0);
  BitVector OnStack(NumPoints);
  SmallVector<unsigned, 64> TarjanStack;
  struct Frame {
    unsigned Node;
    unsigned NextEdge;
  };
  SmallVector<Frame, 64> CallStack;
  SmallVector<unsigned, 8> SCCNodes;
  unsigned NextDFN = 1;

  for (unsigned Root = 0; Root < NumPoints; ++Root) {
    if (DFN[Root] != 0)
      continue;
    DFN[Root] = Low[Root] = NextDFN++;
    TarjanStack.push_back(Root);
    OnStack.set(Root);
    CallStack.push_back({Root, 0});

    while (!CallStack.empty()) {
      const unsigned Node = CallStack.back().Node;
      unsigned EdgeIdx = CallStack.back().NextEdge;
      const auto &Edges = Predecessors[Node];
      while (EdgeIdx < Edges.size() && !IsOpen(Edges[EdgeIdx]))
        ++EdgeIdx;

      if (EdgeIdx < Edges.size()) {
        CallStack.back().NextEdge = EdgeIdx + 1;
        const unsigned Succ = Edges[EdgeIdx].From;
        if (DFN[Succ] == 0) {
          DFN[Succ] = Low[Succ] = NextDFN++;
          TarjanStack.push_back(Succ);
          OnStack.set(Succ);
          CallStack.push_back({Succ, 0});
        } else if (OnStack.test(Succ)) {
          Low[Node] = std::min(Low[Node], DFN[Succ]);
        }
        continue;
      }

      CallStack.pop_back();
      if (!CallStack.empty()) {
        const unsigned Parent = CallStack.back().Node;
        Low[Parent] = std::min(Low[Parent], Low[Node]);
      }

      if (Low[Node] != DFN[Node])
        continue;

      // 2. Pop one completed SCC and propagate reaching source bitsets.
      SCCNodes.clear();
      while (true) {
        const unsigned Member = TarjanStack.pop_back_val();
        OnStack.reset(Member);
        SCCNodes.push_back(Member);
        if (Member == Node)
          break;
      }

      const unsigned Component = Reach.NumReachingObservations.size();
      for (unsigned Member : SCCNodes)
        Reach.ComponentOf[Member] = Component;

      bool HasCycle = SCCNodes.size() > 1;
      if (!HasCycle) {
        for (const EnabledEdge &Edge : Predecessors[Node])
          if (Edge.From == Node && IsOpen(Edge)) {
            HasCycle = true;
            break;
          }
      }

      const size_t BitOffset = static_cast<size_t>(Component) * WordsPerComp;
      Reach.ReachingBits.resize(BitOffset + WordsPerComp, 0);
      for (unsigned Point : SCCNodes) {
        if (HasCycle && IsSource.test(Point))
          Reach.ReachingBits[BitOffset + (Point >> 6)] |= 1ULL << (Point & 63);
        for (const EnabledEdge &Edge : Predecessors[Point]) {
          if (!IsOpen(Edge))
            continue;
          const unsigned Pred = Edge.From;
          const unsigned PredComponent = Reach.ComponentOf[Pred];
          if (PredComponent == Component)
            continue;
          const size_t PredOffset =
              static_cast<size_t>(PredComponent) * WordsPerComp;
          for (unsigned W = 0; W < WordsPerComp; ++W)
            Reach.ReachingBits[BitOffset + W] |=
                Reach.ReachingBits[PredOffset + W];
          if (IsSource.test(Pred))
            Reach.ReachingBits[BitOffset + (Pred >> 6)] |= 1ULL << (Pred & 63);
        }
      }

      unsigned NumObservations = 0;
      for (unsigned W = 0; W < WordsPerComp; ++W) {
        uint64_t Bits = Reach.ReachingBits[BitOffset + W];
        while (Bits) {
          const unsigned Bit = llvm::countr_zero(Bits);
          Bits &= Bits - 1;
          NumObservations += Points[(W << 6) + Bit]->size();
        }
      }
      Reach.NumReachingObservations.push_back(NumObservations);
    }
  }
  return Reach;
}

} // namespace mair
