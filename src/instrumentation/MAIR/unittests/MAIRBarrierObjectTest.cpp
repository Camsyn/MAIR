#include "MAIR/Analysis/RedundantObservationAnalysis.h"
#include "MAIR/MAOpt.h"
#include "MAIR/Transforms/CommonObservationMotionPass.h"
#include "MAIR/Transforms/LoopInvariantObservationMotionPass.h"
#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Transforms/SimplifyGraphPass.h"
#include "MAIRPassTestUtil.h"
#include "llvm/Analysis/ValueTracking.h"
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

// The policy ASan uses for stack lifetimes, without its calls. An end closes
// the forward direction and a start clears it again, as in ASan.
BarrierSummary classifyLifetime(const llvm::Instruction &I, bool Forward) {
  BarrierSummary Barrier(classifyBarrier(I, SyncDirection::Both));
  const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
  if (!Call)
    return Barrier;
  auto AddSlot = [&](const llvm::Value *Operand, FactState State) {
    if (!llvm::isa<llvm::PoisonValue>(Operand))
      Barrier.addFact(
          llvm::dyn_cast<llvm::AllocaInst>(llvm::getUnderlyingObject(Operand)),
          State);
  };
  switch (Call->getIntrinsicID()) {
  case llvm::Intrinsic::lifetime_end:
    AddSlot(Call->getArgOperand(0),
            Forward ? FactState::Blocks : FactState::Clear);
    break;
  case llvm::Intrinsic::lifetime_start:
    AddSlot(Call->getArgOperand(0),
            Forward ? FactState::Clear : FactState::Blocks);
    break;
  case llvm::Intrinsic::stackrestore:
    Barrier.addFact(nullptr, Forward ? FactState::Clear : FactState::Blocks);
    break;
  default:
    break;
  }
  if (Call->hasInAllocaArgument())
    for (unsigned Index = 0; Index < Call->arg_size(); ++Index)
      if (Call->paramHasAttr(Index, llvm::Attribute::InAlloca))
        AddSlot(Call->getArgOperand(Index), FactState::Unknown);
  return Barrier;
}

FactPolicy lifetimeRestricts(const MemoryObject &Object) {
  using Kind = MemoryObject::Kind;
  switch (Object.getKind()) {
  case Kind::Heap:
  case Kind::Global:
    return {FactScope::None, /*Unnamed=*/false};
  case Kind::Stack: {
    const auto *Alloca =
        llvm::dyn_cast_or_null<llvm::AllocaInst>(Object.getAllocationRoot());
    return {FactScope::OwnSlot, Alloca && Alloca->isArrayAllocation()};
  }
  case Kind::Unknown:
    return {FactScope::All, /*Unnamed=*/true};
  }
  llvm_unreachable("unknown memory object kind");
}

MAIROptimizationConfig stackLifetimeOnlyConfig() {
  auto Config = MAIROptimizationConfig::generic();
  Config.setBarrierPolicy(
      {classifyLifetime, nullptr, lifetimeRestricts, /*AssumeCaptured=*/false});
  return Config;
}

// A marker restricts the object whose slot it names, and an object of unknown
// root. A start after an end leaves the forward direction clear and closes
// the backward one; an object of another slot crosses both.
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
    EXPECT_EQ(Edge->getBarrier(), BarrierCause::None);
  }
  // The two paths to the join end the slot's lifetime in one of them and not
  // in the other; the start there is the last event, so the forward direction
  // is clear and the backward one is not.
  struct Case {
    const char *Name;
    bool Forwards;
    bool Backwards;
    bool BlocksLoops;
  };
  for (Case C :
       {Case{"changing", true, false, true}, Case{"stable", true, true, false},
        Case{"unknown", true, false, true}}) {
    SCOPED_TRACE(C.Name);
    const auto *Object =
        Inner.getMemoryObject(*Function.getValueSymbolTable()->lookup(C.Name));
    ASSERT_NE(Object, nullptr);
    ASSERT_EQ(Object->getNumUses(), 1u);
    const auto &Obs = *Object->user_begin();
    EXPECT_EQ(Obs.canCross(Dom->getBarrier()), C.Forwards);
    EXPECT_EQ(Obs.canCross(PostDom->getBarrier()), C.Backwards);
    EXPECT_EQ(Outer.blocksLoopMotion(Obs), C.BlocksLoops);
    EXPECT_EQ(Inner.blocksLoopMotion(Obs), C.BlocksLoops);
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
                PPEdgeKind Direction, BarrierSummary Kind) {
  const ProgramPointEdge *Child = From.findChild(To, Direction);
  const ProgramPointEdge *Parent = To.findParent(From, Direction);
  ASSERT_NE(Child, nullptr);
  ASSERT_NE(Parent, nullptr);
  EXPECT_EQ(Child->getBarrier(), Kind);
  EXPECT_EQ(Parent->getBarrier(), Kind);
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
  expectEdge(*CallEntry, *CallExit, PPEdgeKind::Dom, BarrierCause::None);
  expectEdge(*CallExit, *CallEntry, PPEdgeKind::PostDom, BarrierCause::None);
  for (const auto *Arm : {Normal, Unwind})
    expectEdge(*Join, Graph.getBBExitRepresentative(*Arm->getBasicBlock()),
               PPEdgeKind::PostDom, BarrierCause::None);
  const auto *Args = Function.getValueSymbolTable()->lookup("args");
  const auto *Other = Function.getValueSymbolTable()->lookup("other");
  ASSERT_TRUE(Args && Other);
  for (const auto *Edge : {CallExit->findChild(*Normal, PPEdgeKind::Dom),
                           CallExit->findChild(*Unwind, PPEdgeKind::Dom),
                           CallExit->findChild(*Join, PPEdgeKind::Dom),
                           Join->findChild(*CallExit, PPEdgeKind::PostDom)}) {
    ASSERT_NE(Edge, nullptr);
    SCOPED_TRACE(Edge->getNode().getBasicBlock()->getName().str());
    const auto &Barrier = Edge->getBarrier();
    ASSERT_EQ(Barrier.getFacts().size(), 1u);
    EXPECT_EQ(Barrier.getFacts().front().Slot, Args);
    const llvm::Value *Bases[] = {Args, Function.getArg(0), Other};
    for (const auto *Base : Bases) {
      SCOPED_TRACE(Base->getName().str());
      const auto *Object = Graph.getMemoryObject(*Base);
      ASSERT_NE(Object, nullptr);
      ASSERT_EQ(Object->getNumUses(), 1u);
      EXPECT_FALSE(Object->user_begin()->canCross(Barrier));
    }
  }
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRBarrierObject, BatchPathsPropagateOnlyReachableLifetimeFacts) {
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
  // A start closes only the backward direction.
  auto Check = [&](llvm::StringRef DomCovered, llvm::StringRef PostDomCovered,
                   bool ExpectedBackward) {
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
      const auto &Barrier = Edge->getBarrier();
      EXPECT_EQ(Barrier.getCauses(), BarrierCause::None);
      if (!ExpectedBackward) {
        EXPECT_TRUE(Barrier.getFacts().empty());
      } else {
        // A start leaves the forward direction clear and blocks the backward
        // one, so both directions carry a fact, with opposite states.
        ASSERT_FALSE(Barrier.getFacts().empty());
        for (const BarrierFact &Fact : Barrier.getFacts())
          EXPECT_EQ(Fact.State,
                    Edge->isDom() ? FactState::Clear : FactState::Blocks);
      }
    }
  };
  Check("left.join", "left", true);
  Check("right.join", "right", true);
  Check("exit", "entry", true);
  Check("left.mark", "left.mark", true);
  Check("right.mark", "right.mark", false);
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
    auto Config = MAIROptimizationConfig::generic();
    Config.setBarrierPolicy(
        MAIRBarrierPolicy::fromTraits<LifetimeBarrierTrait>());
    MAOpt Opt(Function, FAM, &PIC, false, Config);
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
               Forward ? BarrierCause::Sync : BarrierCause::None);
    expectEdge(*Second, *First, PPEdgeKind::PostDom,
               Forward ? BarrierCause::None : BarrierCause::Sync);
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
    const BarrierSummary Kind =
        SharedOnly ? BarrierCause::Sync : BarrierCause::Always;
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
  expectEdge(Before, After, PPEdgeKind::Dom, BarrierCause::Always);
  expectEdge(After, Before, PPEdgeKind::PostDom, BarrierCause::Sync);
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
        Graph.addEdge(Target, Boundary, Kind, nullptr, BarrierCause::Sync);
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

// The objects of @objects, one per kind and capture state.
const char *const ObjectsIR = R"IR(
target triple = "x86_64-unknown-linux-gnu"
@global = internal global [8 x i8] zeroinitializer
@published = external global ptr
declare noalias ptr @malloc(i64) allockind("alloc") allocsize(0)
define void @objects(ptr %unknown) {
  %stack = alloca [8 x i8]
  %escaped = alloca [8 x i8]
  %heap = call ptr @malloc(i64 8)
  %shared = call ptr @malloc(i64 8)
  store ptr %escaped, ptr @published
  store ptr %shared, ptr @published
  store i8 0, ptr %stack
  store i8 0, ptr %escaped
  store i8 0, ptr %heap
  store i8 0, ptr %shared
  store i8 0, ptr @global
  store i8 0, ptr %unknown
  ret void
}
)IR";

const MemoryObject &objectNamed(const MAIRGraph &Graph,
                                const llvm::Function &Function,
                                llvm::StringRef Name) {
  const llvm::Value *Base = Function.getValueSymbolTable()->lookup(Name);
  if (!Base)
    Base = Function.getParent()->getNamedGlobal(Name);
  const MemoryObject *Object = Base ? Graph.getMemoryObject(*Base) : nullptr;
  if (!Object)
    llvm::report_fatal_error("missing memory object");
  return *Object;
}

// Which causes each object crosses, by the generic rules: Sync if no other
// thread can reach the object, Free if it is not on the heap.
TEST(MAIRBarrierObject, ObjectsIgnoreCausesByKindAndCapture) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(ObjectsIR, Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("objects");
  struct Case {
    const char *Name;
    bool Sync, Free;
  };
  for (bool AssumeCaptured : {false, true}) {
    SCOPED_TRACE(AssumeCaptured);
    auto Config = MAIROptimizationConfig::generic();
    Config.setObjectsMayBeCaptured(AssumeCaptured);
    MAIRGraph Graph = buildGraph(Function, Config);
    const auto &Policy = Graph.getOptimizationConfig().getBarrierPolicy();
    for (Case C :
         {Case{"stack", true, true}, Case{"escaped", false, true},
          Case{"heap", true, false}, Case{"shared", false, false},
          Case{"global", false, true}, Case{"unknown", false, false}}) {
      SCOPED_TRACE(C.Name);
      const MemoryObject &Object = objectNamed(Graph, Function, C.Name);
      EXPECT_EQ(Object.canCross(BarrierCause::Sync, Policy),
                C.Sync && !AssumeCaptured);
      EXPECT_EQ(Object.canCross(BarrierCause::Free, Policy), C.Free);
      EXPECT_EQ(
          Object.canCross(BarrierCause::Sync | BarrierCause::Free, Policy),
          C.Sync && !AssumeCaptured && C.Free);
      EXPECT_FALSE(Object.canCross(BarrierCause::Always, Policy));
      EXPECT_TRUE(Object.canCross(BarrierSummary(), Policy));
    }
  }
}

BarrierCause ignoreSyncOnGlobals(const MemoryObject &Object) {
  return Object.getKind() == MemoryObject::Kind::Global ? BarrierCause::Sync
                                                        : BarrierCause::None;
}

TEST(MAIRBarrierObject, SanitizerRuleAddsIgnoredCauses) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(ObjectsIR, Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("objects");
  auto Config = MAIROptimizationConfig::generic();
  MAIRBarrierPolicy Policy;
  Policy.AlsoIgnores = ignoreSyncOnGlobals;
  Config.setBarrierPolicy(Policy);
  MAIRGraph Graph = buildGraph(Function, Config);
  const auto &Global = objectNamed(Graph, Function, "global");
  const auto &Shared = objectNamed(Graph, Function, "shared");
  EXPECT_TRUE(Global.canCross(BarrierCause::Sync | BarrierCause::Free, Policy));
  EXPECT_FALSE(Global.canCross(BarrierCause::Always, Policy));
  EXPECT_FALSE(Shared.canCross(BarrierCause::Sync, Policy));
}

// A lifetime fact restricts the object whose slot it names, and every object
// of unknown root, which may lie in that slot.
TEST(MAIRBarrierObject, LifetimeFactsRestrictTheNamedSlotAndUnknownObjects) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(ObjectsIR, Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("objects");
  auto Config = stackLifetimeOnlyConfig();
  MAIRGraph Graph = buildGraph(Function, Config);
  const auto &Policy = Graph.getOptimizationConfig().getBarrierPolicy();
  BarrierSummary Fact;
  Fact.addFact(Function.getValueSymbolTable()->lookup("stack"),
               FactState::Blocks);
  struct Case {
    const char *Name;
    bool Crosses;
  };
  // %escaped is another stack object, whose slot the fact does not name.
  for (Case C :
       {Case{"stack", false}, Case{"escaped", true}, Case{"heap", true},
        Case{"global", true}, Case{"unknown", false}}) {
    SCOPED_TRACE(C.Name);
    const MemoryObject &Object = objectNamed(Graph, Function, C.Name);
    EXPECT_EQ(Object.canCross(Fact, Policy), C.Crosses);
    EXPECT_FALSE(Object.canCross(BarrierCause::Always, Policy));
  }
}

// The restriction belongs to the object, not to the bytes an observation
// reads: a read past the end of a private stack object crosses the barriers
// that the object crosses.
TEST(MAIRBarrierObject, ObservationsOfOneObjectShareItsRestriction) {
  llvm::LLVMContext Ctx;
  auto Module = parseModule(R"IR(
declare void @opaque()
define void @reads() {
entry:
  %buf = alloca [8 x i8]
  %tail = getelementptr i8, ptr %buf, i64 6
  %first = load i64, ptr %buf
  %straddle = load i32, ptr %tail
  call void @opaque()
  %second = load i64, ptr %buf
  %again = load i32, ptr %tail
  ret void
}
)IR",
                            Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("reads");
  auto Config = MAIROptimizationConfig::generic();
  Config.setBarrierPolicy({[](const llvm::Instruction &I, bool Forward) {
    return BarrierSummary(classifyBarrier(I, SyncDirection::Both));
  }});
  MAIRGraph Graph = buildGraph(Function, Config);
  const ProgramPoint *Load = findMemoryProgramPoint(Graph, "entry");
  ASSERT_NE(Load, nullptr);
  const MemoryObject &Buf = Load->begin()->getMemoryObject();
  ASSERT_EQ(Buf.getKind(), MemoryObject::Kind::Stack);
  ASSERT_FALSE(Buf.mayBeCaptured());
  for (const Observation &Obs : Buf.users())
    EXPECT_TRUE(Obs.canCross(BarrierCause::Sync | BarrierCause::Free));
  MAIRGraphAnalysisManager AM;
  RedundantObservationEliminationPass().run(Graph, AM);
  EXPECT_EQ(Buf.getNumUses(), 2u);
  EXPECT_TRUE(Graph.verify());
}

// Objects that the barriers of a graph treat alike share one relation.
TEST(RedundantObservationAnalysis, SharesRelationsAmongAlikeObjects) {
  llvm::LLVMContext Ctx;
  std::string IR = "declare void @opaque()\n"
                   "declare void @llvm.lifetime.start.p0(ptr)\n"
                   "define void @slots(ptr %p) {\n";
  llvm::raw_string_ostream Out(IR);
  for (unsigned Index = 0; Index < 8; ++Index)
    Out << "  %slot" << Index << " = alloca i32\n";
  Out << "  call void @llvm.lifetime.start.p0(ptr %slot0)\n";
  for (unsigned Round = 0; Round < 2; ++Round) {
    for (unsigned Index = 0; Index < 8; ++Index)
      Out << "  load i32, ptr %slot" << Index << "\n";
    Out << "  load i32, ptr %p\n  call void @opaque()\n";
  }
  Out << "  ret void\n}\n";
  auto Module = parseModule(Out.str(), Ctx);
  ASSERT_TRUE(Module);
  auto &Function = *Module->getFunction("slots");
  auto Config = MAIROptimizationConfig::generic();
  Config.setBarrierPolicy({classifyLifetime, nullptr, lifetimeRestricts,
                           /*AssumeCaptured=*/false});
  MAIRGraph Graph = buildGraph(Function, Config);
  MAIRGraphAnalysisManager AM;
  auto Info = RedundantObservationAnalysis().run(Graph, AM);
  // The slots without a marker of their own share one relation, the marked
  // slot has one of its own, and the argument of unknown root, which the
  // marker restricts whatever slot it names, another.
  EXPECT_EQ(Info.getNumRelations(), 3u);
}

} // namespace
