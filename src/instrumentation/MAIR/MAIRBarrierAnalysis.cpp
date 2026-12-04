#include "MAIR/MAIRBarrierAnalysis.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/AtomicOrdering.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace mair {

bool BarrierSummary::add(BarrierCause More) {
  if (isAlways() || (Causes | More) == Causes)
    return false;
  if (any(More & BarrierCause::Always)) {
    Causes = BarrierCause::Always;
    Fact = false;
  } else {
    Causes |= More;
  }
  return true;
}

static AtomicOrdering getSuccessOrdering(const Instruction &I) {
  if (const auto *Load = dyn_cast<LoadInst>(&I))
    return Load->getOrdering();
  if (const auto *Store = dyn_cast<StoreInst>(&I))
    return Store->getOrdering();
  if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I))
    return RMW->getOrdering();
  if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I))
    return CmpXchg->getSuccessOrdering();
  if (const auto *Fence = dyn_cast<FenceInst>(&I))
    return Fence->getOrdering();
  return AtomicOrdering::NotAtomic;
}

bool isAcquireSync(const Instruction &I) {
  if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I))
    return isAcquireOrStronger(CmpXchg->getMergedOrdering());
  return isAcquireOrStronger(getSuccessOrdering(I));
}

bool isReleaseSync(const Instruction &I) {
  return isReleaseOrStronger(getSuccessOrdering(I));
}

bool isSanitizerCoverageCallback(const CallBase &CB) {
  const Function *Callee = CB.getCalledFunction();
  if (!Callee)
    return false;
  StringRef Name = Callee->getName();
  if (!Name.starts_with("__sanitizer_cov_"))
    return false;
  StringRef Suffix = Name.drop_front(sizeof("__sanitizer_cov_") - 1);
  return Suffix.starts_with("trace_") || Suffix.starts_with("load") ||
         Suffix.starts_with("store");
}

BarrierCause classifyBarrier(const Instruction &I, SyncDirection Sync) {
  const auto *Call = dyn_cast<CallBase>(&I);
  if (!Call && !I.isAtomic())
    return BarrierCause::None;
  if (Call &&
      (isa<AnyMemIntrinsic>(Call) || isSanitizerCoverageCallback(*Call)))
    return BarrierCause::None;
  BarrierCause Causes = BarrierCause::None;
  if (Call) {
    if (!Call->hasFnAttr(Attribute::NoSync))
      Causes |= BarrierCause::Sync;
    if (!Call->onlyReadsMemory() && !Call->hasFnAttr(Attribute::NoFree))
      Causes |= BarrierCause::Free;
  } else if ((Sync != SyncDirection::Release && isAcquireSync(I)) ||
             (Sync != SyncDirection::Acquire && isReleaseSync(I))) {
    Causes |= BarrierCause::Sync;
  }
  return Causes;
}

MAIRBarrierSites::MAIRBarrierSites(const Function &F,
                                   const MAIRBarrierPolicy &Policy) {
  for (const BasicBlock &BB : F) {
    BarrierCause ForwardCauses = BarrierCause::None;
    BarrierCause BackwardCauses = BarrierCause::None;
    // The reductions below cancel, so a block that starts and ends a lifetime
    // leaves nothing behind. A block summary answers for every path through
    // the block, including the one that stops between the two markers, so it
    // keeps them apart instead.
    bool ForwardFact = false;
    bool BackwardFact = false;
    for (const Instruction &I : BB) {
      BarrierEffect Forward = Policy.classify(I, /*Forward=*/true);
      BarrierEffect Backward = Policy.classify(I, /*Forward=*/false);
      // The events belong to the instruction, not to a direction.
      UnmatchedEvents Own;
      Own.append(Forward);
      Site S{Forward, BarrierSummary(Forward.Causes, blocks(Own, true)),
             BarrierSummary(Backward.Causes, blocks(Own, false))};
      ForwardCauses |= Forward.Causes;
      BackwardCauses |= Backward.Causes;
      ForwardFact |= S.Forward.hasFact();
      BackwardFact |= S.Backward.hasFact();
      if (!S.Forward.isNone() || !S.Backward.isNone())
        Sites.try_emplace(&I, std::move(S));
    }
    Site BlockSite{{},
                   BarrierSummary(ForwardCauses, ForwardFact),
                   BarrierSummary(BackwardCauses, BackwardFact)};
    if (!BlockSite.Forward.isNone() || !BlockSite.Backward.isNone())
      Blocks.try_emplace(&BB, BlockSite);
  }
}

const BarrierSummary &MAIRBarrierSites::none() {
  static const BarrierSummary None;
  return None;
}

const BarrierSummary &MAIRBarrierSites::at(const Instruction &I,
                                           bool Forward) const {
  auto It = Sites.find(&I);
  return It == Sites.end() ? none() : It->second.get(Forward);
}

const BarrierSummary &MAIRBarrierSites::inBlock(const BasicBlock &BB,
                                                bool Forward) const {
  auto It = Blocks.find(&BB);
  return It == Blocks.end() ? none() : It->second.get(Forward);
}

BarrierSummary
MAIRBarrierSites::in(iterator_range<BasicBlock::const_iterator> Range,
                     bool Forward) const {
  // A block summary may cancel a start with an end, so only its absence says
  // that the range holds nothing: a sub-range can still end a lifetime that
  // the block as a whole leaves open.
  if (Range.empty() || !Blocks.contains(Range.begin()->getParent()))
    return BarrierSummary();
  UnmatchedEvents Events;
  BarrierCause Causes = BarrierCause::None;
  for (const Instruction &I : Range) {
    auto It = Sites.find(&I);
    if (It == Sites.end())
      continue;
    Events.append(It->second.Effect);
    Causes |= It->second.get(Forward).getCauses();
  }
  return BarrierSummary(Causes, blocks(Events, Forward));
}

// Which barriers can run between the witness and the observation it covers.
// Forward, the witness block W dominates the covered block C and the witness
// is at the end of W; backward, W post-dominates C and the witness is at the
// start of W.
//
// A path counts from the last run of the witness block, so the search stops
// there. The covered block has no such limit:
//
//   H:  call void @barrier()            ; C
//       store i32 0, ptr %p
//       br i1 %c, label %A, label %B
//   B:  store i32 1, ptr %p             ; W, post-dominates H
//       br i1 %done, label %exit, label %A
//   A:  br label %H
//
// H can run again before B does. The call then lies between the earlier
// store in H and the store in B, although it is in neither block "between"
// them. So when a circuit through the covered block avoids the witness
// block, the covered block counts as well.
//
// Both cases together: let G - W be the CFG without W, with its edges
// reversed for the backward direction. A barrier of block B lies between W
// and C iff B reaches C by a nonempty path in G - W. For B != C, B runs
// between W and C; B == C is the circuit through C. Above, backward, H
// reaches itself through A in G - B.
//
// The graph builder asks for every block, and blocks with the same witness
// share their searches. In a large switch, every block where cases join has
// the switch block as its immediate dominator and lies behind most of the
// cases, so one search per covered block is quadratic. One call instead
// answers all covered blocks of one witness:
//   1. depth-first searches against the edges from all covered blocks, which
//      treat W as visited, find the region R of blocks that reach a covered
//      block in G - W;
//   2. the barriers of the blocks of R flow along the edges within R to a
//      fixed point. What reaches a covered block is its answer.
// Every block of a path from a barrier to a covered block reaches that block,
// so the flow need not leave R.
//
// The searches need not pass a block whose barriers are Always and that is
// not covered. Every covered block it reaches gets Always from it, which
// subsumes every other barrier. Where such barriers are dense, as calls are
// for TSan, this keeps R close to the covered blocks.
//
// A block's summary only grows, and it can take each cause and slot once, so
// the flow costs O((|R| + edges within R) * (causes + slots)) at worst and
// usually little more than one pass.
SmallVector<BarrierSummary>
MAIRBarrierSites::paths(const BasicBlock &Witness,
                        ArrayRef<const BasicBlock *> Covered,
                        bool Forward) const {
  SmallVector<BarrierSummary> Result(Covered.size());
  if (Blocks.empty() || Covered.empty())
    return Result;

  // 1. Find the region of blocks that reach any covered block without passing
  // Witness, seeding the worklist directly with barrier-bearing blocks.
  SmallPtrSet<const BasicBlock *, 8> CoveredSet(llvm::from_range, Covered);
  SmallPtrSet<const BasicBlock *, 16> Region{&Witness};
  SmallVector<const BasicBlock *, 16> SearchStack;
  SmallVector<const BasicBlock *, 16> Worklist;
  auto Enqueue = [&](const BasicBlock *BB) {
    if (Region.insert(BB).second)
      SearchStack.push_back(BB);
  };
  for (const BasicBlock *Block : Covered) {
    if (Block == &Witness)
      continue;
    // If every step into (forward) or out of (backward) Block goes directly to
    // Witness, no nonempty path in G - Witness can end or start at Block.
    bool OnlyStepsToWitness =
        Forward
            ? all_of(predecessors(Block),
                     [&](const BasicBlock *Pred) { return Pred == &Witness; })
            : all_of(successors(Block),
                     [&](const BasicBlock *Succ) { return Succ == &Witness; });
    if (!OnlyStepsToWitness)
      Enqueue(Block);
  }
  while (!SearchStack.empty()) {
    const BasicBlock *BB = SearchStack.pop_back_val();
    const BarrierSummary &Own = inBlock(*BB, Forward);
    if (!Own.isNone())
      Worklist.push_back(BB);
    if (!CoveredSet.contains(BB) && Own.isAlways())
      continue;
    if (Forward)
      for_each(predecessors(BB), Enqueue);
    else
      for_each(successors(BB), Enqueue);
  }
  if (Worklist.empty())
    return Result;

  // 2. Propagate block barrier summaries within the region to a fixed point.
  // Reaching[B] holds the barriers that reach B by a nonempty path in R.
  // Sent[B] is what B has passed on, so that a block that runs again sends
  // only what it learned since.
  SmallDenseMap<const BasicBlock *, BarrierSummary, 16> Reaching;
  SmallDenseMap<const BasicBlock *, BarrierSummary, 16> Sent;
  while (!Worklist.empty()) {
    const BasicBlock *Block = Worklist.pop_back_val();
    BarrierSummary Out =
        BarrierSummary::combine(Reaching[Block], inBlock(*Block, Forward));
    BarrierSummary Delta = BarrierSummary::growth(Out, Sent[Block]);
    if (Delta.isNone())
      continue;
    Sent[Block].add(Delta);
    auto Flow = [&](const BasicBlock *Next) {
      if (Next != &Witness && Region.contains(Next) &&
          Reaching[Next].add(Delta))
        Worklist.push_back(Next);
    };
    if (Forward)
      for_each(successors(Block), Flow);
    else
      for_each(predecessors(Block), Flow);
  }

  // 3. Collect the reaching barrier summary for each covered block.
  for (auto [Index, Block] : enumerate(Covered))
    Result[Index] = Reaching.lookup(Block);
  return Result;
}

} // namespace mair
