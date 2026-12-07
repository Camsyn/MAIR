#include "MAIR/Analysis/SymbolicRangeOracle.h"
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

} // namespace
