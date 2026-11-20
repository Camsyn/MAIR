#include "MAIR/MAIRBarrierAnalysis.h"

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/AtomicOrdering.h"

using namespace llvm;

namespace mair {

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

bool maySynchronize(const Instruction &I, SyncDirection Direction) {
  if (const auto *Call = dyn_cast<CallBase>(&I))
    return !Call->hasFnAttr(Attribute::NoSync);
  return (Direction != SyncDirection::Release && isAcquireSync(I)) ||
         (Direction != SyncDirection::Acquire && isReleaseSync(I));
}

bool mayFreeHeap(const CallBase &Call) {
  return Call.mayWriteToMemory() && !Call.hasFnAttr(Attribute::NoFree);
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

bool MAIRBarrierAnalysisCore::isBarrierBlock(const BasicBlock &BB,
                                             bool Forward) {
  auto &Memo = Forward ? FwdBarrierBBMemo : BwdBarrierBBMemo;
  auto [It, Inserted] = Memo.try_emplace(&BB, false);
  if (Inserted)
    It->second = hasAnyBarrier(BB, Forward);
  return It->second;
}

bool MAIRBarrierAnalysisCore::hasBarrierBetween(const BasicBlock &BB,
                                                const Instruction *From,
                                                const Instruction *To,
                                                bool Forward) {
  if (From && From == To)
    return false;
  if (!hasAnyBarrier(BB, From, To, Forward))
    return false;
  (Forward ? FwdBarrierBBMemo : BwdBarrierBBMemo)[&BB] = true;
  return true;
}

// Whether a barrier can run between the witness and the observation it
// covers. Forward, From dominates To and the witness is at the end of From;
// backward, To post-dominates From and the witness is at the start of To.
//
// A path counts from the last run of the witness block, so the search stops
// there. The covered block has no such limit:
//
//   H:  call void @barrier()            ; From
//       store i32 0, ptr %p
//       br i1 %c, label %A, label %B
//   B:  store i32 1, ptr %p             ; To, post-dominates H
//       br i1 %done, label %exit, label %A
//   A:  br label %H
//
// H can run again before B does. The call then lies between the earlier
// store in H and the store in B, although it is in neither block "between"
// them. So when a circuit through the covered block avoids the witness
// block, the covered block counts as well.
//
// Both cases together: let G - W be the CFG without the witness block W,
// with its edges reversed for the backward direction. A covered block C has a
// barrier path iff a block B with a barrier reaches C by a nonempty path in
// G - W. For B != C, B runs between W and C; B == C is the circuit through C.
// Above, backward, H reaches itself through A in G - B.
//
// The graph builder asks for every block, and blocks with the same witness
// share their searches. In a large switch, every block where cases join has
// the switch block as its immediate dominator and lies behind most of the
// cases, so one search per covered block is quadratic. A shared reverse walk
// finds the region reaching any covered block in G - W. From all sites of a
// given profile or slot we then flood their successors in this region once.
// An Always block supplies the complete answer downstream, so it can end a
// reverse walk unless it is itself a queried endpoint.
template <class GetBlockBarrier>
static SmallVector<BarrierSummary>
collectBarrierPaths(const BasicBlock &Witness,
                    ArrayRef<const BasicBlock *> Covered, bool Forward,
                    const MAIRBarrierPolicy &Policy, GetBlockBarrier Get) {
  using Blocks = SmallVector<const BasicBlock *, 4>;
  Blocks Always;
  SmallVector<Blocks, 8> Profiles(Policy.profiles().size());
  SmallMapVector<const Value *, Blocks, 4> Slots;
  SmallDenseMap<const BasicBlock *, BarrierSummary, 8> Answers;
  df_iterator_default_set<const BasicBlock *> Region;
  Region.insert(&Witness);
  for (const auto *Block : Covered)
    Answers.try_emplace(Block);

  auto Search = [&](auto Range) {
    for (auto It = Range.begin(), End = Range.end(); It != End;) {
      const BasicBlock *Block = *It;
      const BarrierSummary &Barrier = Get(*Block);
      if (Barrier.Profiles == BarrierKind::Always) {
        Always.push_back(Block);
        if (!Answers.contains(Block)) {
          It.skipChildren();
          continue;
        }
      } else {
        for (auto [Index, Seeds] : enumerate(Profiles))
          if (barrierBlocksProfile(Barrier.Profiles, Index))
            Seeds.push_back(Block);
        for (const Value *Slot : Barrier.LifetimeSlots)
          Slots[Slot].push_back(Block);
      }
      ++It;
    }
  };
  for (const BasicBlock *Block : Covered) {
    if (Forward)
      Search(inverse_depth_first_ext(Block, Region));
    else
      Search(depth_first_ext(Block, Region));
  }

  SmallPtrSet<const BasicBlock *, 32> Seen;
  Blocks Worklist;
  auto Propagate = [&](const Blocks &Seeds, auto Record) {
    Seen.clear();
    auto Mark = [&](const BasicBlock *Next) {
      if (Next == &Witness || !Region.contains(Next) ||
          !Seen.insert(Next).second)
        return;
      if (auto It = Answers.find(Next); It != Answers.end())
        Record(It->second);
      Worklist.push_back(Next);
    };
    auto MarkNext = [&](const BasicBlock *Block) {
      if (Forward)
        for_each(successors(Block), Mark);
      else
        for_each(predecessors(Block), Mark);
    };
    for_each(Seeds, MarkNext);
    while (!Worklist.empty())
      MarkNext(Worklist.pop_back_val());
  };
  Propagate(Always,
            [](BarrierSummary &Result) { Result = BarrierKind::Always; });
  for (unsigned Profile = 0; Profile < Profiles.size(); ++Profile)
    Propagate(Profiles[Profile], [&](BarrierSummary &Result) {
      Result.Profiles = Policy.summarize(static_cast<uint8_t>(Result.Profiles) |
                                         (1u << Profile));
    });
  for (const auto &Entry : Slots)
    Propagate(Entry.second, [&](BarrierSummary &Result) {
      if (Result.Profiles != BarrierKind::Always)
        Result.LifetimeSlots.push_back(Entry.first);
    });
  SmallVector<BarrierSummary> Result;
  for (const BasicBlock *Block : Covered)
    Result.push_back(Answers.find(Block)->second);
  return Result;
}

SmallVector<BarrierSummary> summarizeBarrierPaths(
    const BasicBlock &Witness, ArrayRef<const BasicBlock *> Covered,
    bool Forward, const MAIRBarrierPolicy &Policy,
    const DenseMap<const BasicBlock *, BarrierSummary> &BlockBarriers) {
  if (BlockBarriers.empty())
    return SmallVector<BarrierSummary>(Covered.size());
  const BarrierSummary Empty;
  return collectBarrierPaths(
      Witness, Covered, Forward, Policy,
      [&](const BasicBlock &Block) -> const BarrierSummary & {
        auto It = BlockBarriers.find(&Block);
        return It == BlockBarriers.end() ? Empty : It->second;
      });
}

BitVector
MAIRBarrierAnalysisCore::hasBarrierPaths(const BasicBlock &Witness,
                                         ArrayRef<const BasicBlock *> Covered,
                                         bool Forward) {
  auto Summaries =
      collectBarrierPaths(Witness, Covered, Forward, MAIRBarrierPolicy{},
                          [&](const BasicBlock &Block) {
                            return BarrierSummary(isBarrierBlock(Block, Forward)
                                                      ? BarrierKind::Always
                                                      : BarrierKind::None);
                          });
  BitVector Result(Covered.size());
  for (auto [Index, Summary] : enumerate(Summaries))
    if (Summary.Profiles == BarrierKind::Always)
      Result.set(Index);
  return Result;
}

} // namespace mair
