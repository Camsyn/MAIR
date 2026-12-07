#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"
#include "MAIR/Transforms/TransformUtils.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

#define DEBUG_TYPE "mair-common-observation-motion"

STATISTIC(NumHoistedObservations,
          "Number of observations hoisted by common observation motion");
STATISTIC(NumInputObservations,
          "Number of observations entering common observation motion");
STATISTIC(NumSunkObservations,
          "Number of observations sunk by common observation motion");

namespace mair {

namespace {

Observation *findCommonObservation(ProgramPoint &PP,
                                   const Observation &Needle) {
  const AbstractAccess &Bounds = *Needle.getContiguousRegion();
  if (!Bounds.hasSizeExpr())
    return findEquivalentMovableObservation(PP, Needle);
  for (Observation &Other : PP) {
    const AbstractAccess *Access = Other.getContiguousRegion();
    if (Access && haveCompatibleMotionProperties(Other, Needle) &&
        Bounds.hasSameExpressionBounds(*Access))
      return &Other;
  }
  return nullptr;
}

bool isRegionAvailableAt(const AbstractAccess &Location,
                         const ProgramPoint &Target) {
  const Instruction &Anchor = Target.getAnchor();
  const MAIRGraph &Graph = *Target.getParent();
  const DominatorTree &DT = Graph.getDominatorTree();
  // An unknown offset or size names no value, so it constrains nothing here.
  auto IsAvailable = [&](const AbstractValue &V) {
    return !V.isSymbol() || isValueAvailableAt(*V.getSymbol(), Anchor, DT);
  };
  if (!isValueAvailableAt(*Location.getBase(), Anchor, DT) ||
      !IsAvailable(Location.getOffset()))
    return false;
  if (Location.hasSizeExpr())
    return isValueAvailableAt(Location.getSizeExpr(), Anchor, DT,
                              Graph.getLoopInfo());
  return IsAvailable(Location.getSize());
}

enum class MotionDirection { Hoist, Sink };

bool isSink(MotionDirection Direction) {
  return Direction == MotionDirection::Sink;
}

using NeighborBlocks = SmallSetVector<const BasicBlock *, 4>;

struct ScopedPoint {
  ProgramPoint *PP = nullptr;
  BarrierSummary ForwardBarrier;
  BarrierSummary BackwardBarrier;
  const llvm::Cycle *IteratedCycle = nullptr;

  bool isOpenTo(const Observation &Obs) const {
    return (!IteratedCycle || Obs.isInvariantIn(*IteratedCycle)) &&
           Obs.canCross(ForwardBarrier) && Obs.canCross(BackwardBarrier);
  }
};

using NeighborChain = SmallVector<ScopedPoint, 4>;

BarrierSummary classifyInstructionBarrier(const MAIRBarrierPolicy &Policy,
                                          const Instruction &I, bool Forward) {
  if (!Policy.Classify)
    return {};
  BarrierEffect Effect = Policy.classify(I, Forward);
  BarrierEffect EventEffect =
      Forward ? Effect : Policy.classify(I, /*Forward=*/true);
  bool HasFact = Forward
                     ? (EventEffect.Closes > 0)
                     : (EventEffect.Opens > 0 || EventEffect.PersistentOpen);
  return BarrierSummary(Effect.Causes, HasFact);
}

bool isBlockingSinkCall(const Instruction &I) {
  const auto *CB = dyn_cast<CallBase>(&I);
  if (!CB || isa<AnyMemIntrinsic>(CB) || isSanitizerCoverageCallback(*CB))
    return false;
  if (const auto *II = dyn_cast<IntrinsicInst>(CB))
    if (II->isAssumeLikeIntrinsic() || isa<DbgInfoIntrinsic>(II))
      return false;
  return !CB->willReturn() || !CB->doesNotThrow();
}

iterator_range<BasicBlock::const_iterator>
intraBlockInstructionsBetween(const BasicBlock &BB, const ProgramPoint &Prev,
                              const ProgramPoint &Cur) {
  auto End = Cur.getAnchor().getIterator();
  if (Prev.getSite() == Cur.getSite())
    return make_range(End, End);
  auto Begin = Prev.isBasicBlockEntrySite() ? BB.begin()
                                            : Prev.getAnchor().getIterator();
  return make_range(Begin, End);
}

bool collectNeighborBlocks(const BasicBlock &BB, MotionDirection Direction,
                           NeighborBlocks &Neighbors) {
  if (isSink(Direction))
    Neighbors.insert_range(predecessors(&BB));
  else
    Neighbors.insert_range(successors(&BB));
  return Neighbors.size() >= 2 && !Neighbors.contains(&BB);
}

bool degradesNaturalAlignmentUnprofitably(const MAIRGraph &G,
                                          const ProgramPoint &Target,
                                          ArrayRef<Observation *> Matches) {
  if (G.getLoop() != nullptr)
    return false;
  const AbstractAccess *Bounds = Matches.front()->getContiguousRegion();
  if (!Bounds || !Bounds->getSize().isConstant())
    return false;
  const uint64_t Bytes = Bounds->getSize().getConstant();
  if (Bytes <= 1)
    return false;
  const Align NatAlign(std::min<uint64_t>(llvm::PowerOf2Ceil(Bytes), 8));
  Align MinAlign = Bounds->getAlign();
  Align MaxAlign = MinAlign;
  for (const Observation *Obs : drop_begin(Matches)) {
    Align A = Obs->getContiguousRegion()->getAlign();
    MinAlign = std::min(MinAlign, A);
    MaxAlign = std::max(MaxAlign, A);
  }
  if (MaxAlign < NatAlign || MinAlign >= NatAlign)
    return false;
  const BasicBlock *TargetBB = Target.getBasicBlock();
  for (const Observation &User : Matches.front()->getMemoryObject().users())
    if (User.getParent()->getBasicBlock() == TargetBB)
      return false;
  return true;
}

bool collectNeighborCandidates(MAIRGraph &G, const BasicBlock &SplitOrJoinBB,
                               const BasicBlock &NeighborBB,
                               ProgramPoint &Target, MotionDirection Direction,
                               NeighborChain &Candidates) {
  const bool Sink = isSink(Direction);
  const BasicBlock *UniqueNeighborPeer =
      Sink ? NeighborBB.getUniqueSuccessor()
           : NeighborBB.getUniquePredecessor();
  if (UniqueNeighborPeer != &SplitOrJoinBB)
    return false;

  ProgramPoint &Boundary = Sink ? G.getBBExitRepresentative(NeighborBB)
                                : G.getBBEntryRepresentative(NeighborBB);
  if (&Boundary == &Target || !Boundary.hasAlwaysGuard() ||
      Boundary.isEdgeSite())
    return false;

  const PPEdgeKind Kind = Sink ? PPEdgeKind::PostDom : PPEdgeKind::Dom;
  const ProgramPointEdge *CrossEdge = Boundary.findParent(Target, Kind);
  if (!CrossEdge)
    return false;

  const MAIRBarrierPolicy &Policy =
      G.getOptimizationConfig().getBarrierPolicy();
  BarrierSummary InitForward;
  BarrierSummary InitBackward;
  if (Sink) {
    if (any_of(make_range(Boundary.getAnchor().getIterator(), NeighborBB.end()),
               isBlockingSinkCall))
      return false;
    InitForward = classifyInstructionBarrier(
        Policy, *NeighborBB.getTerminator(), /*Forward=*/true);
    InitBackward = CrossEdge->getBarrier();
  } else {
    InitForward = CrossEdge->getBarrier();
    InitBackward = classifyInstructionBarrier(
        Policy, *SplitOrJoinBB.getTerminator(), /*Forward=*/false);
  }

  NeighborChain Worklist;
  SmallPtrSet<const ProgramPoint *, 8> Visited{&Boundary};
  Worklist.push_back(
      {&Boundary, InitForward, InitBackward, CrossEdge->getIteratedCycle()});
  for (unsigned Idx = 0; Idx < Worklist.size(); ++Idx) {
    const ScopedPoint Cur = Worklist[Idx];
    if (!Cur.PP->empty())
      Candidates.push_back(Cur);

    if (!Sink) {
      for (const ProgramPointEdge &FwdEdge : Cur.PP->children()) {
        if (!FwdEdge.isDom())
          continue;
        ProgramPoint &Next = FwdEdge.getNode();
        if (&Next == &Target || Next.getBasicBlock() != &NeighborBB ||
            Next.isEdgeSite() || !Next.hasAlwaysGuard())
          continue;
        if (Next.isBasicBlockExitSite() && !Next.isLoopProgramPoint() &&
            NeighborBB.getUniqueSuccessor() != nullptr)
          continue;
        const ProgramPointEdge *BwdEdge =
            Next.findChild(*Cur.PP, PPEdgeKind::PostDom);
        if (!BwdEdge || !Visited.insert(&Next).second)
          continue;
        Worklist.push_back(
            {&Next,
             BarrierSummary::combine(Cur.ForwardBarrier, FwdEdge.getBarrier()),
             BarrierSummary::combine(Cur.BackwardBarrier,
                                     BwdEdge->getBarrier()),
             Cur.IteratedCycle});
      }
      continue;
    }

    for (const ProgramPointEdge &FwdEdge : Cur.PP->parents()) {
      if (!FwdEdge.isDom())
        continue;
      ProgramPoint &Prev = FwdEdge.getNode();
      if (&Prev == &Target || Prev.getBasicBlock() != &NeighborBB ||
          Prev.isEdgeSite() || !Prev.hasAlwaysGuard())
        continue;
      if (Prev.isBasicBlockEntrySite() && !Prev.isLoopProgramPoint() &&
          NeighborBB.getUniquePredecessor() != nullptr)
        continue;
      const ProgramPointEdge *BwdEdge =
          Cur.PP->findChild(Prev, PPEdgeKind::PostDom);
      if (!BwdEdge)
        continue;
      auto Between = intraBlockInstructionsBetween(NeighborBB, Prev, *Cur.PP);
      if (any_of(Between, isBlockingSinkCall) || !Visited.insert(&Prev).second)
        continue;
      Worklist.push_back(
          {&Prev,
           BarrierSummary::combine(Cur.ForwardBarrier, FwdEdge.getBarrier()),
           BarrierSummary::combine(Cur.BackwardBarrier, BwdEdge->getBarrier()),
           Cur.IteratedCycle});
    }
  }
  return !Candidates.empty();
}

bool findCommonObservations(const MAIRGraph &G,
                            ArrayRef<NeighborChain> NeighborChains,
                            ProgramPoint &Target,
                            SmallVectorImpl<Observation *> &Matches) {
  assert(!NeighborChains.empty() &&
         "common motion requires neighbor program points");
  for (const ScopedPoint &FirstSP : NeighborChains.front()) {
    for (Observation &Candidate : *FirstSP.PP) {
      if (!Candidate.isMovable() || !Candidate.isMergeable() ||
          !Candidate.isContiguous() || !FirstSP.isOpenTo(Candidate))
        continue;
      if (!isRegionAvailableAt(*Candidate.getContiguousRegion(), Target))
        continue;

      Matches.assign({&Candidate});
      for (const NeighborChain &Chain : drop_begin(NeighborChains)) {
        Observation *Found = nullptr;
        for (const ScopedPoint &OtherSP : Chain) {
          Observation *Match = findCommonObservation(*OtherSP.PP, Candidate);
          if (Match && OtherSP.isOpenTo(*Match)) {
            Found = Match;
            break;
          }
        }
        if (!Found)
          break;
        Matches.push_back(Found);
      }
      if (Matches.size() == NeighborChains.size() &&
          !degradesNaturalAlignmentUnprofitably(G, Target, Matches))
        return true;
    }
  }
  return false;
}

void moveObservationsToTarget(ProgramPoint &Target,
                              ArrayRef<Observation *> Matches,
                              MotionDirection Direction) {
  assert(!Matches.empty() && "common motion requires matching observations");
  ArrayRef<Observation *> ToMerge = Matches;
  // The neighbors lie on exclusive paths, so the target can only claim the
  // alignment that every one of them proves. An observation already at the
  // target runs there anyway and proves its own.
  Align OutputAlign = Matches.front()->getContiguousRegion()->getAlign();
  for (const Observation *Obs : drop_begin(Matches))
    OutputAlign = std::min(OutputAlign, Obs->getContiguousRegion()->getAlign());
  Observation *Accumulator = findCommonObservation(Target, *Matches.front());
  if (Accumulator) {
    OutputAlign =
        std::max(OutputAlign, Accumulator->getContiguousRegion()->getAlign());
  } else {
    Accumulator = &Target.addObservation(*Matches.front());
    ToMerge = Matches.drop_front();
  }
  for (Observation *Obs : ToMerge) {
    bool Merged = Accumulator->mergeWith(*Obs);
    assert(Merged && "exact common observations must be mergeable");
    (void)Merged;
  }
  Accumulator->setContiguousAlignment(OutputAlign);
  for (Observation *Obs : Matches)
    Obs->getParent()->erase(*Obs);

  if (isSink(Direction)) {
    ++NumSunkObservations;
    MAIRStatScope::add(MAIRStatField::Sunk);
  } else {
    ++NumHoistedObservations;
    MAIRStatScope::add(MAIRStatField::Hoisted);
  }
}

bool moveOneCommonObservation(MAIRGraph &G, const BasicBlock &BB,
                              MotionDirection Direction) {
  // 1. Collect the deduplicated CFG neighbors within this graph scope.
  NeighborBlocks NeighborBBs;
  if (!collectNeighborBlocks(BB, Direction, NeighborBBs) ||
      !all_of(NeighborBBs, [&](const BasicBlock *Neighbor) {
        return G.containsBlock(*Neighbor);
      }))
    return false;

  // 2. Collect reachable intra-block program points for every neighbor along
  // bidirectionally open Dom/PostDom chains.
  ProgramPoint &Target = isSink(Direction) ? G.getBBEntryRepresentative(BB)
                                           : G.getBBExitRepresentative(BB);
  if (!Target.hasAlwaysGuard())
    return false;

  SmallVector<NeighborChain, 4> NeighborChains;
  NeighborChains.reserve(NeighborBBs.size());
  for (const BasicBlock *NeighborBB : NeighborBBs) {
    NeighborChain &Chain = NeighborChains.emplace_back();
    if (!collectNeighborCandidates(G, BB, *NeighborBB, Target, Direction,
                                   Chain))
      return false;
  }

  // 3. Find a movable contiguous observation common to all neighbors.
  SmallVector<Observation *, 4> Matches;
  if (!findCommonObservations(G, NeighborChains, Target, Matches))
    return false;

  // 4. Merge and move the matched observations to Target. The fixed-point loop
  // restarts the scan.
  moveObservationsToTarget(Target, Matches, Direction);
  return true;
}

bool moveCommonObservationsToFixedPoint(MAIRGraph &G,
                                        MotionDirection Direction) {
  const Function *F = G.getFunction();
  assert(F && "CommonObservationMotion requires a function-backed graph");
  // Each move restarts the scan from the first block.
  bool Changed = false;
  while (any_of(*F, [&](const BasicBlock &BB) {
    return G.containsBlock(BB) && moveOneCommonObservation(G, BB, Direction);
  }))
    Changed = true;
  return Changed;
}

} // namespace

PreservedAnalyses CommonObservationMotionPass::run(MAIRGraph &G,
                                                   MAIRGraphAnalysisManager &) {
  MAIRStatScope Scope("common", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  bool Changed = moveCommonObservationsToFixedPoint(G, MotionDirection::Hoist);
  Changed |= moveCommonObservationsToFixedPoint(G, MotionDirection::Sink);

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
