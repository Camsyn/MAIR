// Pins the semantics of the cross-block barrier queries of MAIRBarrierSites:
// hand-written cases for cycles, irreducible cycles, nested loops and both
// directions, and randomized comparisons against a direct per-pair search.

#include "MAIR/MAIRBarrierAnalysis.h"
#include "MAIRPassTestUtil.h"

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <random>

using namespace mair;

namespace {

bool isBarrierCall(const llvm::Instruction &I) {
  const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
  return Call && Call->getCalledFunction() &&
         Call->getCalledFunction()->getName() == "barrier";
}

BarrierEffect classifyBarrierCall(const llvm::Instruction &I, bool) {
  BarrierEffect Effect;
  Effect.Causes = isBarrierCall(I) ? BarrierCause::Always : BarrierCause::None;
  return Effect;
}

// The path queries for single blocks, in the order of the program: forward
// from the witness to the covered block, backward from the covered block to
// the witness.
class BarrierPaths {
  MAIRBarrierSites Sites;

public:
  explicit BarrierPaths(const llvm::Function &F)
      : Sites(F, MAIRBarrierPolicy{classifyBarrierCall}) {}
  bool fwd(const llvm::BasicBlock &From, const llvm::BasicBlock &To) const {
    return !Sites.paths(From, {&To}, /*Forward=*/true)[0].isNone();
  }
  bool bwd(const llvm::BasicBlock &From, const llvm::BasicBlock &To) const {
    return !Sites.paths(To, {&From}, /*Forward=*/false)[0].isNone();
  }
  const MAIRBarrierSites &sites() const { return Sites; }
};

const llvm::BasicBlock &block(const llvm::Function &F, llvm::StringRef Name) {
  for (const llvm::BasicBlock &BB : F)
    if (BB.getName() == Name)
      return BB;
  llvm_unreachable("missing block");
}

// The definition the analysis implements, searched separately for each pair.
// Forward: a barrier block other than both ends reaches To without passing
// From, or To has a barrier and lies on a cycle that avoids From. Backward:
// the same with the edges reversed, From the covered block and To the
// witness.
template <typename Predicate>
bool referenceBarrierPath(const llvm::BasicBlock &From,
                          const llvm::BasicBlock &To, bool Forward,
                          Predicate HasBarrier) {
  const llvm::BasicBlock &Witness = Forward ? From : To;
  const llvm::BasicBlock &Covered = Forward ? To : From;
  llvm::df_iterator_default_set<const llvm::BasicBlock *> Region;
  Region.insert(&Witness);
  if (Forward)
    for (const llvm::BasicBlock *BB :
         llvm::inverse_depth_first_ext(&Covered, Region))
      (void)BB;
  else
    for (const llvm::BasicBlock *BB : llvm::depth_first_ext(&Covered, Region))
      (void)BB;
  for (const llvm::BasicBlock *BB : Region)
    if (BB != &From && BB != &To && HasBarrier(BB))
      return true;
  auto InRegion = [&](const llvm::BasicBlock *BB) {
    return BB != &Witness && Region.contains(BB);
  };
  bool OnCycle = Forward ? llvm::any_of(successors(&Covered), InRegion)
                         : llvm::any_of(predecessors(&Covered), InRegion);
  return &From != &To && OnCycle && HasBarrier(&Covered);
}

TEST(MAIRBarrierAnalysis, CountsTheCoveredBlockOnlyWhenItRunsAgain) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @self(i1 %c) {
entry:
  br label %A
A:
  call void @barrier()
  br i1 %c, label %A, label %exit
exit:
  ret void
}
define void @once(i1 %c) {
entry:
  br label %A
A:
  call void @barrier()
  br label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  const llvm::Function &Self = *M->getFunction("self");
  const llvm::Function &Once = *M->getFunction("once");
  BarrierPaths SelfBA(Self), OnceBA(Once);
  // A runs again before the next run of exit or after one of entry.
  EXPECT_TRUE(SelfBA.fwd(block(Self, "entry"), block(Self, "A")));
  EXPECT_TRUE(SelfBA.bwd(block(Self, "A"), block(Self, "exit")));
  EXPECT_FALSE(OnceBA.fwd(block(Once, "entry"), block(Once, "A")));
  EXPECT_FALSE(OnceBA.bwd(block(Once, "A"), block(Once, "exit")));
  // The witness block never counts, even on a cycle.
  EXPECT_FALSE(SelfBA.fwd(block(Self, "A"), block(Self, "exit")));
  EXPECT_FALSE(SelfBA.bwd(block(Self, "entry"), block(Self, "A")));
}

TEST(MAIRBarrierAnalysis, FollowsNestedLoopsInBothDirections) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(i1 %c1, i1 %c2) {
entry:
  br label %outer
outer:
  br label %inner
inner:
  br i1 %c1, label %body, label %latch
body:
  call void @barrier()
  br label %inner
latch:
  br i1 %c2, label %outer, label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  const llvm::Function &F = *M->getFunction("f");
  auto B = [&](llvm::StringRef Name) -> const llvm::BasicBlock & {
    return block(F, Name);
  };
  BarrierPaths BA(F);
  // body reaches inner without passing outer.
  EXPECT_TRUE(BA.fwd(B("outer"), B("inner")));
  // body reaches latch only through inner.
  EXPECT_FALSE(BA.fwd(B("inner"), B("latch")));
  // The outer backedge leads around through the inner loop.
  EXPECT_TRUE(BA.fwd(B("entry"), B("outer")));
  EXPECT_TRUE(BA.fwd(B("entry"), B("exit")));
  // body is the covered block and does not run again before inner.
  EXPECT_FALSE(BA.bwd(B("body"), B("inner")));
  EXPECT_TRUE(BA.bwd(B("inner"), B("latch")));
  EXPECT_TRUE(BA.bwd(B("latch"), B("exit")));
  EXPECT_TRUE(BA.bwd(B("outer"), B("exit")));
}

TEST(MAIRBarrierAnalysis, FollowsIrreducibleCycles) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(i1 %c, i1 %d, i1 %e) {
entry:
  call void @barrier()
  br i1 %c, label %X, label %Y
X:
  br i1 %d, label %Y, label %exit
Y:
  call void @barrier()
  br i1 %e, label %X, label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  const llvm::Function &F = *M->getFunction("f");
  auto B = [&](llvm::StringRef Name) -> const llvm::BasicBlock & {
    return block(F, Name);
  };
  BarrierPaths BA(F);
  // Y reaches X through its second entry.
  EXPECT_TRUE(BA.fwd(B("entry"), B("X")));
  EXPECT_TRUE(BA.fwd(B("entry"), B("exit")));
  // Y itself is covered and runs again through X.
  EXPECT_TRUE(BA.fwd(B("entry"), B("Y")));
  EXPECT_TRUE(BA.bwd(B("X"), B("exit")));
  EXPECT_TRUE(BA.bwd(B("Y"), B("exit")));
  EXPECT_FALSE(BA.bwd(B("entry"), B("entry")));
  EXPECT_FALSE(BA.fwd(B("Y"), B("Y")));
}

TEST(MAIRBarrierAnalysis, IgnoresBarriersOutsideTheRegion) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(i1 %c) {
entry:
  call void @barrier()
  br i1 %c, label %A, label %B
A:
  br label %J
B:
  br label %J
J:
  br label %after
after:
  call void @barrier()
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  const llvm::Function &F = *M->getFunction("f");
  auto B = [&](llvm::StringRef Name) -> const llvm::BasicBlock & {
    return block(F, Name);
  };
  BarrierPaths BA(F);
  EXPECT_FALSE(BA.fwd(B("entry"), B("J")));
  EXPECT_FALSE(BA.bwd(B("entry"), B("J")));
  EXPECT_FALSE(BA.fwd(B("J"), B("after")));
  EXPECT_FALSE(BA.bwd(B("J"), B("after")));
}

// Random graphs with self loops, irreducible cycles, unreachable blocks and
// blocks that cannot return, compared on every ordered pair of blocks.
llvm::Function &generateFunction(llvm::Module &M, std::mt19937 &Rng) {
  llvm::LLVMContext &Ctx = M.getContext();
  llvm::Type *VoidTy = llvm::Type::getVoidTy(Ctx);
  llvm::Type *I32Ty = llvm::Type::getInt32Ty(Ctx);
  const unsigned NumBlocks = 2 + Rng() % 11;
  llvm::Function *F =
      llvm::Function::Create(llvm::FunctionType::get(VoidTy, {I32Ty}, false),
                             llvm::GlobalValue::ExternalLinkage, "f", M);
  llvm::FunctionCallee Barrier =
      M.getOrInsertFunction("barrier", llvm::FunctionType::get(VoidTy, false));
  std::vector<llvm::BasicBlock *> Blocks;
  for (unsigned I = 0; I < NumBlocks; ++I)
    Blocks.push_back(llvm::BasicBlock::Create(Ctx, "b" + llvm::Twine(I), F));
  for (llvm::BasicBlock *BB : Blocks) {
    llvm::IRBuilder<> Builder(BB);
    if (Rng() % 3 == 0)
      Builder.CreateCall(Barrier);
    // The entry block cannot be a successor.
    auto Pick = [&] { return Blocks[1 + Rng() % (NumBlocks - 1)]; };
    unsigned NumSuccs = Rng() % 4;
    if (NumSuccs == 0) {
      Builder.CreateRetVoid();
      continue;
    }
    llvm::SwitchInst *Switch =
        Builder.CreateSwitch(F->getArg(0), Pick(), NumSuccs - 1);
    for (unsigned I = 1; I < NumSuccs; ++I)
      Switch->addCase(Builder.getInt32(I), Pick());
  }
  return *F;
}

TEST(MAIRBarrierAnalysis, MatchesPerPairSearchOnRandomGraphs) {
  std::mt19937 Rng(20261113);
  auto HasBarrier = [](const llvm::BasicBlock *BB) {
    return llvm::any_of(*BB, isBarrierCall);
  };
  for (unsigned Round = 0; Round < 300; ++Round) {
    llvm::LLVMContext Ctx;
    llvm::Module M("random", Ctx);
    llvm::Function &F = generateFunction(M, Rng);
    ASSERT_FALSE(llvm::verifyFunction(F, &llvm::errs()));
    BarrierPaths BA(F);
    llvm::SmallVector<const llvm::BasicBlock *, 16> Blocks;
    for (const llvm::BasicBlock &BB : F)
      Blocks.push_back(&BB);
    for (const llvm::BasicBlock &Witness : F) {
      // Every block as covered block at once, as the graph builder asks.
      auto Fwd = BA.sites().paths(Witness, Blocks, /*Forward=*/true);
      auto Bwd = BA.sites().paths(Witness, Blocks, /*Forward=*/false);
      for (auto [I, Covered] : llvm::enumerate(Blocks)) {
        SCOPED_TRACE(("round " + llvm::Twine(Round) + ": witness " +
                      Witness.getName() + ", covered " + Covered->getName())
                         .str());
        EXPECT_EQ(BA.fwd(Witness, *Covered),
                  referenceBarrierPath(Witness, *Covered, true, HasBarrier));
        EXPECT_EQ(Fwd[I].isAlways(), BA.fwd(Witness, *Covered));
        EXPECT_EQ(BA.bwd(*Covered, Witness),
                  referenceBarrierPath(*Covered, Witness, false, HasBarrier));
        EXPECT_EQ(Bwd[I].isAlways(), BA.bwd(*Covered, Witness));
      }
    }
  }
}

bool callsFunction(const llvm::Instruction &I, llvm::StringRef Name) {
  const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
  return Call && Call->getCalledFunction() &&
         Call->getCalledFunction()->getName() == Name;
}

bool restrictsEveryObject(const MemoryObject &) { return true; }

// Calls to @sync, @free and @always have the cause of their name; @fact adds
// only a fact that the policy attaches meaning to.
BarrierEffect classifyNamedCall(const llvm::Instruction &I, bool) {
  BarrierEffect Effect;
  if (callsFunction(I, "sync"))
    Effect.Causes |= BarrierCause::Sync;
  if (callsFunction(I, "free"))
    Effect.Causes |= BarrierCause::Free;
  if (callsFunction(I, "always"))
    Effect.Causes |= BarrierCause::Always;
  if (callsFunction(I, "fact"))
    ++Effect.Closes;
  return Effect;
}

TEST(MAIRBarrierAnalysis, CausesAndFactsMatchPerFactSearch) {
  std::mt19937 Rng(20261120);
  MAIRBarrierPolicy Policy{classifyNamedCall, nullptr, restrictsEveryObject};
  for (unsigned Round = 0; Round < 100; ++Round) {
    llvm::LLVMContext Ctx;
    llvm::Module Module("mixed", Ctx);
    auto &Function = generateFunction(Module, Rng);
    auto *VoidFn = llvm::FunctionType::get(llvm::Type::getVoidTy(Ctx), false);
    // Always is rarer, so that the other facts show behind it.
    std::pair<llvm::StringRef, unsigned> Calls[] = {
        {"sync", 3}, {"free", 3}, {"fact", 3}, {"always", 8}};
    llvm::SmallVector<const llvm::BasicBlock *> Covered;
    for (auto &Block : Function) {
      llvm::IRBuilder<> Builder(Block.getTerminator());
      for (auto [Name, Rarity] : Calls)
        if (Rng() % Rarity == 0)
          Builder.CreateCall(Module.getOrInsertFunction(Name, VoidFn));
      if (Rng() % 2 == 0)
        Covered.push_back(&Block);
    }
    ASSERT_FALSE(llvm::verifyFunction(Function, &llvm::errs()));
    MAIRBarrierSites Sites(Function, Policy);
    for (const auto &Witness : Function)
      for (bool Forward : {true, false}) {
        auto Results = Sites.paths(Witness, Covered, Forward);
        for (auto [Target, Result] : llvm::zip_equal(Covered, Results)) {
          auto Reaches = [&](auto HasFact) {
            return referenceBarrierPath(Forward ? Witness : *Target,
                                        Forward ? *Target : Witness, Forward,
                                        [&](const llvm::BasicBlock *Block) {
                                          return llvm::any_of(*Block, HasFact);
                                        });
          };
          auto Calling = [](llvm::StringRef Name) {
            return [Name](const llvm::Instruction &I) {
              return callsFunction(I, Name);
            };
          };
          bool Always = Reaches(Calling("always"));
          EXPECT_EQ(Result.isAlways(), Always);
          if (Always)
            continue;
          EXPECT_EQ(any(Result.getCauses() & BarrierCause::Sync),
                    Reaches(Calling("sync")));
          EXPECT_EQ(any(Result.getCauses() & BarrierCause::Free),
                    Reaches(Calling("free")));
          // A fact closes only the forward direction.
          EXPECT_EQ(Result.hasFact(), Forward && Reaches(Calling("fact")));
        }
      }
  }
}

} // namespace
