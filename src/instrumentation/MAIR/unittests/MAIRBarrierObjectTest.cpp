#include "MAIR/Analysis/RedundantObservationAnalysis.h"
#include "MAIR/MAOpt.h"
#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Transforms/LoopInvariantObservationMotionPass.h"
#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIRPassTestUtil.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ValueSymbolTable.h"
#include "llvm/IR/Verifier.h"

#include <utility>

using namespace mair;

namespace {

TEST(MAIRBarrierObject, DistinguishesAllocationRootsFromPointerArguments) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
target triple = "x86_64-unknown-linux-gnu"
@global = internal global i32 0
declare noalias ptr @malloc(i64) allockind("alloc") allocsize(0)
declare ptr @custom(i64) allockind("alloc") allocsize(0)
define void @objects(ptr %caller) {
  %stack = alloca i32
  %heap = call ptr @malloc(i64 4)
  %maybe_shared = call ptr @custom(i64 4)
  store i32 0, ptr %stack
  store i32 0, ptr %heap
  store i32 0, ptr %maybe_shared
  store i32 0, ptr @global
  store i32 0, ptr %caller
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("objects");
  auto Graph = buildGraph(Function);
  using Kind = MemoryObject::Kind;
  auto Check = [&](const llvm::Value *Base, Kind Expected, bool Captured) {
    ASSERT_NE(Base, nullptr);
    const auto *Object = Graph.getMemoryObject(*Base);
    ASSERT_NE(Object, nullptr);
    EXPECT_EQ(Object->getKind(), Expected);
    EXPECT_EQ(Object->getAllocationRoot(),
              Expected == Kind::Unknown ? nullptr : Base);
    EXPECT_EQ(Object->mayBeCaptured(), Captured);
  };
  Check(Function.getValueSymbolTable()->lookup("stack"), Kind::Stack, false);
  Check(Function.getValueSymbolTable()->lookup("heap"), Kind::Heap, false);
  Check(Function.getValueSymbolTable()->lookup("maybe_shared"), Kind::Heap,
        true);
  Check(Module->getNamedGlobal("global"), Kind::Global, true);
  Check(Function.getArg(0), Kind::Unknown, true);
}

MAIROptimizationConfig stackLifetimeOnlyConfig() {
  auto Config = MAIROptimizationConfig::generic();
  auto Never = DefaultBarrierTrait::isForwardBarrier;
  Config.setBarrierPolicy({{{Never, Never}}, nullptr, false, true});
  return Config;
}

TEST(MAIRBarrierObject, SlotLifetimeReachesJoinAndEnclosingLoops) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)
define void @nested(i1 %choose, i1 %repeat.inner, i1 %repeat.outer, ptr %unknown) {
entry:
  %changing = alloca i32
  %stable = alloca i32
  br label %outer
outer:
  br label %inner
inner:
  store i32 1, ptr %stable
  store i32 2, ptr %changing
  br i1 %choose, label %scope, label %join
scope:
  call void @llvm.lifetime.end.p0(ptr %changing)
  call void @llvm.lifetime.start.p0(ptr %changing)
  br label %join
join:
  store i32 3, ptr %unknown
  br i1 %repeat.inner, label %inner, label %latch
latch:
  br i1 %repeat.outer, label %outer, label %exit
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("nested");
  auto Graph = buildGraph(Function, stackLifetimeOnlyConfig());
  ASSERT_EQ(Graph.children().size(), 1u);
  const auto &Outer = *Graph.children().front();
  ASSERT_EQ(Outer.children().size(), 1u);
  const auto &Inner = *Outer.children().front();
  const auto *Header = findBlockExit(Inner, "inner");
  const auto *Join = findBlockEntry(Inner, "join");
  ASSERT_NE(Header, nullptr);
  ASSERT_NE(Join, nullptr);
  const auto *Dom = Header->findChild(*Join, PPEdgeKind::Dom);
  const auto *PostDom = Join->findChild(*Header, PPEdgeKind::PostDom);
  ASSERT_NE(Dom, nullptr);
  ASSERT_NE(PostDom, nullptr);
  const auto *ScopeEntry = findBlockEntry(Inner, "scope");
  const auto *ScopeExit = findBlockExit(Inner, "scope");
  ASSERT_TRUE(ScopeEntry && ScopeExit);
  for (const auto *Edge : {Header->findChild(*ScopeEntry, PPEdgeKind::Dom),
                           Join->findChild(*ScopeExit, PPEdgeKind::PostDom)}) {
    ASSERT_NE(Edge, nullptr);
    EXPECT_EQ(Edge->getBarrierKind(), BarrierKind::None);
  }
  for (auto Name : {"changing", "stable", "unknown"}) {
    SCOPED_TRACE(Name);
    const auto *Object =
        Inner.getMemoryObject(*Function.getValueSymbolTable()->lookup(Name));
    ASSERT_NE(Object, nullptr);
    ASSERT_EQ(Object->getNumUses(), 1u);
    const auto &Obs = *Object->user_begin();
    bool Blocked = Object->getBase()->getName() != "stable";
    EXPECT_EQ(!Obs.canCross(Dom->getBarrierKind()), Blocked);
    EXPECT_EQ(!Obs.canCross(PostDom->getBarrierKind()), Blocked);
    EXPECT_EQ(Outer.blocksLoopMotion(Obs), Blocked);
    EXPECT_EQ(Inner.blocksLoopMotion(Obs), Blocked);
  }
  EXPECT_TRUE(Graph.verify());
}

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

TEST(MAIRBarrierObject, InAllocaInvokeBlocksItsSlotAndUnknownBases) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare i32 @__gxx_personality_v0(...)
declare void @consume(ptr, ptr inalloca(i32))
define void @caller(ptr %unknown) personality ptr @__gxx_personality_v0 {
entry:
  %other = alloca i32
  %args = alloca inalloca i32
  store i32 1, ptr %other
  store i32 2, ptr %args
  store i32 3, ptr %unknown
  br label %call
call:
  invoke void @consume(ptr %other, ptr inalloca(i32) %args)
      to label %normal unwind label %unwind
normal:
  br label %join
unwind:
  %lp = landingpad { ptr, i32 } cleanup
  br label %join
join:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  ASSERT_FALSE(llvm::verifyModule(*Module, &llvm::errs()));
  auto &Function = *Module->getFunction("caller");
  auto Graph = buildGraph(Function, stackLifetimeOnlyConfig());
  const auto *CallEntry = findBlockEntry(Graph, "call");
  const auto *CallExit = findBlockExit(Graph, "call");
  const auto *Normal = findBlockEntry(Graph, "normal");
  const auto *Unwind = findBlockEntry(Graph, "unwind");
  const auto *Join = findBlockEntry(Graph, "join");
  ASSERT_TRUE(CallEntry && CallExit && Normal && Unwind && Join);
  expectEdge(*CallEntry, *CallExit, PPEdgeKind::Dom, BarrierKind::None);
  expectEdge(*CallExit, *CallEntry, PPEdgeKind::PostDom, BarrierKind::None);
  for (const auto *Arm : {Normal, Unwind})
    expectEdge(*Join, Graph.getBBExitRepresentative(*Arm->getBasicBlock()),
               PPEdgeKind::PostDom, BarrierKind::None);
  const auto *Args = Function.getValueSymbolTable()->lookup("args");
  const auto *Other = Function.getValueSymbolTable()->lookup("other");
  ASSERT_TRUE(Args && Other);
  for (const auto *Edge : {CallExit->findChild(*Normal, PPEdgeKind::Dom),
                           CallExit->findChild(*Unwind, PPEdgeKind::Dom),
                           CallExit->findChild(*Join, PPEdgeKind::Dom),
                           Join->findChild(*CallExit, PPEdgeKind::PostDom)}) {
    ASSERT_NE(Edge, nullptr);
    SCOPED_TRACE(Edge->getNode().getBasicBlock()->getName().str());
    const auto &Barrier = Edge->getBarrierKind();
    EXPECT_EQ(Barrier.Profiles, BarrierKind::None);
    ASSERT_EQ(Barrier.LifetimeSlots.size(), 1u);
    EXPECT_EQ(Barrier.LifetimeSlots.front(), Args);
    const llvm::Value *Bases[] = {Args, Function.getArg(0), Other};
    for (const auto *Base : Bases) {
      SCOPED_TRACE(Base->getName().str());
      const auto *Object = Graph.getMemoryObject(*Base);
      ASSERT_NE(Object, nullptr);
      ASSERT_EQ(Object->getNumUses(), 1u);
      EXPECT_EQ(Object->user_begin()->canCross(Barrier), Base == Other);
    }
  }
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRBarrierObject, BatchPathsPropagateOnlyReachableLifetimeSlots) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @llvm.lifetime.start.p0(ptr)
define void @paths(i32 %route, i1 %mark, i1 %join) {
entry:
  %a = alloca i32
  %b = alloca i32
  switch i32 %route, label %left [ i32 1, label %right
                                   i32 2, label %left.join
                                   i32 3, label %right.join
                                   i32 4, label %left.mark
                                   i32 5, label %right.mark ]
left:
  br i1 %mark, label %left.mark, label %exit
right:
  br i1 %mark, label %right.mark, label %exit
left.mark:
  call void @llvm.lifetime.start.p0(ptr %a)
  br i1 %join, label %left.join, label %exit
right.mark:
  call void @llvm.lifetime.start.p0(ptr %b)
  br i1 %join, label %right.join, label %exit
left.join:
  %repeat = freeze i1 poison
  br i1 %repeat, label %left.mark, label %exit
right.join:
  br label %exit
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  ASSERT_FALSE(llvm::verifyModule(*Module, &llvm::errs()));
  auto &Function = *Module->getFunction("paths");
  auto Graph = buildGraph(Function, stackLifetimeOnlyConfig());
  const auto &Entry = Graph.getBBExitRepresentative(Function.front());
  const auto &Exit = Graph.getBBEntryRepresentative(Function.back());
  const auto *SlotA = Function.getValueSymbolTable()->lookup("a");
  const auto *SlotB = Function.getValueSymbolTable()->lookup("b");
  ASSERT_TRUE(SlotA && SlotB);
  auto Check = [&](llvm::StringRef DomCovered, llvm::StringRef PostDomCovered,
                   llvm::ArrayRef<const llvm::Value *> Slots) {
    const auto *DomTarget = findBlockEntry(Graph, DomCovered);
    const auto *PostDomTarget = findBlockExit(Graph, PostDomCovered);
    ASSERT_TRUE(DomTarget && PostDomTarget);
    for (const auto *Edge :
         {Entry.findChild(*DomTarget, PPEdgeKind::Dom),
          Exit.findChild(*PostDomTarget, PPEdgeKind::PostDom)}) {
      ASSERT_NE(Edge, nullptr);
      SCOPED_TRACE(::testing::Message()
                   << (Edge->isDom() ? "Dom " : "PostDom ")
                   << Edge->getNode().getBasicBlock()->getName().str());
      const auto &Barrier = Edge->getBarrierKind();
      EXPECT_EQ(Barrier.Profiles, BarrierKind::None);
      EXPECT_EQ(Barrier.LifetimeSlots.size(), Slots.size());
      for (const auto *Slot : Slots)
        EXPECT_TRUE(llvm::is_contained(Barrier.LifetimeSlots, Slot))
            << Slot->getName().str();
    }
  };
  Check("left.join", "left", {SlotA});
  Check("right.join", "right", {SlotB});
  Check("exit", "entry", {SlotA, SlotB});
  Check("left.mark", "left.mark", {SlotA});
  Check("right.mark", "right.mark", {});
  EXPECT_TRUE(Graph.verify());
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
               Forward ? BarrierKind::Profile0 : BarrierKind::None);
    expectEdge(*Second, *First, PPEdgeKind::PostDom,
               Forward ? BarrierKind::None : BarrierKind::Profile0);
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
    const auto Kind = SharedOnly ? BarrierKind::Profile0 : BarrierKind::Always;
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
  expectEdge(After, Before, PPEdgeKind::PostDom, BarrierKind::Profile0);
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
    MAIRGraph Graph =
        buildGraph<CallBarrierTrait, DefaultBarrierTrait>(Function);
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
        Graph.addEdge(Target, Boundary, Kind, nullptr, BarrierKind::Profile0);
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

unsigned profileByWidth(const MemoryObject &, const MemoryRegion &Region) {
  uint64_t Bytes = std::get<AbstractAccess>(Region).getSize().getConstant();
  return Bytes == 8 ? 0u : Bytes == 4 ? 1u : 2u;
}

TEST(MAIRBarrierObject, FullCoverageKeepsTheWitnessOnTheOpenSide) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @event()
define void @directions(ptr %wide, ptr %narrow, ptr %small) {
  %wide.early = load i64, ptr %wide
  %narrow.early = load i32, ptr %narrow
  %small.early = load i8, ptr %small
  call void @event()
  %wide.late = load i64, ptr %wide
  %narrow.late = load i32, ptr %narrow
  %small.late = load i8, ptr %small
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("directions");
  auto Config = MAIROptimizationConfig::generic();
  auto Call = [](const llvm::Instruction &Inst) {
    return llvm::isa<llvm::CallBase>(Inst);
  };
  auto Never = [](const llvm::Instruction &) { return false; };
  Config.setBarrierPolicy({{{Call, Never}, {Never, Call}, {Never, Never}},
                           profileByWidth,
                           /*AssumeCaptured=*/false});
  MAIRGraph Graph = buildGraph(Function, Config);
  MAIRGraphAnalysisManager AM;
  RedundantObservationEliminationPass().run(Graph, AM);
  const char *Expected[] = {"wide.late", "narrow.early", "small.early"};
  for (const auto &Arg : Function.args()) {
    const MemoryObject *Object = Graph.getMemoryObject(Arg);
    ASSERT_NE(Object, nullptr);
    ASSERT_EQ(Object->getNumUses(), 1u);
    EXPECT_EQ(Object->user_begin()->getInstruction()->getName(),
              Expected[Arg.getArgNo()]);
  }
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRBarrierObject, FullCoverageRequiresAPathOpenToBothWidths) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @event()
define void @routes(ptr %base) {
entry:
  %wide = load i64, ptr %base
  call void @event()
  %narrow = load i32, ptr %base
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("routes");
  auto Config = MAIROptimizationConfig::generic();
  auto Call = [](const llvm::Instruction &Inst) {
    return llvm::isa<llvm::CallBase>(Inst);
  };
  auto Never = [](const llvm::Instruction &) { return false; };
  Config.setBarrierPolicy({{{Call, Never}, {Never, Never}, {Never, Never}},
                           profileByWidth,
                           /*AssumeCaptured=*/false});
  for (unsigned OtherPathBlocks : {1u, 2u}) {
    SCOPED_TRACE(OtherPathBlocks);
    MAIRGraph Graph = buildGraph(Function, Config);
    auto *Wide = findMutableMemoryProgramPoint(Graph, "entry");
    ASSERT_NE(Wide, nullptr);
    ProgramPoint *Narrow = nullptr;
    for (const auto &Edge : Wide->children())
      if (Edge.isDom())
        Narrow = &Edge.getNode();
    ASSERT_NE(Narrow, nullptr);
    ASSERT_EQ(Narrow->size(), 1u);
    expectEdge(*Wide, *Narrow, PPEdgeKind::Dom, BarrierKind::Profile0);
    auto &Via = Graph.createProgramPoint(
        ProgramPointSite::anchored(*std::next(Function.front().begin()),
                                   ProgramPointSite::Kind::MemoryInst));
    Graph.addEdge(*Wide, Via, PPEdgeKind::Dom, nullptr,
                  static_cast<BarrierKind>(1u << OtherPathBlocks));
    Graph.addEdge(Via, *Narrow, PPEdgeKind::Dom);
    MAIRGraphAnalysisManager AM;
    RedundantObservationEliminationPass().run(Graph, AM);
    EXPECT_EQ(Wide->size(), 1u);
    EXPECT_EQ(Narrow->size(), OtherPathBlocks == 1 ? 1u : 0u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, FullCoverageSkipsTheSelectorOnUnconditionalEdges) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @event()
define void @reads(ptr %base) {
  %wide = load i64, ptr %base
  call void @event()
  %narrow = load i32, ptr %base
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("reads");
  BarrierProfile::Predicate Call = [](const llvm::Instruction &Inst) {
    return llvm::isa<llvm::CallBase>(Inst);
  };
  BarrierProfile::Predicate Never = [](const llvm::Instruction &) {
    return false;
  };
  for (bool Block : {false, true}) {
    SCOPED_TRACE(Block);
    auto Check = Block ? Call : Never;
    auto Config = MAIROptimizationConfig::generic();
    Config.setBarrierPolicy({{{Check, Check}, {Check, Check}},
                             [](const MemoryObject &, const MemoryRegion &) {
                               ADD_FAILURE() << "unexpected profile query";
                               return 0u;
                             },
                             /*AssumeCaptured=*/false});
    MAIRGraph Graph = buildGraph(Function, Config);
    MAIRGraphAnalysisManager AM;
    RedundantObservationEliminationPass().run(Graph, AM);
    const MemoryObject *Object = Graph.getMemoryObject(*Function.getArg(0));
    ASSERT_NE(Object, nullptr);
    EXPECT_EQ(Object->getNumUses(), Block ? 2u : 1u);
  }
}

TEST(MAIRBarrierObject, FullCoverageUsesASurvivingWitnessAcrossWidths) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @event()
define void @chain(ptr %base) {
entry:
  %first = load i64, ptr %base
  call void @event()
  br label %tail
tail:
  %middle = load i64, ptr %base
  %last = load i32, ptr %base
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("chain");
  const auto Never = DefaultBarrierTrait::isForwardBarrier;
  const auto Call = CallBarrierTrait::isForwardBarrier;
  for (unsigned BlockedBytes : {4u, 1u, 0u}) {
    SCOPED_TRACE(BlockedBytes);
    const auto Narrow = BlockedBytes == 4 ? Call : Never;
    const auto Small = BlockedBytes == 1 ? Call : Never;
    auto Config = MAIROptimizationConfig::generic();
    Config.setBarrierPolicy({{{Never, Never}, {Narrow, Narrow}, {Small, Small}},
                             profileByWidth,
                             false});
    for (bool SamePoint : {false, true}) {
      SCOPED_TRACE(SamePoint);
      MAIRGraph Graph = buildGraph(Function, Config);
      auto *Object = Graph.getMemoryObject(*Function.getArg(0));
      ASSERT_NE(Object, nullptr);
      if (SamePoint) {
        auto *Middle = findMutableMemoryProgramPoint(Graph, "tail");
        auto Last = llvm::find_if(Object->users(), [](const Observation &Obs) {
          return Obs.getInstruction()->getName() == "last";
        });
        ASSERT_NE(Middle, nullptr);
        ASSERT_NE(Last, Object->user_end());
        auto *LastPoint = Last->getParent();
        Middle->addObservation(*Last);
        LastPoint->erase(*Last);
      }
      MAIRGraphAnalysisManager AM;
      for (unsigned Round : {1u, 2u}) {
        SCOPED_TRACE(Round);
        RedundantObservationEliminationPass().run(Graph, AM);
        ASSERT_EQ(Object->getNumUses(), 1u);
        const Observation &Survivor = *Object->user_begin();
        EXPECT_EQ(Survivor.getInstruction()->getName(),
                  BlockedBytes == 4 ? "middle" : "first");
        EXPECT_EQ(Survivor.isDeletable(), BlockedBytes != 4);
        EXPECT_TRUE(Graph.verify());
      }
    }
  }
}

TEST(MAIRBarrierObject, FullCoverageSurvivesMotionIntoTheParentScope) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @event() willreturn nounwind
define void @chain(ptr %base, i1 %again) {
entry:
  %first = load i64, ptr %base
  call void @event()
  br label %loop
loop:
  %middle = load i64, ptr %base
  %last = load i32, ptr %base
  br i1 %again, label %loop, label %exit
exit:
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("chain");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  const auto Never = DefaultBarrierTrait::isForwardBarrier;
  const auto Call = CallBarrierTrait::isForwardBarrier;
  for (bool BlockNarrow : {false, true}) {
    SCOPED_TRACE(BlockNarrow);
    auto Narrow = BlockNarrow ? Call : Never;
    auto Config = MAIROptimizationConfig::generic();
    Config.setBarrierPolicy(
        {{{Never, Never}, {Narrow, Narrow}}, profileByWidth, false});
    MAIRGraph Graph = createGraphWithFunctionAnalyses(Function, FAM, Config);
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, &PIC, &FAM);
    auto *Object = Graph.getMemoryObject(*Function.getArg(0));
    ASSERT_NE(Object, nullptr);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    ASSERT_EQ(Object->getNumUses(), 2u);
    runPassOnGraphTree(LoopInvariantObservationMotionPass(), Graph, AM);
    runPassOnGraphTree(RedundantObservationEliminationPass(), Graph, AM);
    EXPECT_EQ(Object->getNumUses(), BlockNarrow ? 2u : 1u);
    bool KeepsMiddle =
        llvm::any_of(Object->users(), [](const Observation &Obs) {
          return Obs.getInstruction()->getName() == "middle" &&
                 !Obs.isMovable();
        });
    EXPECT_EQ(KeepsMiddle, BlockNarrow);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRBarrierObject, FullCoverageBuildsOnlyTheQueriedBlockedRelation) {
  llvm::LLVMContext Ctx;
  std::string IR;
  llvm::raw_string_ostream Out(IR);
  Out << "declare void @event()\ndefine void @chain(ptr %base) {\n";
  for (unsigned Index = 0; Index < 64; ++Index)
    Out << "  load i32, ptr %base\n  call void @event()\n";
  Out << "  %last = load i32, ptr %base\n  ret void\n}\n";
  auto Module = parseModule(IR, Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("chain");
  const auto Call = CallBarrierTrait::isForwardBarrier;
  const auto Never = DefaultBarrierTrait::isForwardBarrier;
  auto Config = MAIROptimizationConfig::generic();
  Config.setBarrierPolicy(
      {{{Never, Call}, {Call, Call}}, profileByWidth, false});
  MAIRGraph Graph = buildGraph(Function, Config);
  MAIRGraphAnalysisManager AM;
  auto Info = RedundantObservationAnalysis().run(Graph, AM);
  EXPECT_EQ(Info.getNumReachabilityTables(), 0u);
  const auto *Object = Graph.getMemoryObject(*Function.getArg(0));
  ASSERT_NE(Object, nullptr);
  auto Last = llvm::find_if(Object->users(), [](const Observation &Obs) {
    return Obs.getInstruction()->getName() == "last";
  });
  ASSERT_NE(Last, Object->user_end());
  EXPECT_FALSE(Info.isCovered(*Last, {}));
  EXPECT_EQ(Info.getNumReachabilityTables(), 1u);
}

} // namespace
