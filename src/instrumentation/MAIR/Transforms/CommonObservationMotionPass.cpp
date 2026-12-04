#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"
#include "MAIR/Transforms/TransformUtils.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"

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
using NeighborProgramPoints = SmallVector<ProgramPoint *, 4>;

bool collectNeighborBlocks(const BasicBlock &BB, MotionDirection Direction,
                           NeighborBlocks &Neighbors) {
  if (isSink(Direction))
    Neighbors.insert_range(predecessors(&BB));
  else
    Neighbors.insert_range(successors(&BB));
  return Neighbors.size() >= 2 && !Neighbors.contains(&BB);
}

bool findCommonObservations(ArrayRef<ProgramPoint *> NeighborPPs,
                            ProgramPoint &Target,
                            ArrayRef<const ProgramPointEdge *> RestrictedEdges,
                            SmallVectorImpl<Observation *> &Matches) {
  assert(!NeighborPPs.empty() &&
         "common motion requires neighbor program points");
  for (Observation &Candidate : *NeighborPPs.front()) {
    if (!Candidate.isMovable() || !Candidate.isMergeable() ||
        !Candidate.isContiguous())
      continue;
    // The copies are equivalent, so one of them answers for all.
    if (any_of(RestrictedEdges, [&](const ProgramPointEdge *Edge) {
          return !Edge->isOpenTo(Candidate);
        }))
      continue;

    Matches.assign({&Candidate});
    for (ProgramPoint *Neighbor : drop_begin(NeighborPPs)) {
      Observation *Match = findCommonObservation(*Neighbor, Candidate);
      if (!Match)
        break;
      Matches.push_back(Match);
    }
    if (Matches.size() == NeighborPPs.size() &&
        isRegionAvailableAt(*Candidate.getContiguousRegion(), Target))
      return true;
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

  // 2. Verify the target and every neighbor boundary share open typed edges.
  ProgramPoint &Target = isSink(Direction) ? G.getBBEntryRepresentative(BB)
                                           : G.getBBExitRepresentative(BB);
  if (!Target.hasAlwaysGuard())
    return false;

  PPEdgeKind Kind = isSink(Direction) ? PPEdgeKind::PostDom : PPEdgeKind::Dom;
  // Sinking around a backedge would evaluate the address with the values of
  // the next iteration, so an edge that iterates a cycle takes only
  // observations that are invariant in it.
  NeighborProgramPoints NeighborPPs;
  SmallVector<const ProgramPointEdge *, 4> RestrictedEdges;
  for (const BasicBlock *NeighborBB : NeighborBBs) {
    ProgramPoint &Neighbor = isSink(Direction)
                                 ? G.getBBExitRepresentative(*NeighborBB)
                                 : G.getBBEntryRepresentative(*NeighborBB);
    if (&Neighbor == &Target || !Neighbor.hasAlwaysGuard() || Neighbor.empty())
      return false;
    const ProgramPointEdge *Edge = Neighbor.findParent(Target, Kind);
    if (!Edge)
      return false;
    if (Edge->getIteratedCycle() || !Edge->getBarrier().isNone())
      RestrictedEdges.push_back(Edge);
    NeighborPPs.push_back(&Neighbor);
  }

  // 3. Find a movable contiguous observation common to all neighbors.
  SmallVector<Observation *, 4> Matches;
  if (!findCommonObservations(NeighborPPs, Target, RestrictedEdges, Matches))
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
