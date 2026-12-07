#include "MAIR/Transforms/LoopInvariantObservationMotionPass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"
#include "MAIR/Transforms/TransformUtils.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"

using namespace llvm;

#define DEBUG_TYPE "mair-loop-invariant-motion"

STATISTIC(NumInputObservations,
          "Number of observations entering loop-invariant motion");
STATISTIC(NumMovedToPreheaders,
          "Number of invariant observations moved to loop preheaders");
STATISTIC(NumMovedToExits,
          "Number of invariant observations moved to loop exits");

namespace mair {

namespace {

bool isRegionAvailableAt(const AbstractAccess &Region,
                         const ProgramPointSite &Site,
                         const MAIRLoopInfo &Loops) {
  return Loops.isValueAvailableAt(*Region.getBase(), Site) &&
         Loops.isValueAvailableAt(Region.getOffset(), Site) &&
         (Region.hasSizeExpr()
              ? Loops.isValueAvailableAt(Region.getSizeExpr(), Site)
              : Loops.isValueAvailableAt(Region.getSize(), Site));
}

std::optional<AnyProvenanceExecutedGuard>
makeExecutionGuard(const Observation &Obs, BasicBlock *ResetBlock) {
  SmallVector<Instruction *, 4> Provenance;
  for (Instruction *I : Obs.getInstructions()) {
    if (!I)
      return std::nullopt;
    if (!llvm::is_contained(Provenance, I))
      Provenance.push_back(I);
  }
  if (Provenance.empty())
    return std::nullopt;
  return AnyProvenanceExecutedGuard(Provenance, ResetBlock);
}

void copyObservationTo(const Observation &Obs, ProgramPoint &Target,
                       bool MergeEquivalentObservations) {
  Observation *Accumulator = MergeEquivalentObservations
                                 ? findEquivalentMovableObservation(Target, Obs)
                                 : nullptr;
  if (!Accumulator) {
    Target.addObservation(Obs);
  } else {
    bool Merged = Accumulator->mergeWith(Obs);
    assert(Merged && "exactly matching observations must be mergeable");
    (void)Merged;
  }
}

enum class InvariantMotionKind { Preheader, Exit };

struct InvariantMotionTarget {
  MAIRGraph *OwnerScope = nullptr;
  ProgramPoint *ExistingTarget = nullptr;
  ProgramPointSite Site;
  ProgramPointGuard Guard = AlwaysGuard{};
};

struct InvariantMotionPlan {
  SmallVector<InvariantMotionTarget, 4> Targets;
  InvariantMotionKind Kind = InvariantMotionKind::Preheader;
};

std::optional<InvariantMotionPlan> findInvariantMotion(MAIRLoopInfo &Loops,
                                                       ProgramPoint &Source,
                                                       Observation &Obs,
                                                       const Loop &L) {
  // 1. Require a movable loop-invariant contiguous observation.
  MAIRGraph *LoopGraph = Source.getParent();
  if (!Obs.isMovable() || !LoopGraph || LoopGraph->blocksLoopMotion(Obs))
    return std::nullopt;
  const AbstractAccess *Region = Obs.getContiguousRegion();
  if (!Region || !Loops.isLoopInvariant(Obs, L))
    return std::nullopt;

  // 2. Prefer hoisting unconditionally to the loop preheader.
  ProgramPoint *Preheader = Loops.getPreheaderExit(L);
  if (Preheader && Loops.canHoistToPreheader(Source, L) &&
      isRegionAvailableAt(*Region, Preheader->getSite(), Loops)) {
    InvariantMotionPlan Plan;
    Plan.Kind = InvariantMotionKind::Preheader;
    Plan.Targets.push_back({Preheader->getParent(), Preheader,
                            Preheader->getSite(), AlwaysGuard{}});
    return Plan;
  }

  // 3. Otherwise sink across 1..4 dedicated loop exits, placing an unguarded
  // check on any exit dominated by Source and an execution-guarded check in the
  // exit block's owning graph scope on all remaining exits.
  SmallVector<LoopProgramPoint *, 4> Boundaries;
  const BasicBlock *SourceBB = Loops.getMotionSourceBlock(Source, L);
  if (!SourceBB || !Loops.canSinkToExits(Source, L, Boundaries))
    return std::nullopt;
  if (Boundaries.size() > 1 &&
      Loops.getSE().getSmallConstantMaxTripCount(&L) == 1)
    return std::nullopt;

  std::optional<AnyProvenanceExecutedGuard> ExecutionGuard =
      makeExecutionGuard(Obs, L.getLoopPreheader());
  const DominatorTree *DT = Loops.getDominatorTree();
  InvariantMotionPlan Plan;
  Plan.Kind = InvariantMotionKind::Exit;
  for (LoopProgramPoint *Boundary : Boundaries) {
    const BasicBlock *ExitBB = Boundary->getBasicBlock();
    const ProgramPointSite &TargetSite = Boundary->getSite();
    if (!ExitBB || !isRegionAvailableAt(*Region, TargetSite, Loops))
      return std::nullopt;
    if (DT && DT->dominates(SourceBB, ExitBB)) {
      Plan.Targets.push_back(
          {Boundary->getParent(), Boundary, TargetSite, AlwaysGuard{}});
      continue;
    }
    if (!ExecutionGuard)
      return std::nullopt;
    MAIRGraph *Owner = Loops.findOwningScope(*LoopGraph, *ExitBB);
    if (!Owner)
      return std::nullopt;
    ProgramPointGuard Guard = *ExecutionGuard;
    ProgramPoint *Existing =
        Loops.findExitPointInScope(*Owner, TargetSite, Guard);
    Plan.Targets.push_back({Owner, Existing, TargetSite, std::move(Guard)});
  }
  return Plan;
}

// Why findInvariantMotion left \p Obs in \p L, for -mair-stats. The first
// failing check in the order below names the reason. Observations whose
// region varies in the loop are LPOC's and not counted.
std::optional<MAIRStatField>
classifyRejection(const MAIRGraph &G, MAIRLoopInfo &Loops, const ProgramPoint &,
                  const Observation &Obs, const Loop &L) {
  if (!Loops.isLoopInvariant(Obs, L))
    return std::nullopt;
  if (!Obs.isMovable())
    return MAIRStatField::RejectOther;
  if (G.blocksLoopMotion(Obs))
    return MAIRStatField::RejectBarrier;
  if (Loops.hasUnsupportedMultiExitCount(L))
    return MAIRStatField::RejectMultiExit;
  return MAIRStatField::RejectOther;
}

void commitInvariantMotion(MAIRGraph &, Observation &Obs,
                           InvariantMotionPlan Plan,
                           bool MergeEquivalentObservations) {
  assert(!Plan.Targets.empty() && "invariant motion plan has no targets");
  for (InvariantMotionTarget &Entry : Plan.Targets) {
    ProgramPoint *Target = Entry.ExistingTarget;
    if (!Target) {
      assert(Entry.OwnerScope && "new motion target requires an owning graph");
      Target = &Entry.OwnerScope->createProgramPoint(Entry.Site, Entry.Guard);
    }
    copyObservationTo(Obs, *Target, MergeEquivalentObservations);
  }
  Obs.getParent()->erase(Obs);
  if (Plan.Kind == InvariantMotionKind::Preheader) {
    ++NumMovedToPreheaders;
    MAIRStatScope::add(MAIRStatField::Preheader);
  } else {
    ++NumMovedToExits;
    MAIRStatScope::add(MAIRStatField::Exit);
  }
}

} // namespace

PreservedAnalyses
LoopInvariantObservationMotionPass::run(MAIRGraph &G,
                                        MAIRGraphAnalysisManager &AM) {
  MAIRStatScope Scope("liom", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  bool Changed = false;
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  const Loop *ScopedLoop = G.getLoop();
  if (!Loops.isAvailable() || !ScopedLoop)
    return PreservedAnalyses::all();
  for (ProgramPoint &PP : G) {
    // Edge program points are already placed at a virtual CFG edge. Their
    // source terminator anchor identifies that edge; it does not make the
    // program point an ordinary loop-body candidate for another motion round.
    if (PP.isEdgeSite() || !PP.hasAlwaysGuard()) {
      if (mairStatsEnabled() && !PP.isEdgeSite())
        for (Observation &Obs : PP)
          if (Loops.isLoopInvariant(Obs, *ScopedLoop))
            MAIRStatScope::add(MAIRStatField::RejectConditional);
      continue;
    }
    for (Observation &Obs : llvm::make_early_inc_range(PP)) {
      std::optional<InvariantMotionPlan> Plan =
          findInvariantMotion(Loops, PP, Obs, *ScopedLoop);
      if (!Plan) {
        if (mairStatsEnabled())
          if (std::optional<MAIRStatField> Reason =
                  classifyRejection(G, Loops, PP, Obs, *ScopedLoop))
            MAIRStatScope::add(*Reason);
        continue;
      }
      commitInvariantMotion(G, Obs, std::move(*Plan),
                            MergeEquivalentObservations);
      Changed = true;
    }
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
