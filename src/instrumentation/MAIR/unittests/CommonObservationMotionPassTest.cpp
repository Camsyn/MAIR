#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIRPassTestUtil.h"

#include "llvm/IR/Verifier.h"

using namespace mair;

namespace {

void placeBranchReadsOnEntries(MAIRGraph &Graph, llvm::Function &F) {
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  ProgramPoint *LeftAccess = findMutableMemoryProgramPoint(Graph, "left");
  ProgramPoint *RightAccess = findMutableMemoryProgramPoint(Graph, "right");
  ASSERT_NE(LeftAccess, nullptr);
  ASSERT_NE(RightAccess, nullptr);
  ProgramPoint &LeftEntry = Graph.getBBEntryRepresentative(Left);
  ProgramPoint &RightEntry = Graph.getBBEntryRepresentative(Right);
  LeftEntry.addObservation(*LeftAccess->begin());
  LeftAccess->erase(LeftAccess->begin());
  RightEntry.addObservation(*RightAccess->begin());
  RightAccess->erase(RightAccess->begin());
}

TEST(CommonObservationMotionPass, HoistsIdenticalReadsToTheDominatingBlock) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  br label %exit
right:
  %b = load i32, ptr %p, align 4
  br label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph = buildGraph(F);
  placeBranchReadsOnEntries(Graph, F);
  MAIRGraphAnalysisManager AM;
  EXPECT_FALSE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "left"), 0u);
  EXPECT_EQ(observationCount(Graph, "right"), 0u);
  EXPECT_EQ(observationCount(Graph, "entry"), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(CommonObservationMotionPass, KeepsReadsWithUnknownWidthsOnTheirBranches) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %narrow = load <vscale x 2 x i32>, ptr %p, align 4
  br label %exit
right:
  %wide = load <vscale x 4 x i32>, ptr %p, align 4
  br label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph = buildGraph(F);
  ASSERT_NO_FATAL_FAILURE(placeBranchReadsOnEntries(Graph, F));
  MAIRGraphAnalysisManager AM;
  EXPECT_TRUE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "left"), 1u);
  EXPECT_EQ(observationCount(Graph, "right"), 1u);
  EXPECT_EQ(observationCount(Graph, "entry"), 0u);
  EXPECT_EQ(observationCount(Graph, "exit"), 0u);
  EXPECT_TRUE(Graph.verify());
}

TEST(CommonObservationMotionPass, AddressSanitizerHoistsIdenticalReads) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  br label %exit
right:
  %b = load i32, ptr %p, align 4
  br label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph =
      buildGraph(F, MAIROptimizationConfig::forAddressSanitizer());
  llvm::Instruction *LeftLoad = &std::next(F.begin())->front();
  llvm::Instruction *RightLoad = &std::next(F.begin(), 2)->front();
  placeBranchReadsOnEntries(Graph, F);
  MAIRGraphAnalysisManager AM;
  EXPECT_FALSE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "left"), 0u);
  EXPECT_EQ(observationCount(Graph, "right"), 0u);
  EXPECT_EQ(observationCount(Graph, "entry"), 1u);
  const ProgramPoint &Target = Graph.getBBExitRepresentative(F.getEntryBlock());
  ASSERT_EQ(Target.size(), 1u);
  EXPECT_TRUE(Target.hasAlwaysGuard());
  const Observation &Moved = *Target.begin();
  EXPECT_EQ(Moved.getInstructions(),
            (llvm::ArrayRef<llvm::Instruction *>{LeftLoad, RightLoad}));
  ASSERT_NE(Moved.getContiguousRegion(), nullptr);
  EXPECT_EQ(*Moved.getContiguousRegion(),
            AbstractAccess(F.getArg(0), AbstractValue::constant(0),
                           AbstractValue::constant(4)));
  EXPECT_TRUE(Graph.verify());
}

TEST(CommonObservationMotionPass, LeavesAOneSidedReadInPlace) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  br label %exit
right:
  br label %exit
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph = buildGraph(F);
  llvm::BasicBlock &Left = *std::next(F.begin());
  ProgramPoint *LeftAccess = findMutableMemoryProgramPoint(Graph, "left");
  ASSERT_NE(LeftAccess, nullptr);
  ProgramPoint &LeftEntry = Graph.getBBEntryRepresentative(Left);
  LeftEntry.addObservation(*LeftAccess->begin());
  LeftAccess->erase(LeftAccess->begin());
  MAIRGraphAnalysisManager AM;
  EXPECT_TRUE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "left"), 1u);
  EXPECT_EQ(observationCount(Graph, "entry"), 0u);
  EXPECT_TRUE(Graph.verify());
}

void moveProgramPointObservationsTo(MAIRGraph &Graph, llvm::StringRef BlockName,
                                    ProgramPoint &Target) {
  ProgramPoint *Source = nullptr;
  for (ProgramPoint &PP : testProgramPoints(Graph))
    if (PP.isMemoryInstSite() && PP.getBasicBlock() &&
        PP.getBasicBlock()->getName() == BlockName) {
      Source = &PP;
      break;
    }
  ASSERT_NE(Source, nullptr);
  while (!Source->empty()) {
    Observation &Obs = *Source->begin();
    Target.addObservation(Obs);
    Source->erase(Obs);
  }
}

void placeReadWithSize(ProgramPoint &Boundary, MAIRScalarExpr Size) {
  auto *Source = findMutableMemoryProgramPoint(
      *Boundary.getParent(), Boundary.getBasicBlock()->getName());
  ASSERT_NE(Source, nullptr);
  ASSERT_EQ(Source->size(), 1u);
  auto &Read = *Source->begin();
  AbstractAccess Region = *Read.getContiguousRegion();
  if (Size.isValid())
    Region.setSizeExpr(Size);
  Boundary.addObservation(Observation(Read.getInstructions(), Region,
                                      Read.getKind(), Read.getProperties()));
  Source->erase(Read);
}

enum class SizePair { Shared, Independent, AtTarget, Mixed, Different };

void checkSizePair(bool Sink, SizePair Pair) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %choose) {
entry:
  %two = freeze i64 2
  %before = load i32, ptr %p
  br i1 %choose, label %left, label %right
left:
  %first = load i32, ptr %p
  br label %exit
right:
  %second = load i32, ptr %p
  br label %exit
exit:
  %after = load i32, ptr %p
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  auto &F = *M->begin();
  auto &Entry = F.getEntryBlock();
  MAIRGraph Graph = buildGraph(F);
  auto BranchBoundary = [&](llvm::BasicBlock &BB) -> ProgramPoint & {
    return Sink ? Graph.getBBExitRepresentative(BB)
                : Graph.getBBEntryRepresentative(BB);
  };
  auto &Left = BranchBoundary(*std::next(F.begin()));
  auto &Right = BranchBoundary(*std::next(F.begin(), 2));
  auto &Target = Sink ? Graph.getBBEntryRepresentative(F.back())
                      : Graph.getBBExitRepresentative(Entry);
  using Kind = MAIRScalarExpr::Kind;
  auto MakeSize = [&](Kind Op) {
    auto Two = Graph.createValueExpr(Entry.front());
    return Graph.createBinaryExpr(
        Op, *Two.getType(), Two,
        Graph.createConstantExpr(*Two.getType(), llvm::APInt(64, 2)));
  };
  auto Width = MakeSize(Kind::Mul);
  MAIRScalarExpr Other;
  if (Pair == SizePair::Shared)
    Other = Width;
  else if (Pair != SizePair::Mixed) {
    Other = MakeSize(Pair == SizePair::Different ? Kind::Add : Kind::Mul);
    ASSERT_NE(Width.getOpaqueNode(), Other.getOpaqueNode());
  }
  ASSERT_NO_FATAL_FAILURE(placeReadWithSize(Left, Width));
  ASSERT_NO_FATAL_FAILURE(placeReadWithSize(Right, Other));
  const Observation *Existing = nullptr;
  if (Pair == SizePair::AtTarget) {
    ASSERT_NO_FATAL_FAILURE(placeReadWithSize(Target, MakeSize(Kind::Mul)));
    Existing = &*Target.begin();
  }
  const auto *TargetLoad = Existing ? Existing->getInstruction() : nullptr;
  ASSERT_TRUE(Graph.verify());
  MAIRGraphAnalysisManager AM;
  bool Preserved =
      CommonObservationMotionPass().run(Graph, AM).areAllPreserved();
  EXPECT_TRUE(Graph.verify());
  if (Pair == SizePair::Mixed || Pair == SizePair::Different) {
    EXPECT_TRUE(Preserved);
    EXPECT_TRUE(Target.empty());
    EXPECT_EQ(Left.size(), 1u);
    EXPECT_EQ(Right.size(), 1u);
    return;
  }
  EXPECT_FALSE(Preserved);
  EXPECT_TRUE(Left.empty());
  EXPECT_TRUE(Right.empty());
  ASSERT_EQ(Target.size(), 1u);
  const auto &Moved = *Target.begin();
  ASSERT_NE(Moved.getContiguousRegion(), nullptr);
  ASSERT_TRUE(Moved.getContiguousRegion()->hasSizeExpr());
  EXPECT_EQ(Moved.getContiguousRegion()->getSizeExpr(), Width);
  auto Origins = Moved.getInstructions();
  EXPECT_EQ(Origins.size(), Existing ? 3u : 2u);
  EXPECT_TRUE(llvm::is_contained(Origins, &Left.getBasicBlock()->front()));
  EXPECT_TRUE(llvm::is_contained(Origins, &Right.getBasicBlock()->front()));
  if (Existing) {
    EXPECT_EQ(&Moved, Existing);
    EXPECT_TRUE(llvm::is_contained(Origins, TargetLoad));
  }
}

class CommonSizeExprMotion : public ::testing::TestWithParam<bool> {};
INSTANTIATE_TEST_SUITE_P(HoistAndSink, CommonSizeExprMotion,
                         ::testing::Values(false, true));

TEST_P(CommonSizeExprMotion, Shared) {
  checkSizePair(GetParam(), SizePair::Shared);
}
TEST_P(CommonSizeExprMotion, Independent) {
  checkSizePair(GetParam(), SizePair::Independent);
}
TEST_P(CommonSizeExprMotion, ReusesExistingTarget) {
  checkSizePair(GetParam(), SizePair::AtTarget);
}
TEST_P(CommonSizeExprMotion, RejectsMixed) {
  checkSizePair(GetParam(), SizePair::Mixed);
}
TEST_P(CommonSizeExprMotion, RejectsDifferent) {
  checkSizePair(GetParam(), SizePair::Different);
}

TEST(CommonObservationMotionPass, KeepsSizeDependingOnTheBranchTerminator) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p) {
entry:
  %two = callbr i64 asm "", "=r,0,!i"(i64 2) nosync memory(none)
      to label %left [label %right]
left:
  %a = load i32, ptr %p
  ret void
right:
  %b = load i32, ptr %p
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  auto &F = *M->begin();
  ASSERT_FALSE(llvm::verifyFunction(F, &llvm::errs()));
  MAIRGraph Graph = buildGraph(F);
  auto &Target = Graph.getBBExitRepresentative(F.getEntryBlock());
  auto &Branch = *F.getEntryBlock().getTerminator();
  auto Two = Graph.createValueExpr(Branch);
  auto Width = Graph.createBinaryExpr(MAIRScalarExpr::Kind::Mul, *Two.getType(),
                                      Two, Two);
  const auto &DT = Graph.getDominatorTree();
  ASSERT_FALSE(isValueAvailableAt(Branch, Target.getAnchor(), DT));
  for (auto &BB : llvm::drop_begin(F)) {
    auto &Boundary = Graph.getBBEntryRepresentative(BB);
    ASSERT_NO_FATAL_FAILURE(placeReadWithSize(Boundary, Width));
    ASSERT_TRUE(isValueAvailableAt(Branch, Boundary.getAnchor(), DT));
    auto *Edge = Boundary.findParent(Target, PPEdgeKind::Dom);
    ASSERT_NE(Edge, nullptr);
    ASSERT_TRUE(Edge->isOpenTo(*Boundary.begin()));
  }
  ASSERT_TRUE(Graph.verify());
  MAIRGraphAnalysisManager AM;
  EXPECT_TRUE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  EXPECT_TRUE(Target.empty());
  EXPECT_EQ(observationCount(Graph, "left"), 1u);
  EXPECT_EQ(observationCount(Graph, "right"), 1u);
  EXPECT_TRUE(Graph.verify());
}

// The branches are exclusive, so the hoisted read can only claim the weaker
// alignment of the two.
TEST(CommonObservationMotionPass, HoistsTheAlignmentBothBranchesProve) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
define void @fork(ptr %base, i1 %choose) {
entry:
  br i1 %choose, label %left, label %right
left:
  %first = load i32, ptr %base, align 4
  ret void
right:
  %second = load i32, ptr %base, align 8
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("fork");
  MAIRGraph Graph = buildGraph(Function);
  ASSERT_NO_FATAL_FAILURE(placeBranchReadsOnEntries(Graph, Function));
  MAIRGraphAnalysisManager AM;
  EXPECT_FALSE(CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
  auto &Target = Graph.getBBExitRepresentative(Function.getEntryBlock());
  ASSERT_EQ(Target.size(), 1u);
  EXPECT_EQ(Target.begin()->getContiguousRegion()->getAlign(), 4u);
  EXPECT_TRUE(Graph.verify());
}

// A read that runs at the sink anyway proves its own alignment there.
TEST(CommonObservationMotionPass, KeepsTheAlignmentOfAReadAtTheSink) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
define void @join(ptr %base, i1 %choose) {
entry:
  br i1 %choose, label %left, label %right
left:
  %first = load i32, ptr %base, align 4
  br label %exit
right:
  %second = load i32, ptr %base, align 8
  br label %exit
exit:
  %common = load i32, ptr %base, align 16
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("join");
  auto &LeftBB = *std::next(Function.begin());
  auto &RightBB = *std::next(Function.begin(), 2);
  for (bool AtSink : {false, true}) {
    SCOPED_TRACE(AtSink);
    MAIRGraph Graph = buildGraph(Function);
    auto &Left = Graph.getBBExitRepresentative(LeftBB);
    auto &Right = Graph.getBBExitRepresentative(RightBB);
    auto &Target = Graph.getBBEntryRepresentative(Function.back());
    ASSERT_NO_FATAL_FAILURE(
        moveProgramPointObservationsTo(Graph, "left", Left));
    ASSERT_NO_FATAL_FAILURE(
        moveProgramPointObservationsTo(Graph, "right", Right));
    ProgramPoint *Common = findMutableMemoryProgramPoint(Graph, "exit");
    ASSERT_NE(Common, nullptr);
    if (AtSink)
      ASSERT_NO_FATAL_FAILURE(
          moveProgramPointObservationsTo(Graph, "exit", Target));
    else
      Common->erase(Common->begin());

    MAIRGraphAnalysisManager AM;
    EXPECT_FALSE(
        CommonObservationMotionPass().run(Graph, AM).areAllPreserved());
    ASSERT_EQ(Target.size(), 1u);
    EXPECT_EQ(Target.begin()->getContiguousRegion()->getAlign(),
              AtSink ? 16u : 4u);
    EXPECT_EQ(Target.begin()->getInstructions().size(), AtSink ? 3u : 2u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRGraphPass, CommonObservationMotionDoesNotSearchNeighborDescendants) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(i1 %cond) {
entry:
  %p = alloca i32, align 4
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  ret void
right:
  %b = load i32, ptr %p, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  MAIRGraph Graph = buildGraph(F);
  const llvm::Value &Alloca = *F.getEntryBlock().begin();
  const MemoryObject *Object = Graph.getMemoryObject(Alloca);
  ASSERT_NE(Object, nullptr);
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);
  ProgramPoint &TargetBefore = Graph.getBBExitRepresentative(F.getEntryBlock());
  ProgramPoint &LeftBoundary =
      Graph.getBBEntryRepresentative(*std::next(F.begin()));
  const ProgramPoint *LeftAccess = findMemoryProgramPoint(Graph, "left");
  ASSERT_NE(LeftAccess, nullptr);
  EXPECT_TRUE(LeftBoundary.hasParent(TargetBefore, PPEdgeKind::Dom));
  EXPECT_FALSE(LeftAccess->hasParent(TargetBefore, PPEdgeKind::Dom));

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
  ASSERT_TRUE(Graph.verify());
  const ProgramPoint *Target = findBlockExit(Graph, "entry");
  ASSERT_NE(Target, nullptr);
  EXPECT_TRUE(Target->empty());
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);
}

TEST(MAIRGraphPass,
     CommonObservationMotionHoistsBoundaryAccessesAndPreservesProvenance) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(i1 %cond) {
entry:
  %p = alloca i32, align 4
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  ret void
right:
  %b = load i32, ptr %p, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  const llvm::Instruction *LeftLoad = &Left.front();
  const llvm::Instruction *RightLoad = &Right.front();
  MAIRGraph Graph = buildGraph(F);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBEntryRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBEntryRepresentative(Right));
  const llvm::Value &Alloca = *F.getEntryBlock().begin();
  const MemoryObject *Object = Graph.getMemoryObject(Alloca);
  ASSERT_NE(Object, nullptr);
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_FALSE(Pass.run(Graph, AM).areAllPreserved());

  ASSERT_TRUE(Graph.verify());
  const ProgramPoint *Target = findBlockExit(Graph, "entry");
  ASSERT_NE(Target, nullptr);
  ASSERT_EQ(Target->size(), 1u);
  EXPECT_EQ(Target->begin()->getInstructions().size(), 2u);
  EXPECT_TRUE(llvm::is_contained(Target->begin()->getInstructions(), LeftLoad));
  EXPECT_TRUE(
      llvm::is_contained(Target->begin()->getInstructions(), RightLoad));
  EXPECT_EQ(llvm::range_size(Object->users()), 1u);
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
}

TEST(MAIRGraphPass, CommonObservationMotionRequiresCommonTargetParent) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %outer, i1 %inner) {
entry:
  br i1 %outer, label %dispatch, label %right
dispatch:
  br i1 %inner, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  ret void
right:
  %b = load i32, ptr %p, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  llvm::BasicBlock &Entry = F.getEntryBlock();
  llvm::BasicBlock &Dispatch = *std::next(F.begin());
  llvm::BasicBlock &Left = *std::next(F.begin(), 2);
  llvm::BasicBlock &Right = *std::next(F.begin(), 3);
  MAIRGraph Graph = buildGraph(F);
  ProgramPoint &Target = Graph.getBBExitRepresentative(Dispatch);
  ProgramPoint &EntryExit = Graph.getBBExitRepresentative(Entry);
  ProgramPoint &LeftBoundary = Graph.getBBEntryRepresentative(Left);
  ProgramPoint &RightBoundary = Graph.getBBEntryRepresentative(Right);
  moveProgramPointObservationsTo(Graph, "left", LeftBoundary);
  moveProgramPointObservationsTo(Graph, "right", RightBoundary);
  ASSERT_TRUE(LeftBoundary.hasParent(Target, PPEdgeKind::Dom));
  ASSERT_FALSE(RightBoundary.hasParent(Target, PPEdgeKind::Dom));
  ASSERT_TRUE(RightBoundary.hasParent(EntryExit, PPEdgeKind::Dom));
  const MemoryObject *Object = Graph.getMemoryObject(*F.getArg(0));
  ASSERT_NE(Object, nullptr);
  ASSERT_EQ(llvm::range_size(Object->users()), 2u);
  ASSERT_TRUE(Graph.verify());

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_TRUE(Target.empty());
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, CommonObservationMotionRequiresCommonTargetParentForSink) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %path, i1 %escape) {
entry:
  br i1 %path, label %left.path, label %right.path
left.path:
  br label %left
right.path:
  br label %right
left:
  %a = load i32, ptr %p, align 4
  br label %merge
right:
  %b = load i32, ptr %p, align 4
  br i1 %escape, label %exit, label %merge
merge:
  ret void
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  llvm::BasicBlock &Left = *std::next(F.begin(), 3);
  llvm::BasicBlock &Right = *std::next(F.begin(), 4);
  llvm::BasicBlock &Merge = *std::next(F.begin(), 5);
  MAIRGraph Graph = buildGraph(F);
  ProgramPoint &Target = Graph.getBBEntryRepresentative(Merge);
  ProgramPoint &LeftBoundary = Graph.getBBExitRepresentative(Left);
  ProgramPoint &RightBoundary = Graph.getBBExitRepresentative(Right);
  moveProgramPointObservationsTo(Graph, "left", LeftBoundary);
  moveProgramPointObservationsTo(Graph, "right", RightBoundary);
  ASSERT_TRUE(LeftBoundary.hasParent(Target, PPEdgeKind::PostDom));
  ASSERT_FALSE(RightBoundary.hasParent(Target, PPEdgeKind::PostDom));
  const MemoryObject *Object = Graph.getMemoryObject(*F.getArg(0));
  ASSERT_NE(Object, nullptr);
  ASSERT_EQ(llvm::range_size(Object->users()), 2u);
  ASSERT_TRUE(Graph.verify());

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_TRUE(Target.empty());
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, CommonObservationMotionHoistsPointerFromDominatingBlock) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i64 %i, i1 %cond) {
entry:
  %pi = getelementptr i8, ptr %p, i64 %i
  br label %dispatch
dispatch:
  br i1 %cond, label %left, label %right
left:
  %a = load i8, ptr %pi, align 1
  ret void
right:
  %b = load i8, ptr %pi, align 1
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  MAIRGraph Graph = buildGraph(F);
  llvm::BasicBlock &Left = *std::next(F.begin(), 2);
  llvm::BasicBlock &Right = *std::next(F.begin(), 3);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBEntryRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBEntryRepresentative(Right));
  CommonObservationMotionPass Pass;
  MAIRGraphAnalysisManager AM;
  EXPECT_FALSE(Pass.run(Graph, AM).areAllPreserved());

  const ProgramPoint *Target = findBlockExit(Graph, "dispatch");
  ASSERT_NE(Target, nullptr);
  ASSERT_EQ(Target->size(), 1u);
  EXPECT_EQ(Target->begin()->getInstructions().size(), 2u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, CommonObservationMotionKeepsUnavailableCommonAccess) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %local = alloca i32, align 4
  %a = load i32, ptr %local, align 4
  ret void
right:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  MAIRGraph Graph = buildGraph(F);
  ProgramPoint &LeftBoundary = Graph.getBBEntryRepresentative(Left);
  ProgramPoint &RightBoundary = Graph.getBBEntryRepresentative(Right);
  moveProgramPointObservationsTo(Graph, "left", LeftBoundary);
  ASSERT_EQ(LeftBoundary.size(), 1u);
  RightBoundary.addObservation(*LeftBoundary.begin());
  ASSERT_TRUE(Graph.verify());

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_TRUE(Graph.getBBExitRepresentative(F.getEntryBlock()).empty());
  EXPECT_EQ(LeftBoundary.size(), 1u);
  EXPECT_EQ(RightBoundary.size(), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, CommonObservationMotionSinksToEntryAndPreservesProvenance) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left.path, label %right.path
left.path:
  br label %left
right.path:
  br label %right
left:
  %a = load i32, ptr %p, align 4
  br label %merge
right:
  %b = load i32, ptr %p, align 4
  br label %merge
merge:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  const llvm::Instruction *LeftLoad = &*std::next(F.begin(), 3)->begin();
  const llvm::Instruction *RightLoad = &*std::next(F.begin(), 4)->begin();
  MAIRGraph Graph = buildGraph(F);
  llvm::BasicBlock &Left = *std::next(F.begin(), 3);
  llvm::BasicBlock &Right = *std::next(F.begin(), 4);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBExitRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBExitRepresentative(Right));
  const MemoryObject *Object = Graph.getMemoryObject(*F.getArg(0));
  ASSERT_NE(Object, nullptr);
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  llvm::PreservedAnalyses PA = Pass.run(Graph, AM);

  EXPECT_FALSE(PA.areAllPreserved());
  ASSERT_TRUE(Graph.verify());
  const ProgramPoint *Target = findBlockEntry(Graph, "merge");
  ASSERT_NE(Target, nullptr);
  ASSERT_EQ(Target->size(), 1u);
  EXPECT_EQ(Target->begin()->getInstructions().size(), 2u);
  EXPECT_TRUE(llvm::is_contained(Target->begin()->getInstructions(), LeftLoad));
  EXPECT_TRUE(
      llvm::is_contained(Target->begin()->getInstructions(), RightLoad));
  EXPECT_EQ(llvm::range_size(Object->users()), 1u);
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
}

TEST(MAIRGraphPass,
     CommonObservationMotionDoesNotSearchPredecessorDescendants) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  br label %merge
right:
  %b = load i32, ptr %p, align 4
  br label %merge
merge:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->begin();
  MAIRGraph Graph = buildGraph(F);
  const MemoryObject *Object = Graph.getMemoryObject(*F.getArg(0));
  ASSERT_NE(Object, nullptr);
  ASSERT_EQ(llvm::range_size(Object->users()), 2u);

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_TRUE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_TRUE(Graph.getBBEntryRepresentative(*std::next(F.begin(), 3)).empty());
  EXPECT_EQ(llvm::range_size(Object->users()), 2u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, CommonObservationMotionHoistsAfterForwardBarrierInTarget) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(ptr %p, i1 %cond) {
entry:
  call void @barrier()
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  ret void
right:
  %b = load i32, ptr %p, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *std::next(M->begin());
  MAIRGraph Graph = buildGraph<CallBarrierTrait>(F);
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBEntryRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBEntryRepresentative(Right));
  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;

  EXPECT_FALSE(Pass.run(Graph, AM).areAllPreserved());
  ASSERT_TRUE(Graph.verify());
  const ProgramPoint *Target = findBlockExit(Graph, "entry");
  ASSERT_NE(Target, nullptr);
  EXPECT_EQ(Target->size(), 1u);
}

TEST(MAIRGraphPass,
     CommonObservationMotionHoistsBeforeForwardBarrierInNeighbor) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  call void @barrier()
  %a = load i32, ptr %p, align 4
  ret void
right:
  %b = load i32, ptr %p, align 4
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *std::next(M->begin());
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  MAIRGraph Graph = buildGraph<CallBarrierTrait>(F);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBEntryRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBEntryRepresentative(Right));

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_FALSE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_EQ(Graph.getBBExitRepresentative(F.getEntryBlock()).size(), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass,
     CommonObservationMotionSinksAfterBackwardBarrierInPredecessor) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier()
define void @f(ptr %p, i1 %cond) {
entry:
  br i1 %cond, label %left, label %right
left:
  %a = load i32, ptr %p, align 4
  call void @barrier()
  br label %merge
right:
  %b = load i32, ptr %p, align 4
  br label %merge
merge:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *std::next(M->begin());
  llvm::BasicBlock &Left = *std::next(F.begin());
  llvm::BasicBlock &Right = *std::next(F.begin(), 2);
  llvm::BasicBlock &Merge = *std::next(F.begin(), 3);
  MAIRGraph Graph = buildGraph<CallBarrierTrait>(F);
  moveProgramPointObservationsTo(Graph, "left",
                                 Graph.getBBExitRepresentative(Left));
  moveProgramPointObservationsTo(Graph, "right",
                                 Graph.getBBExitRepresentative(Right));

  MAIRGraphAnalysisManager AM;
  CommonObservationMotionPass Pass;
  EXPECT_FALSE(Pass.run(Graph, AM).areAllPreserved());
  EXPECT_EQ(Graph.getBBEntryRepresentative(Merge).size(), 1u);
  EXPECT_TRUE(Graph.verify());
}

} // namespace
