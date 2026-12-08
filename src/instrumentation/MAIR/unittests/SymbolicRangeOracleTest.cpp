#include "MAIR/Analysis/SymbolicRangeOracle.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/MAOpt.h"
#include "MAIR/Transforms/LocationMergePass.h"
#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIRPassTestUtil.h"
#include "llvm/Analysis/LazyValueInfo.h"

using namespace mair;

namespace {

#if defined(__LP64__)
static_assert(sizeof(AbstractAccess) == 56,
              "AbstractAccess must retain its 56-byte fast-path layout");
static_assert(sizeof(Observation) == 168,
              "Observation must retain its 168-byte arena slab layout");
#endif

MAIRGraph buildGraphWithFAM(llvm::Function &F,
                            llvm::FunctionAnalysisManager &FAM,
                            llvm::PassInstrumentationCallbacks &PIC,
                            MAIRGraphAnalysisManager &AM) {
  registerLoopAnalyses(FAM, PIC);
  normalizeMAIRLoops(F, FAM);
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  return createGraphWithFunctionAnalyses(
      F, FAM, MAIROptimizationConfig::forAddressSanitizer());
}

struct ScopedSymbolicSolver {
  bool Prev;
  explicit ScopedSymbolicSolver(bool Enable) : Prev(isSymbolicSolverEnabled()) {
    setSymbolicSolverEnabled(Enable);
  }
  ~ScopedSymbolicSolver() { setSymbolicSolverEnabled(Prev); }
};

TEST(SymbolicRangeOracleTest,
     BitmaskIndexedAccessIsCoveredByConcreteRangeWhenWidthFits) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define void @covers_1b(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %slot = and i64 %idx, 63
  %addr = getelementptr inbounds i8, ptr %p, i64 %slot
  store i8 1, ptr %addr, align 1
  ret void
}

define void @rejects_2b_overflow(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %slot = and i64 %idx, 63
  %addr = getelementptr inbounds i8, ptr %p, i64 %slot
  store i16 1, ptr %addr, align 1
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  {
    llvm::Function &F = *M->getFunction("covers_1b");
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    EXPECT_FALSE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("rejects_2b_overflow");
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    EXPECT_TRUE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(totalObservations(Graph), 2u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(SymbolicRangeOracleTest,
     IntraROECoversSymbolicStoreUnderConcreteStoreAndKeepsPreMemsetAccess) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define void @concrete_covers_symbolic_same_pp(ptr %p, i64 %idx) {
entry:
  store i128 0, ptr %p, align 16
  %slot = and i64 %idx, 15
  %addr = getelementptr inbounds i8, ptr %p, i64 %slot
  store i8 3, ptr %addr, align 1
  ret void
}

define i8 @pre_memset_load_is_preserved(ptr %p) {
entry:
  %v = load i8, ptr %p, align 1
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 16, i1 false)
  ret i8 %v
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  {
    llvm::Function &F = *M->getFunction("concrete_covers_symbolic_same_pp");
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    EXPECT_EQ(observationCount(Graph, "entry"), 2u);

    EXPECT_FALSE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("pre_memset_load_is_preserved");
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    EXPECT_TRUE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(totalObservations(Graph), 2u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(SymbolicRangeOracleTest,
     ConstraintSystemProvesTwoVariableRelationalContainmentAcrossDiamond) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define i32 @relational_ok(ptr %p, i64 %len, i64 %off, i1 %flag) {
entry:
  %has_space = icmp uge i64 %len, 4
  br i1 %has_space, label %check, label %bail
check:
  %max_off = add i64 %len, -4
  %in_bounds = icmp ule i64 %off, %max_off
  br i1 %in_bounds, label %split, label %bail
split:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %len, i1 false)
  br i1 %flag, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %gep = getelementptr inbounds nuw i8, ptr %p, i64 %off
  %v = load i32, ptr %gep, align 1
  ret i32 %v
bail:
  ret i32 0
}

define i32 @relational_signed_wrap_rejected(ptr %p, i64 %len, i64 %off, i1 %flag) {
entry:
  %has_space = icmp uge i64 %len, 4
  br i1 %has_space, label %check, label %bail
check:
  %max_off = add i64 %len, -4
  %in_bounds = icmp ule i64 %off, %max_off
  br i1 %in_bounds, label %split, label %bail
split:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %len, i1 false)
  br i1 %flag, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  ; Without `nuw` or `%off >=s 0`, `%off = 2^63` steps backward by `-2^63`!
  %gep = getelementptr inbounds i8, ptr %p, i64 %off
  %v = load i32, ptr %gep, align 1
  ret i32 %v
bail:
  ret i32 0
}

define i32 @relational_off_by_one(ptr %p, i64 %len, i64 %off, i1 %flag) {
entry:
  %has_space = icmp uge i64 %len, 4
  br i1 %has_space, label %check, label %bail
check:
  %max_off = add i64 %len, -3
  %in_bounds = icmp ule i64 %off, %max_off
  br i1 %in_bounds, label %split, label %bail
split:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %len, i1 false)
  br i1 %flag, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %gep = getelementptr inbounds i8, ptr %p, i64 %off
  %v = load i32, ptr %gep, align 1
  ret i32 %v
bail:
  ret i32 0
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  // Default (-mair-symbolic-solver=false): Tier-3 relational solver is skipped.
  EXPECT_FALSE(isSymbolicSolverEnabled());
  {
    llvm::Function &F = *M->getFunction("relational_ok");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    EXPECT_TRUE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "join"), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  ScopedSymbolicSolver EnableSolver(true);
  {
    llvm::Function &F = *M->getFunction("relational_ok");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    EXPECT_FALSE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "join"), 0u);
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("relational_off_by_one");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    EXPECT_TRUE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "join"), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("relational_signed_wrap_rejected");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    EXPECT_TRUE(
        runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "join"), 1u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(SymbolicRangeOracleTest,
     LPOCDynamicRangeCoversFirstAndLastElementUnderPositiveBound) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define i32 @guarded_loop(ptr %a, i32 %n) {
entry:
  %pos = icmp ugt i32 %n, 0
  br i1 %pos, label %loop, label %empty
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %idx = zext i32 %i to i64
  %p = getelementptr inbounds i32, ptr %a, i64 %idx
  store i32 %i, ptr %p, align 4
  %next = add nuw i32 %i, 1
  %more = icmp ult i32 %next, %n
  br i1 %more, label %loop, label %exit
exit:
  %first = load i32, ptr %a, align 4
  %last_i32 = add i32 %n, -1
  %last_idx = zext i32 %last_i32 to i64
  %last_ptr = getelementptr inbounds i32, ptr %a, i64 %last_idx
  %last = load i32, ptr %last_ptr, align 4
  %sum = add i32 %first, %last
  ret i32 %sum
empty:
  ret i32 0
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("guarded_loop");
  // Default (-mair-symbolic-solver=false) skips loop-guard symbolic-covers-
  // concrete proofs; enabling the solver eliminates both exit loads.
  {
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 3u);
    EXPECT_TRUE(Graph.verify());
  }

  ScopedSymbolicSolver EnableSolver(true);
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  MAIRGraphAnalysisManager AM;
  MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);

  runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
  runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM);
  runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);

  EXPECT_EQ(totalObservations(Graph), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(SymbolicRangeOracleTest,
     LocationMergeJoinsNegativeConstantOffsetWithZeroAndPositiveOffsets) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p) {
entry:
  store i32 1, ptr %p, align 4
  %prev = getelementptr inbounds i32, ptr %p, i64 -1
  store i32 0, ptr %prev, align 4
  %next = getelementptr inbounds i32, ptr %p, i64 1
  store i32 2, ptr %next, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph =
      buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, nullptr);

  runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
  EXPECT_FALSE(
      runPassOnGraphTree(LocationMergePass(), Graph, AM).areAllPreserved());
  EXPECT_EQ(totalObservations(Graph), 1u);
  const ProgramPoint *PP = nullptr;
  for (const ProgramPoint &Cand : testProgramPoints(Graph))
    if (!Cand.empty())
      PP = &Cand;
  ASSERT_NE(PP, nullptr);
  const AbstractAccess *Merged = PP->begin()->getContiguousRegion();
  ASSERT_NE(Merged, nullptr);
  ASSERT_TRUE(Merged->getSize().isConstant());
  EXPECT_EQ(Merged->getSize().getConstant(), 12u);
  EXPECT_EQ(Merged->getAlign(), llvm::Align(4));
  EXPECT_TRUE(Graph.verify());
}

TEST(SymbolicRangeOracleTest,
     LocationMergeAbutsDynamicPrefixRangeWithTrailingSentinelStore) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @append_nul(ptr %dst, i32 %len32, i32 %outer_trips) {
entry:
  %pos = icmp ugt i32 %len32, 0
  %has_outer = icmp ugt i32 %outer_trips, 0
  %go = and i1 %pos, %has_outer
  %end_idx = zext i32 %len32 to i64
  br i1 %go, label %outer, label %done
outer:
  %k = phi i32 [ 0, %entry ], [ %k_next, %inner_exit ]
  br label %loop
loop:
  %i = phi i32 [ 0, %outer ], [ %next, %loop ]
  %idx = zext i32 %i to i64
  %p = getelementptr inbounds i8, ptr %dst, i64 %idx
  store i8 65, ptr %p, align 1
  %next = add nuw i32 %i, 1
  %more = icmp ult i32 %next, %len32
  br i1 %more, label %loop, label %inner_exit
inner_exit:
  %end_ptr = getelementptr inbounds i8, ptr %dst, i64 %end_idx
  store i8 0, ptr %end_ptr, align 1
  %k_next = add nuw i32 %k, 1
  %outer_more = icmp ult i32 %k_next, %outer_trips
  br i1 %outer_more, label %outer, label %done
done:
  ret void
}

define void @rejects_wrapping_u64_sentinel(ptr %dst, i64 %unbounded) {
entry:
  %p0 = getelementptr i8, ptr %dst, i64 0
  store i8 1, ptr %p0, align 1
  %pend = getelementptr i8, ptr %dst, i64 %unbounded
  store i8 0, ptr %pend, align 1
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  {
    llvm::Function &F = *M->getFunction("append_nul");
    {
      llvm::PassInstrumentationCallbacks PIC;
      llvm::FunctionAnalysisManager FAM;
      MAIRGraphAnalysisManager AM;
      MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);

      MAIRGraphPassManager PM;
      buildMAIRGraphO1Pipeline(PM);
      PM.run(Graph, AM);
      // Without -mair-symbolic-solver, inner LPOC + outer LIOM still hoist both
      // observations, leaving 2 observations before solver-backed abutment.
      EXPECT_EQ(totalObservations(Graph), 2u);
      EXPECT_TRUE(Graph.verify());
    }

    ScopedSymbolicSolver EnableSolver(true);
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);

    MAIRGraphPassManager PM;
    buildMAIRGraphO1Pipeline(PM);
    PM.run(Graph, AM);
    // With -mair-symbolic-solver, LocationMerge joins dst[0..len32) and
    // dst[len32] into a single [dst, len32 + 1) observation!
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("rejects_wrapping_u64_sentinel");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    ProgramPoint *PP0 = nullptr;
    for (ProgramPoint &Cand : Graph)
      if (!Cand.empty()) {
        PP0 = &Cand;
        break;
      }
    ASSERT_NE(PP0, nullptr);
    ASSERT_EQ(PP0->size(), 2u);
    llvm::Argument &Unbounded = *F.getArg(1);
    MAIRScalarExpr UnboundedExpr = Graph.createValueExpr(Unbounded);
    Observation &FirstObs = *PP0->begin();
    AbstractAccess VarPrefix(FirstObs.getBase(), AbstractValue::constant(0),
                             AbstractValue());
    VarPrefix.setSizeExpr(UnboundedExpr);
    Observation *SecondObs = &*std::next(PP0->begin());
    ProgramPoint &Scratch = Graph.createProgramPoint(PP0->getSite());
    Observation &VarObs = Scratch.addObservation(
        Observation(const_cast<llvm::Instruction *>(FirstObs.getInstruction()),
                    MemoryRegion(VarPrefix), AccessKind::Write));
    SymbolicRangeOracle Oracle(Graph);
    EXPECT_FALSE(
        Oracle.tryMergeContiguous(VarObs, *SecondObs, &PP0->getAnchor()));
  }
}

TEST(SymbolicRangeOracleTest,
     LVICoversBranchPhiSwitchNegativeAndRangeMetadataByDefault) {
  EXPECT_FALSE(isSymbolicSolverEnabled());
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define void @branch_guarded_ok(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %ok = icmp ult i64 %idx, 16
  br i1 %ok, label %then, label %exit
then:
  %gep = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 1, ptr %gep, align 4
  br label %exit
exit:
  ret void
}

define void @branch_guarded_off_by_one(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %ok = icmp ule i64 %idx, 16
  br i1 %ok, label %then, label %exit
then:
  %gep = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 1, ptr %gep, align 4
  br label %exit
exit:
  ret void
}

define void @phi_join_covered(ptr %p, i1 %cond) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  br i1 %cond, label %left, label %right
left:
  br label %join
right:
  br label %join
join:
  %idx = phi i64 [ 2, %left ], [ 11, %right ]
  %gep = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 7, ptr %gep, align 4
  ret void
}

define void @switch_cases_covered(ptr %p, i64 %tag) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 32, i1 false)
  switch i64 %tag, label %exit [
    i64 1, label %hit
    i64 4, label %hit
    i64 7, label %hit
  ]
hit:
  %gep = getelementptr inbounds i32, ptr %p, i64 %tag
  store i32 9, ptr %gep, align 4
  br label %exit
exit:
  ret void
}

define void @signed_negative_interior_ok(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 16, i1 false)
  %lo = icmp sge i64 %idx, -2
  %hi = icmp slt i64 %idx, 6
  %ok = and i1 %lo, %hi
  br i1 %ok, label %then, label %exit
then:
  %mid = getelementptr inbounds i8, ptr %p, i64 8
  %addr = getelementptr inbounds i8, ptr %mid, i64 %idx
  store i8 3, ptr %addr, align 1
  br label %exit
exit:
  ret void
}

define void @range_metadata_covered(ptr %p, ptr %idx_slot) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %idx = load i64, ptr %idx_slot, align 8, !range !0
  %gep = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 5, ptr %gep, align 4
  ret void
}

; Regression for PostDom coverage when a post-dominating block defines a local
; index instruction that does NOT dominate the earlier concrete observation.
define void @postdom_local_index_does_not_crash(ptr %p, ptr %idx_slot, i1 %c) {
entry:
  store i32 1, ptr %p, align 4
  br i1 %c, label %left, label %right
left:
  br label %exit
right:
  br label %exit
exit:
  %late_idx = load i64, ptr %idx_slot, align 8
  %gep = getelementptr inbounds i32, ptr %p, i64 %late_idx
  store i32 2, ptr %gep, align 4
  ret void
}

!0 = !{i64 0, i64 16}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  auto RunROE = [&](llvm::StringRef Name, bool CheckFAMCache = false) {
    llvm::Function &F = *M->getFunction(Name);
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_TRUE(Graph.verify());
    if (CheckFAMCache)
      EXPECT_NE(FAM.getCachedResult<llvm::LazyValueAnalysis>(F), nullptr);
    return totalObservations(Graph);
  };

  EXPECT_EQ(RunROE("branch_guarded_ok", /*CheckFAMCache=*/true), 1u);
  EXPECT_EQ(RunROE("branch_guarded_off_by_one"), 2u);
  EXPECT_EQ(RunROE("phi_join_covered"), 1u);
  EXPECT_EQ(RunROE("switch_cases_covered"), 1u);
  EXPECT_EQ(RunROE("signed_negative_interior_ok"), 1u);
  // range_metadata_covered has 1 load from %idx_slot + 1 memset on %p (store to
  // %p[%idx] is eliminated!).
  EXPECT_EQ(RunROE("range_metadata_covered"), 2u);
  EXPECT_EQ(RunROE("postdom_local_index_does_not_crash"), 3u);
}

TEST(SymbolicRangeOracleTest,
     IntraROEPreservesAccessesBeforePinnedSymbolicMemset) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define i8 @pre_symbolic_offset_memset(ptr %p, i64 %off) {
entry:
  %q = getelementptr inbounds i8, ptr %p, i64 %off
  %v = load i8, ptr %q, align 1
  call void @llvm.memset.p0.i64(ptr %q, i8 0, i64 16, i1 false)
  ret i8 %v
}

define i8 @pre_symbolic_len_memset(ptr %p, i64 %len) {
entry:
  %ok = icmp uge i64 %len, 16
  br i1 %ok, label %body, label %exit
body:
  %v = load i8, ptr %p, align 1
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %len, i1 false)
  ret i8 %v
exit:
  ret i8 0
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  ScopedSymbolicSolver EnableSolver(true);

  for (llvm::StringRef Name :
       {"pre_symbolic_offset_memset", "pre_symbolic_len_memset"}) {
    llvm::Function &F = *M->getFunction(Name);
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 2u) << "Failed on " << Name.str();
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(SymbolicRangeOracleTest,
     SolverSoundnessRejectsUnconstrainedSignedAndNegativeNonZExtAndLateAssume) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)
declare void @llvm.assume(i1 noundef)
declare void @may_exit_if_bad(i64)

; Bug 1: SignedCS non-empty from %x <=s 10, while %y is completely unbounded.
define i32 @unbounded_signed_var_with_other_signed_branch(ptr %p, i64 %x, i64 %y) {
entry:
  %guard = icmp sle i64 %x, 10
  br i1 %guard, label %then, label %exit
then:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %q = getelementptr inbounds i8, ptr %p, i64 %y
  %v = load i32, ptr %q, align 4
  ret i32 %v
exit:
  ret i32 0
}

; Bug 2: %off != 0 && %off <=s 50 allows %off = -8 (OOB for [1, 101)).
define i32 @negative_signed_offset_not_zext(ptr %p, i64 %off) {
entry:
  %nz = icmp ne i64 %off, 0
  %hi = icmp sle i64 %off, 50
  %ok = and i1 %nz, %hi
  br i1 %ok, label %then, label %exit
then:
  %base1 = getelementptr inbounds i8, ptr %p, i64 1
  call void @llvm.memset.p0.i64(ptr %base1, i8 0, i64 100, i1 false)
  %q = getelementptr i8, ptr %p, i64 %off
  %v = load i32, ptr %q, align 4
  ret i32 %v
exit:
  ret i32 0
}

; Bug 3: @llvm.assume in the same block AFTER a call that may not return must
; not cover an earlier memory access before the call.
define i32 @same_block_assume_after_may_exit(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %q = getelementptr inbounds nuw i32, ptr %p, i64 %idx
  %v = load i32, ptr %q, align 4
  call void @may_exit_if_bad(i64 %idx)
  %ok = icmp ult i64 %idx, 16
  call void @llvm.assume(i1 %ok)
  ret i32 %v
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  ScopedSymbolicSolver EnableSolver(true);

  for (llvm::StringRef Name : {"unbounded_signed_var_with_other_signed_branch",
                               "negative_signed_offset_not_zext",
                               "same_block_assume_after_may_exit"}) {
    llvm::Function &F = *M->getFunction(Name);
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 2u)
        << "Unsoundly eliminated in " << Name.str();
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(SymbolicRangeOracleTest,
     RejectsTruncating64BitGEPIndexOn32BitAddressSpaceAndClearsRelationMemo) {
  {
    llvm::LLVMContext Ctx;
    auto M = parseModule(R"IR(
target datalayout = "e-p:32:32-i64:64"
declare void @llvm.memset.p0.i32(ptr, i8, i32, i1 immarg)

define i8 @truncating_i64_index_on_p32(ptr %p, i64 %raw) {
entry:
  ; 0x80000000 is non-negative in i64, but truncates to -2147483648 in 32-bit GEP!
  %masked = and i64 %raw, 2147483648
  %q = getelementptr i8, ptr %p, i64 %masked
  %v = load i8, ptr %q, align 1
  ret i8 %v
}
)IR",
                         Ctx);
    ASSERT_TRUE(M);
    llvm::Function &F = *M->getFunction("truncating_i64_index_on_p32");
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    SymbolicRangeOracle Oracle(Graph);
    const Observation *Obs = nullptr;
    for (const ProgramPoint &PP : Graph)
      if (!PP.empty()) {
        Obs = &*PP.begin();
        break;
      }
    ASSERT_NE(Obs, nullptr);
    EXPECT_FALSE(Oracle.getFastOuterBounds(*Obs).has_value());
  }

  {
    llvm::LLVMContext Ctx;
    auto M = parseModule(R"IR(
define void @memo_invalidation(ptr %p, i64 %n, i64 %m) {
entry:
  %lo = icmp uge i64 %n, 8
  %hi = icmp ule i64 %n, 64
  %m_ok = icmp eq i64 %m, 4
  %ok1 = and i1 %lo, %hi
  %ok = and i1 %ok1, %m_ok
  br i1 %ok, label %body, label %exit
body:
  %n4 = add nuw i64 %n, 4
  %p4 = getelementptr inbounds nuw i8, ptr %p, i64 %n
  store i32 1, ptr %p, align 4
  store i32 2, ptr %p4, align 4
  ret void
exit:
  ret void
}
)IR",
                         Ctx);
    ASSERT_TRUE(M);
    ScopedSymbolicSolver EnableSolver(true);
    llvm::Function &F = *M->getFunction("memo_invalidation");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);

    ProgramPoint *BodyPP = nullptr;
    for (ProgramPoint &PP : Graph)
      if (!PP.empty() && PP.getBasicBlock() &&
          PP.getBasicBlock()->getName() == "body")
        BodyPP = &PP;
    ASSERT_NE(BodyPP, nullptr);
    ASSERT_EQ(BodyPP->size(), 2u);
    Observation &First = *BodyPP->begin();
    Observation &Second = *std::next(BodyPP->begin());
    const llvm::Instruction *CtxI = &BodyPP->getAnchor();

    // Give First a symbolic size %m (== 4) via mergeContiguous so relate(First,
    // Second) enters RelationMemo and caches Unknown.
    AbstractAccess NarrowSym(F.getArg(0), AbstractValue::constant(0),
                             AbstractValue::symbol(*F.getArg(2)),
                             llvm::Align(4));
    ProgramPoint &Scratch = Graph.createProgramPoint(BodyPP->getSite());
    Observation &Dummy1 = Scratch.addObservation(
        Observation(const_cast<llvm::Instruction *>(First.getInstruction()),
                    MemoryRegion(NarrowSym), AccessKind::Write));
    Graph.getOptimizationConfig().initializeObservation(Dummy1);
    ASSERT_TRUE(First.mergeContiguous(Dummy1, NarrowSym));

    SymbolicRangeOracle Oracle(Graph, getOptionalSE(Graph, AM),
                               getOptionalAC(Graph, AM),
                               getOptionalLVI(Graph, AM));
    EXPECT_EQ(Oracle.relate(First, Second, CtxI), RangeRelation::Unknown);

    // Mutate First in-place to symbolic [0, %n + 4) (which contains [%n,
    // %n+4)!) and invalidate First. Stale RelationMemo would return Unknown!
    const llvm::Value &N4 = BodyPP->getBasicBlock()->front();
    AbstractAccess WideSym(F.getArg(0), AbstractValue::constant(0),
                           AbstractValue::symbol(N4), llvm::Align(4));
    ASSERT_TRUE(First.mergeContiguous(Dummy1, WideSym));
    Oracle.invalidate(First);
    EXPECT_EQ(Oracle.relate(First, Second, CtxI), RangeRelation::AContainsB);
  }
}

TEST(SymbolicRangeOracleTest,
     FastPathCoversURemUMinCompositeLVIAndMergesMultiDimGEPWithoutSolver) {
  EXPECT_FALSE(isSymbolicSolverEnabled());
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
%struct.Pair = type { i32, i32 }
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)
declare i64 @llvm.umin.i64(i64, i64)

define void @urem_non_pow2_covered(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %rem = urem i64 %idx, 60
  %q = getelementptr inbounds i8, ptr %p, i64 %rem
  store i32 1, ptr %q, align 4
  ret void
}

define void @umin_clamped_covered(ptr %p, i64 %idx) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %clamped = call i64 @llvm.umin.i64(i64 %idx, i64 15)
  %q = getelementptr inbounds i32, ptr %p, i64 %clamped
  store i32 2, ptr %q, align 4
  ret void
}

define void @composite_sum_lvi_covered(ptr %p, i64 %a, i64 %b) {
entry:
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 64, i1 false)
  %sum = add nuw nsw i64 %a, %b
  %ok = icmp ult i64 %sum, 16
  br i1 %ok, label %then, label %exit
then:
  %q = getelementptr inbounds i32, ptr %p, i64 %sum
  store i32 3, ptr %q, align 4
  br label %exit
exit:
  ret void
}

define void @multidim_gep_fields_merge_without_se(ptr %p, i64 %i) {
entry:
  %f0 = getelementptr inbounds %struct.Pair, ptr %p, i64 %i, i32 0
  %f1 = getelementptr inbounds %struct.Pair, ptr %p, i64 %i, i32 1
  store i32 10, ptr %f0, align 4
  store i32 20, ptr %f1, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  // Verify urem and umin are proven in Tier-1 without FAM/LVI!
  for (llvm::StringRef Name :
       {"urem_non_pow2_covered", "umin_clamped_covered"}) {
    llvm::Function &F = *M->getFunction(Name);
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 1u)
        << "Failed Tier-1 on " << Name.str();
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("composite_sum_lvi_covered");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("multidim_gep_fields_merge_without_se");
    // Build without FAM/ScalarEvolution so SE == nullptr!
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);
    EXPECT_FALSE(
        runPassOnGraphTree(LocationMergePass(), Graph, AM).areAllPreserved());
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(
    SymbolicRangeOracleTest,
    UnsignedBoundAgainstNonNegativeTransfersToSignedInboundsGEPAndMAOptDropsLVI) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)

define void @branch_sge_zero_and_ult_transfers_nonneg_to_inbounds_gep(
    ptr %p, i64 %idx, i64 %n) {
entry:
  %nonneg = icmp sge i64 %n, 0
  br i1 %nonneg, label %check, label %exit
check:
  %bytes = shl nuw i64 %n, 2
  call void @llvm.memset.p0.i64(ptr %p, i8 0, i64 %bytes, i1 false)
  %ok = icmp ult i64 %idx, %n
  br i1 %ok, label %inner_guard, label %exit
inner_guard:
  ; Inner branch constrains earlier Var 1 (%n) AFTER Var 2 (%idx) entered CS!
  %cap = icmp ule i64 %n, 1024
  br i1 %cap, label %then, label %exit
then:
  ; `inbounds` (nusw) requires proving `%idx >=s 0` via SignedCS transfer!
  %q = getelementptr inbounds i32, ptr %p, i64 %idx
  store i32 7, ptr %q, align 4
  br label %exit
exit:
  ret void
}

define void @shared_analysis_reuse_and_expr_range(ptr %p, i64 %i, i64 %raw) {
entry:
  %masked = and i64 %raw, 15
  %g0 = getelementptr inbounds [2 x i32], ptr %p, i64 %i, i64 0
  %g1 = getelementptr inbounds [2 x i32], ptr %p, i64 %i, i64 1
  store i32 1, ptr %g0, align 4
  store i32 2, ptr %g1, align 4
  %v = load i32, ptr %g1, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  {
    ScopedSymbolicSolver EnableSolver(true);
    llvm::Function &F = *M->getFunction(
        "branch_sge_zero_and_ult_transfers_nonneg_to_inbounds_gep");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    MAIRGraphAnalysisManager AM;
    MAIRGraph Graph = buildGraphWithFAM(F, FAM, PIC, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction("shared_analysis_reuse_and_expr_range");
    const llvm::DataLayout &DL = M->getDataLayout();
    MAIRGraph Graph =
        buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, nullptr);
    runPassOnGraphTree(SimplifyGraphPass(), Graph, AM);

    // 1. Verify MAIRScalarExpr::computeConstantRange(&DL) refines LLVMValue,
    // Add, and UMin nodes without duplicating range helpers.
    const llvm::Instruction *MaskedInst = nullptr;
    for (const llvm::Instruction &I : F.getEntryBlock())
      if (I.getName() == "masked")
        MaskedInst = &I;
    ASSERT_NE(MaskedInst, nullptr);
    auto *I64Ty = llvm::Type::getInt64Ty(Ctx);
    MAIRScalarExpr MaskedExpr = Graph.createValueExpr(*MaskedInst);
    MAIRScalarExpr AddExpr = Graph.createBinaryExpr(
        MAIRScalarExpr::Kind::Add, *I64Ty, MaskedExpr,
        Graph.createConstantExpr(*I64Ty, llvm::APInt(64, 4)));
    MAIRScalarExpr UMinExpr = Graph.createBinaryExpr(
        MAIRScalarExpr::Kind::UMin, *I64Ty, MaskedExpr,
        Graph.createConstantExpr(*I64Ty, llvm::APInt(64, 8)));
    llvm::ConstantRange AddCR = AddExpr.computeConstantRange(&DL);
    llvm::ConstantRange UMinCR = UMinExpr.computeConstantRange(&DL);
    EXPECT_EQ(AddCR.getUnsignedMin().getZExtValue(), 4u);
    EXPECT_EQ(AddCR.getUnsignedMax().getZExtValue(), 19u);
    EXPECT_EQ(UMinCR.getUnsignedMin().getZExtValue(), 0u);
    EXPECT_EQ(UMinCR.getUnsignedMax().getZExtValue(), 8u);

    // 2. Verify SymbolicRangeAnalysis instance is preserved across ROE#1 ->
    // LocationMerge -> ROE#2 on the same MAIRGraphAnalysisManager while
    // retaining warm interned linear anchors across graph mutations.
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    const SymbolicRangeOracle *Oracle1 =
        &AM.getResult<SymbolicRangeAnalysis>(Graph);
    EXPECT_GT(Oracle1->getNumInternedLinearAnchors(), 0u);
    size_t WarmAnchors = Oracle1->getNumInternedLinearAnchors();

    EXPECT_FALSE(
        runPassOnGraphTree(LocationMergePass(), Graph, AM).areAllPreserved());
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    const SymbolicRangeOracle *Oracle2 =
        &AM.getResult<SymbolicRangeAnalysis>(Graph);
    EXPECT_EQ(Oracle1, Oracle2);
    EXPECT_EQ(Oracle2->getNumInternedLinearAnchors(), WarmAnchors);
    EXPECT_EQ(totalObservations(Graph), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  {
    llvm::Function &F = *M->getFunction(
        "branch_sge_zero_and_ult_transfers_nonneg_to_inbounds_gep");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    registerLoopAnalyses(FAM, PIC);
    MAOpt Driver(F, FAM, &PIC, /*KeepFullDebug=*/false,
                 MAIROptimizationConfig::forAddressSanitizer());
    Driver.build();
    llvm::Error Err = Driver.optimize();
    ASSERT_FALSE(static_cast<bool>(Err));
    EXPECT_EQ(FAM.getCachedResult<llvm::LazyValueAnalysis>(F), nullptr);
  }
}

} // namespace
