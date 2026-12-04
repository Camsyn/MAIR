#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"

#include <algorithm>
#include <functional>

using namespace llvm;

#define DEBUG_TYPE "mair-simplifygraph"

STATISTIC(NumInputProgramPoints,
          "Number of program points entering graph simplification");
STATISTIC(NumMergedProgramPoints,
          "Number of program points merged by graph simplification");

namespace mair {

namespace {

struct MergeCandidate {
  ProgramPoint *Into = nullptr;
  ProgramPoint *From = nullptr;
};

bool hasPinnedObservation(const ProgramPoint &PP) {
  return llvm::any_of(PP,
                      [&](const Observation &Obs) { return !Obs.isMovable(); });
}

// The pair \p PP1 offers: its first Dom child that post-dominates it back.
MergeCandidate findMergeCandidate(ProgramPoint &PP1, const MAIRGraph &G) {
  if (isa<LoopProgramPoint>(PP1) || hasPinnedObservation(PP1))
    return {};
  for (const ProgramPointEdge &Edge : PP1.children()) {
    if (!Edge.isDom() || !Edge.getBarrier().isNone())
      continue;

    ProgramPoint &PP2 = Edge.getNode();
    const ProgramPointEdge *Return = PP2.findChild(PP1, PPEdgeKind::PostDom);
    if (&PP1 == &PP2 || !PP1.hasCompatibleMergeSemantics(PP2) || !Return ||
        !Return->getBarrier().isNone())
      continue;
    const BasicBlock *PP1Block = PP1.getBasicBlock();
    const BasicBlock *PP2Block = PP2.getBasicBlock();
    if (PP1Block != PP2Block) {
      assert(PP1Block && PP2Block &&
             "compatible program points must use the same site category");
      // Same constraint as PostDom redundancy: a loop-carried pointer can
      // take a new address on the exit, as in `load %p` inside the loop
      // and `load %p` after it. Do not merge those program points.
      const LoopInfo &Loops = G.getLoopInfo();
      if (Loops.getLoopFor(PP1Block) != Loops.getLoopFor(PP2Block))
        continue;
    }
    // Retain the post-dominating site so contraction sinks observations.
    return {&PP2, &PP1};
  }
  return {};
}

} // namespace

PreservedAnalyses SimplifyGraphPass::run(MAIRGraph &G,
                                         MAIRGraphAnalysisManager &) {
  MAIRStatScope Scope("simplify", Ordinal, G, NumInputProgramPoints, [&] {
    return MAIRStat::compute(G).getNumProgramPoints();
  });
  bool Changed = false;

  // Contract one mutual Dom/PostDom pair at a time, always the one of the
  // first program point in list order that offers one. Rewiring can expose a
  // new pair outside the previous neighborhood, so rescanning the graph after
  // every contraction would find the next pair, but is quadratic on large
  // functions.
  //
  // Whether P offers a pair depends only on the observations and children of
  // P and on which Dom children of P have a PostDom edge back to P.
  // Contracting From into Into changes the observations and children of Into
  // and the children of the parents of From. Among the PostDom edges, only
  // Into gains some, those From had. So besides these program points, only
  // the Dom parents of Into can change their answer:
  //
  //   X -Dom-> I               contracting F into I gives I -PostDom-> X,
  //   F -PostDom-> X           so X now offers (X, I)
  //   F -Dom-> I -PostDom-> F
  //
  // One scan in list order then suffices if it takes these program points up
  // again when it has passed them, before it goes on. Each contraction costs
  // time in the size of its neighborhood instead of a rescan of the graph.
  // 1. Index program points in list order for incremental neighborhood
  // revisits.
  SmallVector<ProgramPoint *, 0> Points(make_pointer_range(G));
  DenseMap<const ProgramPoint *, unsigned> Position;
  for (auto [I, PP] : enumerate(Points))
    Position[PP] = I;
  unsigned Next = 0;
  // Positions before Next whose answer may have changed, kept in a deduplicated
  // min-heap so the earliest position is visited first without tree-node
  // allocs.
  SmallVector<unsigned, 32> Revisit;
  BitVector InRevisit(Points.size());
  auto FindCandidate = [&]() -> MergeCandidate {
    while (!Revisit.empty()) {
      std::pop_heap(Revisit.begin(), Revisit.end(), std::greater<unsigned>());
      const unsigned Idx = Revisit.pop_back_val();
      InRevisit.reset(Idx);
      if (ProgramPoint *PP = Points[Idx])
        if (MergeCandidate Candidate = findMergeCandidate(*PP, G);
            Candidate.Into)
          return Candidate;
    }
    for (; Next < Points.size(); ++Next)
      if (ProgramPoint *PP = Points[Next])
        if (MergeCandidate Candidate = findMergeCandidate(*PP, G);
            Candidate.Into)
          return Candidate;
    return {};
  };

  // 2. Repeatedly contract the earliest mutual Dom/PostDom pair.
  while (true) {
    MergeCandidate Candidate = FindCandidate();
    if (!Candidate.Into)
      break;
    ProgramPoint &Into = *Candidate.Into;
    // 3. Schedule rewired neighbors before the scan cursor for re-evaluation.
    auto Recheck = [&](const ProgramPoint &PP) {
      unsigned I = Position.lookup(&PP);
      if (I < Next && !InRevisit.test(I)) {
        InRevisit.set(I);
        Revisit.push_back(I);
        std::push_heap(Revisit.begin(), Revisit.end(),
                       std::greater<unsigned>());
      }
    };
    Recheck(Into);
    for (const ProgramPointEdge &Edge : Candidate.From->parents())
      if (&Edge.getNode() != Candidate.From)
        Recheck(Edge.getNode());
    Points[Position.lookup(Candidate.From)] = nullptr;
    G.contractProgramPoint(Into, *Candidate.From);
    ++NumMergedProgramPoints;
    MAIRStatScope::add(MAIRStatField::Merged);
    Changed = true;

    for (const ProgramPointEdge &Edge : Into.parents())
      if (Edge.isDom())
        Recheck(Edge.getNode());
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
