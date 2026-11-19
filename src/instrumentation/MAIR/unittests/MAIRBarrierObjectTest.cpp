#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Transforms/LoopInvariantObservationMotionPass.h"
#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIRPassTestUtil.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ValueSymbolTable.h"

using namespace mair;

namespace {

TEST(MAIRBarrierObject, ClassifiesEachBaseOfAMemoryTransferIndependently) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
@published = external global ptr
declare void @borrow(ptr captures(none))
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1 immarg)
define ptr @copy(ptr captures(none) %caller) {
entry:
  %private = alloca [8 x i8]
  %escaped = alloca [8 x i8]
  %returned = alloca i8
  %dst = getelementptr i8, ptr %private, i64 1
  %src = getelementptr i8, ptr %escaped, i64 1
  call void @borrow(ptr %dst)
  call void @llvm.memcpy.p0.p0.i64(ptr %dst, ptr %src, i64 4, i1 false)
  store ptr %src, ptr @published
  store i8 0, ptr %caller
  store i8 0, ptr %returned
  ret ptr %returned
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("copy");
  for (bool AssumeCaptured : {false, true}) {
    SCOPED_TRACE(AssumeCaptured);
    auto Config = MAIROptimizationConfig::generic();
    Config.setObjectsMayBeCaptured(AssumeCaptured);
    MAIRGraph Graph = buildGraph(Function, Config);
    const ProgramPoint *Transfer = findMemoryProgramPoint(Graph, "entry");
    ASSERT_NE(Transfer, nullptr);
    ASSERT_EQ(Transfer->size(), 2u);
    for (const Observation &Obs : *Transfer) {
      const bool IsSource = Obs.getKind() == AccessKind::Read;
      EXPECT_EQ(Obs.getBase()->getName(), IsSource ? "escaped" : "private");
      EXPECT_EQ(Obs.getMemoryObject().mayBeCaptured(),
                AssumeCaptured || IsSource);
    }
    const llvm::Value *Shared[] = {
        Function.getArg(0), Function.getValueSymbolTable()->lookup("returned"),
        Module->getNamedGlobal("published")};
    for (const llvm::Value *Base : Shared) {
      ASSERT_NE(Base, nullptr);
      ASSERT_NE(Graph.getMemoryObject(*Base), nullptr);
      EXPECT_TRUE(Graph.getMemoryObject(*Base)->mayBeCaptured());
    }
    EXPECT_TRUE(Graph.verify());
  }
}

void expectEdge(const ProgramPoint &From, const ProgramPoint &To,
                PPEdgeKind Direction, BarrierKind Kind) {
  const ProgramPointEdge *Child = From.findChild(To, Direction);
  const ProgramPointEdge *Parent = To.findParent(From, Direction);
  ASSERT_NE(Child, nullptr);
  ASSERT_NE(Parent, nullptr);
  EXPECT_EQ(Child->getBarrierKind(), Kind);
  EXPECT_EQ(Parent->getBarrierKind(), Kind);
}

TEST(MAIRBarrierObject, EitherDirectionCanWitnessAcrossASingleRestrictedEdge) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @barrier()
define void @reads(ptr %shared) {
entry:
  %first = load i32, ptr %shared
  call void @barrier()
  %second = load i32, ptr %shared
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("reads");
  for (bool Forward : {true, false}) {
    SCOPED_TRACE(Forward);
    MAIRGraph Graph = Forward ? buildGraph<ForwardCallBarrierTrait>(Function)
                              : buildGraph<BackwardCallBarrierTrait>(Function);
    const ProgramPoint *First = findMemoryProgramPoint(Graph, "entry");
    ASSERT_NE(First, nullptr);
    ASSERT_EQ(First->size(), 1u);
    const ProgramPoint *Second = nullptr;
    for (const auto &Edge : First->children())
      if (Edge.isDom())
        Second = &Edge.getNode();
    ASSERT_NE(Second, nullptr);
    ASSERT_EQ(Second->size(), 1u);
    expectEdge(*First, *Second, PPEdgeKind::Dom,
               Forward ? BarrierKind::Sync : BarrierKind::None);
    expectEdge(*Second, *First, PPEdgeKind::PostDom,
               Forward ? BarrierKind::None : BarrierKind::Sync);
    MAIRGraphAnalysisManager AM;
    ASSERT_TRUE(SimplifyGraphPass().run(Graph, AM).areAllPreserved());
    RedundantObservationEliminationPass().run(Graph, AM);
    EXPECT_EQ(First->size(), Forward ? 0u : 1u);
    EXPECT_EQ(Second->size(), Forward ? 1u : 0u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, OneArmRestrictsBothCrossBlockWitnesses) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @barrier()
define void @diamond(ptr %shared, i1 %branch) {
entry:
  %local = alloca i32
  %early.private = load i32, ptr %local
  %early.shared = load i32, ptr %shared
  br i1 %branch, label %restricted, label %join
restricted:
  call void @barrier()
  br label %join
join:
  %late.private = load i32, ptr %local
  %late.shared = load i32, ptr %shared
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("diamond");
  MAIRGraph Graph = buildGraph<CallBarrierTrait>(Function);
  const ProgramPoint &Before = Graph.getBBExitRepresentative(Function.front());
  const ProgramPoint &After = Graph.getBBEntryRepresentative(Function.back());
  expectEdge(Before, After, PPEdgeKind::Dom, BarrierKind::Sync);
  expectEdge(After, Before, PPEdgeKind::PostDom, BarrierKind::Sync);
  MAIRGraphAnalysisManager AM;
  SimplifyGraphPass().run(Graph, AM);
  RedundantObservationEliminationPass().run(Graph, AM);
  ASSERT_NE(Graph.getMemoryObject(Function.front().front()), nullptr);
  ASSERT_NE(Graph.getMemoryObject(*Function.getArg(0)), nullptr);
  EXPECT_EQ(Graph.getMemoryObject(Function.front().front())->getNumUses(), 1u);
  EXPECT_EQ(Graph.getMemoryObject(*Function.getArg(0))->getNumUses(), 2u);
  EXPECT_TRUE(Graph.verify());
}

struct CallOrReleaseBarrierTrait : CallBarrierTrait {
  static bool isForwardBarrier(const llvm::Instruction &Inst) {
    return CallBarrierTrait::isForwardBarrier(Inst) ||
           ForwardReleaseBarrierTrait::isForwardBarrier(Inst);
  }
};

TEST(MAIRBarrierObject, HardBarrierOnOneArmTakesPrecedenceForItsDirection) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @sync()
define void @diamond(ptr %flag, i1 %branch) {
entry:
  %local = alloca i32
  %early = load i32, ptr %local
  br i1 %branch, label %sync, label %hard
sync:
  call void @sync()
  br label %join
hard:
  store atomic i32 1, ptr %flag release, align 4
  br label %join
join:
  %late = load i32, ptr %local
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("diamond");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  auto Graph =
      MAIRGraph::build<CallOrReleaseBarrierTrait, ForwardReleaseBarrierTrait>(
          Function, FAM);
  const ProgramPoint &Before = Graph.getBBExitRepresentative(Function.front());
  const ProgramPoint &After = Graph.getBBEntryRepresentative(Function.back());
  expectEdge(Before, After, PPEdgeKind::Dom, BarrierKind::Always);
  expectEdge(After, Before, PPEdgeKind::PostDom, BarrierKind::Sync);
  MAIRGraphAnalysisManager AM;
  RedundantObservationEliminationPass().run(Graph, AM);
  EXPECT_EQ(observationCount(Graph, "entry"), 0u);
  EXPECT_EQ(observationCount(Graph, "join"), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRBarrierObject, CommonMotionChecksTheSecondNeighborInBothDirections) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
define void @fork(ptr %shared, i1 %branch) {
entry:
  %local = alloca i32
  br i1 %branch, label %left, label %right
left:
  %private.left = load i32, ptr %local
  %shared.left = load i32, ptr %shared
  br label %exit
right:
  %private.right = load i32, ptr %local
  %shared.right = load i32, ptr %shared
  br label %exit
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("fork");
  for (bool Sink : {false, true}) {
    SCOPED_TRACE(Sink);
    MAIRGraph Graph = buildGraph(Function);
    ProgramPoint &Target =
        Sink ? Graph.getBBEntryRepresentative(Function.back())
             : Graph.getBBExitRepresentative(Function.front());
    const auto Kind = Sink ? PPEdgeKind::PostDom : PPEdgeKind::Dom;
    const auto *SecondNeighbor =
        Sink ? *std::next(llvm::pred_begin(&Function.back()))
             : *std::next(llvm::succ_begin(&Function.front()));
    for (auto &Block : Function) {
      if (Block.getName() != "left" && Block.getName() != "right")
        continue;
      ProgramPoint &Boundary = Sink ? Graph.getBBExitRepresentative(Block)
                                    : Graph.getBBEntryRepresentative(Block);
      for (ProgramPoint &Point : Graph) {
        if (!Point.isMemoryInstSite() || Point.getBasicBlock() != &Block)
          continue;
        Boundary.addObservation(*Point.begin());
        Point.erase(Point.begin());
      }
      if (&Block == SecondNeighbor) {
        Graph.removeEdge(Target, Boundary, Kind);
        Graph.addEdge(Target, Boundary, Kind, nullptr, BarrierKind::Sync);
      }
    }
    MAIRGraphAnalysisManager AM;
    CommonObservationMotionPass().run(Graph, AM);
    ASSERT_EQ(Target.size(), 1u);
    EXPECT_EQ(Target.begin()->getBase(), &Function.front().front());
    EXPECT_EQ(Target.begin()->getInstructions().size(), 2u);
    EXPECT_EQ(observationCount(Graph, "left"), 1u);
    EXPECT_EQ(observationCount(Graph, "right"), 1u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, PartialCoverageChecksTheEdgeBetweenEmptyPoints) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @barrier()
define void @partial(i1 %branch) {
entry:
  %local = alloca i128, align 16
  %witness = load i64, ptr %local, align 8
  br label %middle
middle:
  call void @barrier()
  br i1 %branch, label %target, label %exit
target:
  %wide = load i128, ptr %local, align 8
  br label %exit
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  for (bool AssumeCaptured : {false, true}) {
    SCOPED_TRACE(AssumeCaptured);
    auto Config = MAIROptimizationConfig::forAddressSanitizer();
    Config.setObjectsMayBeCaptured(AssumeCaptured);
    MAIRGraph Graph = buildGraph<ForwardCallBarrierTrait>(
        *Module->getFunction("partial"), Config);
    MAIRGraphAnalysisManager AM;
    RedundantObservationEliminationPass(0, true).run(Graph, AM);
    const ProgramPoint *Target = findMemoryProgramPoint(Graph, "target");
    ASSERT_NE(Target, nullptr);
    ASSERT_EQ(Target->size(), 1u);
    EXPECT_EQ(Target->begin()->isPartiallyCovered(), !AssumeCaptured);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, LoopMotionChecksTheObjectAndNestedBarrier) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @barrier()
define void @nested(ptr %shared) {
entry:
  %local = alloca [4 x i8]
  br label %outer
outer:
  %index = phi i64 [ 0, %entry ], [ %next, %latch ]
  %private.addr = getelementptr i8, ptr %local, i64 %index
  %shared.addr = getelementptr i8, ptr %shared, i64 %index
  %private.fixed = load i8, ptr %local
  %shared.fixed = load i8, ptr %shared
  %private.varying = load i8, ptr %private.addr
  %shared.varying = load i8, ptr %shared.addr
  br label %inner
inner:
  %inner.index = phi i32 [ 0, %outer ], [ %inner.next, %inner ]
  call void @barrier()
  %inner.next = add i32 %inner.index, 1
  %inner.done = icmp eq i32 %inner.next, 2
  br i1 %inner.done, label %latch, label %inner
latch:
  %next = add i64 %index, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %outer
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("nested");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph =
      createGraphWithFunctionAnalyses<CallBarrierTrait>(Function, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  runPassOnGraphTree(LoopInvariantObservationMotionPass(), Graph, AM);
  runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM);
  ASSERT_EQ(Graph.children().size(), 1u);
  const MAIRGraph &Outer = *Graph.children().front();
  const ProgramPoint *Entry = Outer.getLoopPreheader();
  ASSERT_NE(Entry, nullptr);
  ASSERT_EQ(Entry->size(), 1u);
  EXPECT_EQ(Entry->begin()->getInstruction()->getName(), "private.fixed");
  ASSERT_EQ(Outer.getLoopExits().size(), 1u);
  const ProgramPoint &Exit = *Outer.getLoopExits().front();
  ASSERT_EQ(Exit.size(), 1u);
  EXPECT_EQ(Exit.begin()->getInstruction()->getName(), "private.varying");
  ASSERT_NE(Exit.begin()->getContiguousRegion(), nullptr);
  EXPECT_EQ(Exit.begin()->getContiguousRegion()->getSize().getConstant(), 4u);
  EXPECT_EQ(observationCount(Graph, "outer"), 2u);
  for (const ProgramPoint &Point : Outer)
    for (const Observation &Obs : Point)
      EXPECT_EQ(Obs.getBase(), Function.getArg(0));
  EXPECT_TRUE(Graph.verify());
}

} // namespace
