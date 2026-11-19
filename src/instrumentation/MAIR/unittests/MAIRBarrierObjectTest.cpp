#include "MAIR/MAOpt.h"
#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Transforms/LoopInvariantObservationMotionPass.h"
#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIRPassTestUtil.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ValueSymbolTable.h"

#include <utility>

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

TEST(MAIRBarrierObject, ClassifiesSelectAndLoopPhiBasesByTheirRoots) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
@published = external global ptr
define void @access(i1 %choose) {
entry:
  %local = alloca [2 x i8]
  %other = alloca i8
  %escaped = alloca [3 x i8]
  %local.next = getelementptr i8, ptr %local, i64 1
  %escaped.next = getelementptr i8, ptr %escaped, i64 1
  %same.select = select i1 %choose, ptr %local, ptr %local.next
  %mixed.select = select i1 %choose, ptr %local, ptr %other
  %escaped.select = select i1 %choose, ptr %escaped, ptr %escaped.next
  store i8 0, ptr %same.select
  store i8 0, ptr %mixed.select
  store i8 0, ptr %escaped.select
  %sibling = getelementptr i8, ptr %escaped, i64 2
  store ptr %sibling, ptr @published
  br label %loop
loop:
  %last = phi i1 [ false, %entry ], [ true, %loop ]
  %same.phi = phi ptr [ %local, %entry ], [ %next, %loop ]
  %mixed.phi = phi ptr [ %local, %entry ], [ %other, %loop ]
  store i8 0, ptr %same.phi
  store i8 0, ptr %mixed.phi
  %next = getelementptr i8, ptr %same.phi, i64 1
  br i1 %last, label %exit, label %loop
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("access");
  MAIRGraph Graph = buildGraph(Function);
  const std::pair<const char *, bool> Cases[] = {{"same.select", false},
                                                 {"same.phi", false},
                                                 {"mixed.select", true},
                                                 {"mixed.phi", true},
                                                 {"escaped.select", true}};
  for (const auto &[Name, Expected] : Cases) {
    SCOPED_TRACE(Name);
    const llvm::Value *Base = Function.getValueSymbolTable()->lookup(Name);
    ASSERT_NE(Base, nullptr);
    const MemoryObject *Object = Graph.getMemoryObject(*Base);
    ASSERT_NE(Object, nullptr);
    EXPECT_EQ(Object->mayBeCaptured(), Expected);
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

struct LifetimeBarrierTrait {
  static bool isForwardBarrier(const llvm::Instruction &Inst) {
    return llvm::isa<llvm::LifetimeIntrinsic>(Inst);
  }
  static bool isBackwardBarrier(const llvm::Instruction &Inst) {
    return isForwardBarrier(Inst);
  }
};

TEST(MAOpt, SingleLifetimeTraitKeepsBothPrivateStores) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @llvm.lifetime.start.p0(ptr captures(none))
declare void @llvm.lifetime.end.p0(ptr captures(none))
define void @same_block() {
entry:
  %local = alloca i32
  call void @llvm.lifetime.start.p0(ptr %local)
  store i32 1, ptr %local
  call void @llvm.lifetime.end.p0(ptr %local)
  call void @llvm.lifetime.start.p0(ptr %local)
  store i32 2, ptr %local
  ret void
}
define void @one_arm(i1 %branch) {
entry:
  %local = alloca i32
  call void @llvm.lifetime.start.p0(ptr %local)
  store i32 1, ptr %local
  br i1 %branch, label %restart, label %join
restart:
  call void @llvm.lifetime.end.p0(ptr %local)
  call void @llvm.lifetime.start.p0(ptr %local)
  br label %join
join:
  store i32 2, ptr %local
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  for (const char *Name : {"same_block", "one_arm"}) {
    SCOPED_TRACE(Name);
    llvm::Function &Function = *Module->getFunction(Name);
    MAOpt<LifetimeBarrierTrait> Opt(Function, FAM, &PIC, false);
    MAIRGraph &Graph = Opt.build();
    const MemoryObject *Local = Graph.getMemoryObject(Function.front().front());
    ASSERT_NE(Local, nullptr);
    ASSERT_FALSE(Local->mayBeCaptured());
    ASSERT_EQ(Local->getNumUses(), 2u);
    if (llvm::Error Err = Opt.optimize())
      FAIL() << llvm::toString(std::move(Err));
    EXPECT_EQ(Local->getNumUses(), 2u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, SingleLifetimeTraitBlocksMotionInInnerAndOuterLoops) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @llvm.lifetime.start.p0(ptr captures(none))
declare void @llvm.lifetime.end.p0(ptr captures(none))
define void @nested(i1 %repeat.inner, i1 %repeat.outer) {
entry:
  %local = alloca i32
  call void @llvm.lifetime.start.p0(ptr %local)
  br label %outer
outer:
  store i32 1, ptr %local
  br label %inner
inner:
  call void @llvm.lifetime.end.p0(ptr %local)
  call void @llvm.lifetime.start.p0(ptr %local)
  store i32 2, ptr %local
  br i1 %repeat.inner, label %inner, label %latch
latch:
  br i1 %repeat.outer, label %outer, label %exit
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
      createGraphWithFunctionAnalyses<LifetimeBarrierTrait>(Function, FAM);
  ASSERT_EQ(Graph.children().size(), 1u);
  const MAIRGraph &Outer = *Graph.children().front();
  ASSERT_EQ(Outer.children().size(), 1u);
  const MAIRGraph &Inner = *Outer.children().front();
  for (const MAIRGraph *Loop : {&Inner, &Outer}) {
    auto Header = Loop->getLoop()->getHeader()->getName();
    SCOPED_TRACE(Header.str());
    const ProgramPoint *Store = findMemoryProgramPoint(*Loop, Header);
    ASSERT_NE(Store, nullptr);
    ASSERT_EQ(Store->size(), 1u);
    EXPECT_FALSE(Store->begin()->getMemoryObject().mayBeCaptured());
    EXPECT_TRUE(Loop->blocksLoopMotion(*Store->begin()));
  }
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  EXPECT_TRUE(
      runPassOnGraphTree(LoopInvariantObservationMotionPass(), Graph, AM)
          .areAllPreserved());
  EXPECT_TRUE(Graph.verify());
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
    MAIRGraph Graph =
        Forward
            ? buildGraph<ForwardCallBarrierTrait, DefaultBarrierTrait>(Function)
            : buildGraph<BackwardCallBarrierTrait, DefaultBarrierTrait>(
                  Function);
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
               Forward ? BarrierKind::MayBeCaptured : BarrierKind::None);
    expectEdge(*Second, *First, PPEdgeKind::PostDom,
               Forward ? BarrierKind::None : BarrierKind::MayBeCaptured);
    MAIRGraphAnalysisManager AM;
    ASSERT_TRUE(SimplifyGraphPass().run(Graph, AM).areAllPreserved());
    RedundantObservationEliminationPass().run(Graph, AM);
    EXPECT_EQ(First->size(), Forward ? 0u : 1u);
    EXPECT_EQ(Second->size(), Forward ? 1u : 0u);
    EXPECT_TRUE(Graph.verify());
  }
}

struct FreezeBarrierTrait {
  static bool isForwardBarrier(const llvm::Instruction &Inst) {
    return llvm::isa<llvm::FreezeInst>(Inst);
  }
  static bool isBackwardBarrier(const llvm::Instruction &Inst) {
    return isForwardBarrier(Inst);
  }
};

TEST(MAIRBarrierObject, OneArmRestrictsBothCrossBlockWitnesses) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
define i1 @diamond(ptr %shared, i1 %branch, i1 %value) {
entry:
  %local = alloca i32
  %early.private = load i32, ptr %local
  %early.shared = load i32, ptr %shared
  br i1 %branch, label %restricted, label %join
restricted:
  %event = freeze i1 %value
  br label %join
join:
  %result = phi i1 [ false, %entry ], [ %event, %restricted ]
  %late.private = load i32, ptr %local
  %late.shared = load i32, ptr %shared
  ret i1 %result
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  llvm::Function &Function = *Module->getFunction("diamond");
  for (bool SharedOnly : {false, true}) {
    SCOPED_TRACE(SharedOnly);
    MAIRGraph Graph =
        SharedOnly
            ? buildGraph<FreezeBarrierTrait, DefaultBarrierTrait>(Function)
            : buildGraph<FreezeBarrierTrait>(Function);
    const auto Kind =
        SharedOnly ? BarrierKind::MayBeCaptured : BarrierKind::Always;
    const auto &Before = Graph.getBBExitRepresentative(Function.front());
    const auto &After = Graph.getBBEntryRepresentative(Function.back());
    expectEdge(Before, After, PPEdgeKind::Dom, Kind);
    expectEdge(After, Before, PPEdgeKind::PostDom, Kind);
    MAIRGraphAnalysisManager AM;
    SimplifyGraphPass().run(Graph, AM);
    RedundantObservationEliminationPass().run(Graph, AM);
    const MemoryObject *Local = Graph.getMemoryObject(Function.front().front());
    const MemoryObject *Shared = Graph.getMemoryObject(*Function.getArg(0));
    ASSERT_NE(Local, nullptr);
    ASSERT_NE(Shared, nullptr);
    EXPECT_EQ(Local->getNumUses(), SharedOnly ? 1u : 2u);
    EXPECT_EQ(Shared->getNumUses(), 2u);
    EXPECT_TRUE(Graph.verify());
  }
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
  expectEdge(After, Before, PPEdgeKind::PostDom, BarrierKind::MayBeCaptured);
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
        Graph.addEdge(Target, Boundary, Kind, nullptr,
                      BarrierKind::MayBeCaptured);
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
    MAIRGraph Graph = buildGraph<ForwardCallBarrierTrait, DefaultBarrierTrait>(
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
  normalizeMAIRLoops(Function, FAM);
  MAIRGraph Graph =
      MAIRGraph::build<CallBarrierTrait, DefaultBarrierTrait>(Function, FAM);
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
