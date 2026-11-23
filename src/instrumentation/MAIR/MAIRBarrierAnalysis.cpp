#include "MAIR/MAIRBarrierAnalysis.h"

#include "llvm/ADT/DepthFirstIterator.h"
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

const BarrierFact *BarrierSummary::findFact(const Value *Slot) const {
  for (const BarrierFact &Fact : Facts)
    if (Fact.Slot == Slot)
      return &Fact;
  return nullptr;
}

bool BarrierSummary::add(BarrierCause More) {
  if (isAlways() || (Causes | More) == Causes)
    return false;
  if (any(More & BarrierCause::Always)) {
    Causes = BarrierCause::Always;
    Facts.clear();
  } else {
    Causes |= More;
  }
  return true;
}

static FactState joinState(FactState Left, FactState Right) {
  return Left == Right ? Left : FactState::Unknown;
}

bool BarrierSummary::addFact(const Value *Slot, FactState State) {
  if (isAlways())
    return false;
  for (BarrierFact &Fact : Facts)
    if (Fact.Slot == Slot) {
      FactState Joined = joinState(Fact.State, State);
      if (Joined == Fact.State)
        return false;
      Fact.State = Joined;
      return true;
    }
  Facts.push_back({Slot, State});
  return true;
}

bool BarrierSummary::add(const BarrierSummary &Other) {
  bool Changed = add(Other.Causes);
  for (const BarrierFact &Fact : Other.Facts)
    Changed |= addFact(Fact.Slot, Fact.State);
  return Changed;
}

bool BarrierSummary::addSequential(const BarrierSummary &Later) {
  bool Changed = add(Later.Causes);
  if (isAlways())
    return Changed;
  for (const BarrierFact &Fact : Later.Facts) {
    auto It = llvm::find_if(
        Facts, [&](const BarrierFact &Into) { return Into.Slot == Fact.Slot; });
    if (It == Facts.end()) {
      Facts.push_back(Fact);
      Changed = true;
    } else if (It->State != Fact.State) {
      It->State = Fact.State;
      Changed = true;
    }
  }
  return Changed;
}

BarrierSummary BarrierSummary::growth(const BarrierSummary &Now,
                                      const BarrierSummary &Before) {
  BarrierSummary Delta;
  Delta.add(Now.Causes & ~Before.Causes);
  for (const BarrierFact &Fact : Now.Facts) {
    const BarrierFact *Have = Before.findFact(Fact.Slot);
    if (!Have || Have->State != Fact.State)
      Delta.addFact(Fact.Slot, Fact.State);
  }
  return Delta;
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
  return Name.starts_with("__sanitizer_cov_trace_") ||
         Name.starts_with("__sanitizer_cov_load") ||
         Name.starts_with("__sanitizer_cov_store");
}

BarrierCause classifyBarrier(const Instruction &I, SyncDirection Sync) {
  const auto *Call = dyn_cast<CallBase>(&I);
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
  for (const BasicBlock &BB : F)
    for (const Instruction &I : BB) {
      Site S{Policy.classify(I, /*Forward=*/true),
             Policy.classify(I, /*Forward=*/false)};
      if (S.Forward.isNone() && S.Backward.isNone())
        continue;
      Site &Block = Blocks[&BB];
      Block.Forward.addSequential(S.Forward);
      Block.Backward.addSequential(S.Backward);
      Sites.try_emplace(&I, std::move(S));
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
  BarrierSummary Result;
  if (Range.empty() || inBlock(*Range.begin()->getParent(), Forward).isNone())
    return Result;
  for (const Instruction &I : Range)
    Result.addSequential(at(I, Forward));
  return Result;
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
  if (Blocks.empty())
    return Result;

  SmallPtrSet<const BasicBlock *, 8> CoveredSet(llvm::from_range, Covered);
  df_iterator_default_set<const BasicBlock *> Region;
  Region.insert(&Witness);
  auto Search = [&](auto Range) {
    for (auto It = Range.begin(), End = Range.end(); It != End;) {
      if (!CoveredSet.contains(*It) && inBlock(**It, Forward).isAlways())
        It.skipChildren();
      else
        ++It;
    }
  };
  for (const BasicBlock *Block : Covered) {
    if (Forward)
      Search(inverse_depth_first_ext(Block, Region));
    else
      Search(depth_first_ext(Block, Region));
  }

  // Walk the region in the function's block order, so that the facts of a
  // summary come out in the same order on every run.
  SmallVector<const BasicBlock *, 32> Ordered;
  for (const BasicBlock &BB : *Witness.getParent())
    if (Region.contains(&BB))
      Ordered.push_back(&BB);

  // Reaching[B] holds the barriers that reach B by a nonempty path in R.
  // Sent[B] is what B has passed on, so that a block that runs again sends
  // only what it learned since.
  DenseMap<const BasicBlock *, BarrierSummary> Reaching;
  DenseMap<const BasicBlock *, BarrierSummary> Sent;
  SmallVector<const BasicBlock *, 32> Worklist;
  for (const BasicBlock *Block : Ordered)
    if (Block != &Witness && !inBlock(*Block, Forward).isNone())
      Worklist.push_back(Block);
  while (!Worklist.empty()) {
    const BasicBlock *Block = Worklist.pop_back_val();
    // A block's own events come after anything that reached it in the forward
    // direction, and before anything that follows it in the backward one, so
    // in both cases its fact for a slot is the later one.
    BarrierSummary Out =
        Forward ? BarrierSummary::sequence(Reaching[Block],
                                           inBlock(*Block, Forward))
                : BarrierSummary::sequence(inBlock(*Block, Forward),
                                           Reaching[Block]);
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

  for (auto [Index, Block] : enumerate(Covered))
    if (auto It = Reaching.find(Block); It != Reaching.end())
      Result[Index] = It->second;
  return Result;
}

} // namespace mair
