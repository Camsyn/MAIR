#include "MAIR/MAIR.h"

#include "MAIR/MAIRInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/CycleInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/ErrorHandling.h"

#include <vector>

using namespace llvm;

namespace mair {

namespace {
// The instructions between two adjacent program points of one block. The
// observations of a memory instruction precede it, so the instruction itself
// lies after its program point.
iterator_range<BasicBlock::const_iterator>
instructionsBetween(const ProgramPoint &Prev, const ProgramPoint &Next) {
  auto End = Next.getAnchor().getIterator();
  if (Prev.getSite() == Next.getSite())
    return make_range(End, End);
  auto Begin = Prev.isBasicBlockEntrySite() ? Prev.getBasicBlock()->begin()
                                            : Prev.getAnchor().getIterator();
  return make_range(Begin, End);
}

bool isInterestingMop(const Instruction &I) {
  if (I.hasMetadata(LLVMContext::MD_nosanitize))
    return false;
  return isa<LoadInst, StoreInst, AtomicRMWInst, AtomicCmpXchgInst,
             AnyMemIntrinsic>(I) ||
         isMaskedMemoryIntrinsic(I);
}

void verifyNaturalLoops(const LoopInfo &LI) {
  for (const Loop *Loop : LI.getLoopsInPreorder()) {
    if (!Loop->getLoopPreheader())
      report_fatal_error(
          "MAIR requires a loop preheader before graph building");
    if (!Loop->hasDedicatedExits())
      report_fatal_error(
          "MAIR requires dedicated loop exits before graph building");
  }
}

// The outermost cycle of \p From of which another iteration can start before
// control reaches \p To, which post-dominates it; null if there is none.
//
//   H:                                  ; %p = &base[%i]
//     br i1 (%i < 3), label %X, label %B
//   X:
//     br label %A
//   B:
//     store i32 1, ptr %p               ; writes base[i] for i >= 3
//     br i1 %done, label %exit, label %A
//   A:
//     store i32 2, ptr %p               ; writes base[i] in every iteration
//     br label %H
//
// The function returns only from B, so B post-dominates A. Yet for %i < 3
// control goes from A around the backedge to H before it reaches B, and %p is
// another address by then. Deleting A's observation as "covered by B" would
// leave the writes of base[0..2] unobserved.
//
// Post-dominance around a backedge is still as good as any other for an
// address that does not change with the loop. So the edge is kept and records
// the cycle; a pass relates two observations along it only if they are
// invariant in that cycle (ProgramPointEdge::isOpenTo).
//
// LLVM cycles generalize natural loops to irreducible control flow, where a
// cycle has several entries and LLVM picks the one its DFS reaches first as
// the header. One rule then serves loops and irreducible cycles alike. A path
// iterates a cycle C of From when it
//   - enters the header of C, or
//   - leaves C: it can come back only through an entry, and outside of C the
//     values C defined belong to an iteration that is over.
// Every circuit of C that avoids its header lies in a nested cycle, so a path
// with neither event keeps what C defined outside its nested cycles. A path
// that iterates C iterates the cycles of From inside C as well, so the
// outermost one stands for all of them.
//
// Dominance needs no rule. If W dominates T, then after the last definition
// of a value before T control has passed W again, because a path that
// reached T without doing so would bypass W altogether.
//
// TODO: Both stores above could instead move to H, which runs one of them in
// every iteration, and periodic combination could then take the result out
// of the loop. That needs common observation motion to hoist across the
// empty block X.
const Cycle *iteratedCycleBetween(const BasicBlock &From, const BasicBlock &To,
                                  const CycleInfo &Cycles) {
  const Cycle *Innermost = Cycles.getCycle(&From);
  if (!Innermost)
    return nullptr;
  const Cycle *Outermost = Innermost;
  while (const Cycle *Parent = Outermost->getParentCycle())
    Outermost = Parent;

  const Cycle *Iterated = nullptr;
  SmallPtrSet<const BasicBlock *, 16> Visited;
  SmallVector<const BasicBlock *, 16> Worklist{&From};
  while (!Worklist.empty())
    for (const BasicBlock *Succ : successors(Worklist.pop_back_val())) {
      if (!Visited.insert(Succ).second)
        continue;
      // The outermost cycle of From that stepping to Succ iterates.
      const Cycle *Event = nullptr;
      for (const Cycle *C = Innermost; C; C = C->getParentCycle()) {
        if (C->contains(Succ)) {
          if (C->getHeader() == Succ)
            Event = C;
          break;
        }
        Event = C;
      }
      if (Event && (!Iterated || Event->contains(Iterated)))
        Iterated = Event;
      if (Iterated == Outermost)
        return Iterated;
      if (Succ != &To)
        Worklist.push_back(Succ);
    }
  return Iterated;
}

} // namespace

// Build the initial, unoptimized MAIR graph for one LLVM function.
//
// ProgramPoint layout follows each LLVM basic block:
//   BBEntry -> memory-instruction program points in source order -> BBExit.
// Edges are then added for adjacent program points inside each block and for
// immediate dominator/post-dominator relationships across blocks. Each edge
// records the barriers between its ends in its direction.
MAIRGraph MAIRGraph::buildWithPolicy(Function &F, const DominatorTree &DT,
                                     const PostDominatorTree &PDT,
                                     const LoopInfo &LI,
                                     const TargetLibraryInfo *TLI,
                                     MAIROptimizationConfig Config) {
  verifyNaturalLoops(LI);
  MAIRGraph Graph(F, Config);
  Graph.Resources->Library = TLI;
  Graph.Analyses.bind(DT, PDT, LI);
  Graph.Analyses.Cycles = std::make_unique<CycleInfo>();
  Graph.Analyses.Cycles->compute(F);
  const CycleInfo &Cycles = *Graph.Analyses.Cycles;
  // Only natural loops get a scope of their own. The blocks of an irreducible
  // cycle stay in the enclosing scope, where the ordinary rules apply to
  // them; post-dominance edges record the cycles they iterate.
  //
  // TODO: An irreducible cycle has no preheader, single header or trip count,
  // so invariant motion and periodic combination do not apply to it. Explore
  // them if such cycles turn out to matter.
  DenseMap<const Loop *, MAIRGraph *> LoopGraphs;
  for (const Loop *Loop : LI.getLoopsInPreorder()) {
    MAIRGraph *Parent = Loop->getParentLoop()
                            ? LoopGraphs.lookup(Loop->getParentLoop())
                            : &Graph;
    auto Body = std::unique_ptr<MAIRGraph>(new MAIRGraph(*Parent, *Loop));
    LoopGraphs[Loop] = Body.get();
    Parent->ChildGraphs.push_back(std::move(Body));
  }
  auto ScopeFor = [&](const BasicBlock &BB) -> MAIRGraph & {
    const Loop *Loop = LI.getLoopFor(&BB);
    return Loop ? *LoopGraphs.lookup(Loop) : Graph;
  };
  const unsigned NumBlocks = F.size();
  DenseMap<const BasicBlock *, unsigned> BlockIndex(NumBlocks);
  struct BlockBuildInfo {
    BasicBlock *BB = nullptr;
    MAIRGraph *Scope = nullptr;
    SmallVector<ProgramPoint *, 4> Points;
    unsigned IDomIdx = ~0u;
    unsigned IPDomIdx = ~0u;
    BarrierSummary DomBarrier;
    BarrierSummary PostDomBarrier;
    SmallVector<const BasicBlock *, 2> DomCovered;
    SmallVector<unsigned, 2> DomCoveredIdx;
    SmallVector<const BasicBlock *, 2> PostDomCovered;
    SmallVector<unsigned, 2> PostDomCoveredIdx;
  };
  std::vector<BlockBuildInfo> Blocks(NumBlocks);
  SmallDenseMap<std::pair<MAIRGraph *, const BasicBlock *>,
                SmallVector<ProgramPoint *, 2>, 4>
      ExtraScopeBlockPPs;
  if (LoopGraphs.empty()) {
    Graph.BBEntryRepresentatives.reserve(NumBlocks);
    Graph.BBExitRepresentatives.reserve(NumBlocks);
  }

  const MAIRBarrierSites Barriers(F, Config.getBarrierPolicy());

  // ===========================================================
  // 1. Create program points for memory instructions and block boundaries
  // ===========================================================
  unsigned NextBlockIdx = 0;
  for (BasicBlock &BB : F) {
    const unsigned Idx = NextBlockIdx++;
    BlockIndex[&BB] = Idx;
    MAIRGraph &Scope = ScopeFor(BB);
    BlockBuildInfo &Info = Blocks[Idx];
    Info.BB = &BB;
    Info.Scope = &Scope;
    Scope.ForwardBarrier.add(Barriers.inBlock(BB, /*Forward=*/true));
    Scope.BackwardBarrier.add(Barriers.inBlock(BB, /*Forward=*/false));
    Info.Points.push_back(&Scope.createBBProgramPoint(BB, true));
    for (Instruction &I : BB)
      if (isInterestingMop(I))
        Info.Points.push_back(&Scope.createInstProgramPoint(BB, I));
    Info.Points.push_back(&Scope.createBBProgramPoint(BB, false));
  }
  for (const Loop *Loop : LI.getLoopsInPreorder()) {
    MAIRGraph &Body = *LoopGraphs.lookup(Loop);
    MAIRGraph &Parent = *Body.Parent;
    BasicBlock *Preheader = Loop->getLoopPreheader();
    Body.LoopPreheader = &Parent.createLoopProgramPoint(
        ProgramPointSite::anchored(*Preheader->getTerminator(),
                                   ProgramPointSite::Kind::BasicBlockExit),
        LoopProgramPoint::BoundaryKind::LoopPreheader, Body);
    BlockBuildInfo &PreheaderInfo = Blocks[BlockIndex.find(Preheader)->second];
    if (PreheaderInfo.Scope == &Parent)
      PreheaderInfo.Points.push_back(Body.LoopPreheader);
    else
      ExtraScopeBlockPPs[{&Parent, Preheader}].push_back(Body.LoopPreheader);
    SmallVector<BasicBlock *, 4> ExitBlocks;
    Loop->getUniqueExitBlocks(ExitBlocks);
    for (BasicBlock *Exit : ExitBlocks) {
      auto &Boundary = Parent.createLoopProgramPoint(
          ProgramPointSite::anchored(*Exit->getFirstNonPHIIt(),
                                     ProgramPointSite::Kind::BasicBlockEntry),
          LoopProgramPoint::BoundaryKind::LoopExit, Body);
      Body.LoopExits.push_back(&Boundary);
      BlockBuildInfo &ExitInfo = Blocks[BlockIndex.find(Exit)->second];
      if (ExitInfo.Scope == &Parent) {
        ExitInfo.Points.insert(ExitInfo.Points.begin(), &Boundary);
      } else {
        auto &Points = ExtraScopeBlockPPs[{&Parent, Exit}];
        Points.insert(Points.begin(), &Boundary);
      }
    }
  }

  // Propagate the barrier status from children to parents.
  Graph.propagateBarrier();

  // ===========================================================
  // 2. Connect program point edges inside each block
  // ===========================================================
  auto ConnectOrderedPoints = [&](MAIRGraph &Scope,
                                  ArrayRef<ProgramPoint *> Points) {
    for (unsigned I = 1; I < Points.size(); ++I) {
      ProgramPoint &Prev = *Points[I - 1], &Next = *Points[I];
      auto Between = instructionsBetween(Prev, Next);
      Scope.addEdge(Prev, Next, PPEdgeKind::Dom, nullptr,
                    Barriers.in(Between, /*Forward=*/true));
      Scope.addEdge(Next, Prev, PPEdgeKind::PostDom, nullptr,
                    Barriers.in(Between, /*Forward=*/false));
    }
  };
  for (BlockBuildInfo &Info : Blocks)
    ConnectOrderedPoints(*Info.Scope, Info.Points);
  for (auto &[Key, Points] : ExtraScopeBlockPPs)
    ConnectOrderedPoints(*Key.first, Points);

  // ===========================================================
  // 3. Connect program point edges across blocks via DT/PDT
  // ===========================================================
  // The nearest strict (post-)dominator of BB in the scope of BB.
  auto GetIDomIdxInScope = [&](auto &Tree,
                               const BlockBuildInfo &Info) -> unsigned {
    const DomTreeNode *Node = Tree.getNode(Info.BB);
    while (Node && (Node = Node->getIDom())) {
      const BasicBlock *IDom = Node->getBlock();
      if (!IDom)
        return ~0u;
      const unsigned Idx = BlockIndex.find(IDom)->second;
      if (Blocks[Idx].Scope == Info.Scope)
        return Idx;
    }
    return ~0u;
  };
  // Blocks with the same witness share one barrier search, so collect the
  // queries per witness directly on the flat block table.
  for (unsigned Idx = 0; Idx < NumBlocks; ++Idx) {
    BlockBuildInfo &Info = Blocks[Idx];
    if (const unsigned IDomIdx = GetIDomIdxInScope(DT, Info); IDomIdx != ~0u) {
      Info.IDomIdx = IDomIdx;
      Blocks[IDomIdx].DomCovered.push_back(Info.BB);
      Blocks[IDomIdx].DomCoveredIdx.push_back(Idx);
    }
    if (const unsigned IPDomIdx = GetIDomIdxInScope(PDT, Info);
        IPDomIdx != ~0u) {
      Info.IPDomIdx = IPDomIdx;
      Blocks[IPDomIdx].PostDomCovered.push_back(Info.BB);
      Blocks[IPDomIdx].PostDomCoveredIdx.push_back(Idx);
    }
  }
  // Forward, the witness at the end of the dominator also precedes its
  // terminator; backward, the covered observation at the end of its block
  // precedes the terminator of that block.
  auto ClassifyWitness = [&](const BasicBlock &WitnessBB,
                             ArrayRef<const BasicBlock *> Covered,
                             ArrayRef<unsigned> CoveredIdx, bool Forward) {
    if (Covered.empty())
      return;
    auto AtTerminator = [&](const BasicBlock &BB) -> const BarrierSummary & {
      return Barriers.at(*BB.getTerminator(), Forward);
    };
    if (Forward && AtTerminator(WitnessBB).isAlways()) {
      const BarrierSummary &TermBarrier = AtTerminator(WitnessBB);
      for (unsigned Idx : CoveredIdx)
        Blocks[Idx].DomBarrier = TermBarrier;
      return;
    }
    auto Paths = Barriers.paths(WitnessBB, Covered, Forward);
    for (unsigned I = 0; I < Covered.size(); ++I) {
      // The terminator is outside the path's range, so its events are counted
      // on their own.
      BarrierSummary Barrier = Paths[I];
      Barrier.add(AtTerminator(Forward ? WitnessBB : *Covered[I]));
      if (Forward)
        Blocks[CoveredIdx[I]].DomBarrier = Barrier;
      else
        Blocks[CoveredIdx[I]].PostDomBarrier = Barrier;
    }
  };
  for (const BlockBuildInfo &WitnessInfo : Blocks) {
    ClassifyWitness(*WitnessInfo.BB, WitnessInfo.DomCovered,
                    WitnessInfo.DomCoveredIdx, /*Forward=*/true);
    ClassifyWitness(*WitnessInfo.BB, WitnessInfo.PostDomCovered,
                    WitnessInfo.PostDomCoveredIdx, /*Forward=*/false);
  }
  for (const BlockBuildInfo &Info : Blocks) {
    MAIRGraph &Scope = *Info.Scope;
    if (Info.IDomIdx != ~0u)
      Scope.addEdge(*Blocks[Info.IDomIdx].Points.back(), *Info.Points.front(),
                    PPEdgeKind::Dom, nullptr, Info.DomBarrier);
    if (Info.IPDomIdx != ~0u)
      Scope.addEdge(
          *Blocks[Info.IPDomIdx].Points.front(), *Info.Points.back(),
          PPEdgeKind::PostDom,
          iteratedCycleBetween(*Info.BB, *Blocks[Info.IPDomIdx].BB, Cycles),
          Info.PostDomBarrier);
  }

  return Graph;
}

} // namespace mair
