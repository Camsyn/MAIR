#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIRPassTestUtil.h"

#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/FormatVariadic.h"

#include <set>

using namespace mair;

namespace {

llvm::Function &prepare(llvm::LLVMContext &Ctx,
                        std::unique_ptr<llvm::Module> &M,
                        llvm::PassInstrumentationCallbacks &PIC,
                        llvm::FunctionAnalysisManager &FAM) {
  M = parseModule(R"IR(
define void @f(ptr %p) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %value = load i8, ptr %pi, align 1
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                  Ctx);
  EXPECT_TRUE(M);
  registerLoopAnalyses(FAM, PIC);
  return *M->getFunction("f");
}

TEST(LoopPeriodicObservationCombinePass, AggregatesAUnitStrideLoop) {
  llvm::LLVMContext Ctx;
  std::unique_ptr<llvm::Module> M;
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  llvm::Function &F = prepare(Ctx, M, PIC, FAM);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "exit"), 1u);
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass,
     AddressSanitizerAggregatesAUnitStrideLoop) {
  llvm::LLVMContext Ctx;
  std::unique_ptr<llvm::Module> M;
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  llvm::Function &F = prepare(Ctx, M, PIC, FAM);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(
      F, FAM, MAIROptimizationConfig::forAddressSanitizer());
  llvm::Instruction *Load = findMutableMemoryProgramPoint(Graph, "header")
                                ->begin()
                                ->getInstructions()
                                .front();
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "exit"), 1u);
  ASSERT_EQ(Graph.children().size(), 1u);
  auto Exits = Graph.children().front()->getLoopExits();
  ASSERT_EQ(Exits.size(), 1u);
  const ProgramPoint &Target = *Exits.front();
  EXPECT_EQ(Target.getParent(), &Graph);
  ASSERT_EQ(Target.size(), 1u);
  EXPECT_TRUE(Target.hasAlwaysGuard());
  const Observation &Combined = *Target.begin();
  EXPECT_EQ(Combined.getInstructions(),
            (llvm::ArrayRef<llvm::Instruction *>{Load}));
  ASSERT_NE(Combined.getContiguousRegion(), nullptr);
  EXPECT_EQ(*Combined.getContiguousRegion(),
            AbstractAccess(F.getArg(0), AbstractValue::constant(0),
                           AbstractValue::constant(4)));
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass, LeavesAStraightLineLoadInPlace) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p) {
entry:
  %value = load i8, ptr %p, align 1
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(*M->getFunction("f"), FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  EXPECT_TRUE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "entry"), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass,
     PreservesMixedCandidateOrderWithAndWithoutMerging) {
  for (bool Merge : {true, false}) {
    for (bool SinglePoint : {true, false}) {
      SCOPED_TRACE(Merge);
      SCOPED_TRACE(SinglePoint);
      llvm::LLVMContext Ctx;
      auto M = parseModule(R"IR(
define void @f(ptr %base, ptr %fixed) {
entry:
  br label %header
header:
  %index = phi i64 [ 0, %entry ], [ %next, %header ]
  %varying = getelementptr i8, ptr %base, i64 %index
  %first = load i8, ptr %fixed, align 1
  %second = load i8, ptr %varying, align 1
  %third = load i8, ptr %fixed, align 1
  store i8 0, ptr %varying, align 1
  %fifth = load i8, ptr %varying, align 1
  %sixth = load i8, ptr %fixed, align 1
  %next = add nuw i64 %index, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                           Ctx);
      ASSERT_TRUE(M);
      llvm::Function &F = *M->getFunction("f");
      llvm::PassInstrumentationCallbacks PIC;
      llvm::FunctionAnalysisManager FAM;
      registerLoopAnalyses(FAM, PIC);
      MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
      ASSERT_EQ(Graph.children().size(), 1u);
      MAIRGraph &LoopGraph = *Graph.children().front();
      llvm::SmallVector<ProgramPoint *, 6> Sources;
      llvm::SmallVector<llvm::Instruction *, 6> Origins;
      for (ProgramPoint &PP : LoopGraph) {
        if (PP.empty())
          continue;
        ASSERT_EQ(PP.size(), 1u);
        Sources.push_back(&PP);
        Origins.push_back(PP.begin()->getInstructions().front());
      }
      ASSERT_EQ(Sources.size(), 6u);
      if (SinglePoint) {
        for (ProgramPoint *Source : llvm::ArrayRef(Sources).drop_front()) {
          Sources.front()->addObservation(*Source->begin());
          Source->erase(Source->begin());
        }
        ASSERT_EQ(Sources.front()->size(), 6u);
      }
      ASSERT_TRUE(Graph.verify());
      MAIRGraphAnalysisManager AM;
      registerMAIRGraphAnalyses(AM, &PIC, &FAM);
      LoopPeriodicObservationCombinePass Pass(Merge);
      EXPECT_FALSE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

      llvm::SmallVector<llvm::Instruction *, 3> Remaining;
      for (ProgramPoint &PP : LoopGraph) {
        EXPECT_EQ(PP.getParent(), &LoopGraph);
        EXPECT_TRUE(PP.hasAlwaysGuard());
        for (Observation &Obs : PP) {
          EXPECT_EQ(Obs.getParent(), &PP);
          ASSERT_EQ(Obs.getInstructions().size(), 1u);
          Remaining.push_back(Obs.getInstructions().front());
        }
      }
      EXPECT_EQ(llvm::ArrayRef(Remaining),
                (llvm::ArrayRef<llvm::Instruction *>{Origins[0], Origins[2],
                                                     Origins[5]}));
      ASSERT_EQ(LoopGraph.getLoopExits().size(), 1u);
      const ProgramPoint &Target = *LoopGraph.getLoopExits().front();
      EXPECT_EQ(Target.getParent(), &Graph);
      EXPECT_TRUE(Target.hasAlwaysGuard());
      ASSERT_EQ(Target.size(), Merge ? 2u : 3u);
      unsigned TargetIndex = 0;
      for (const Observation &Obs : Target) {
        EXPECT_EQ(Obs.getParent(), &Target);
        ASSERT_NE(Obs.getContiguousRegion(), nullptr);
        EXPECT_EQ(*Obs.getContiguousRegion(),
                  AbstractAccess(F.getArg(0), AbstractValue::constant(0),
                                 AbstractValue::constant(4)));
        EXPECT_EQ(Obs.getKind(),
                  TargetIndex == 1u ? AccessKind::Write : AccessKind::Read);
        EXPECT_EQ(Obs.getLevel(), TargetIndex == 1u ? 2u : 1u);
        if (Merge && TargetIndex == 0u) {
          EXPECT_EQ(Obs.getInstructions(), (llvm::ArrayRef<llvm::Instruction *>{
                                               Origins[1], Origins[4]}));
        } else {
          llvm::Instruction *Origin =
              TargetIndex == 0u ? Origins[1]
                                : (TargetIndex == 1u ? Origins[3] : Origins[4]);
          EXPECT_EQ(Obs.getInstructions(),
                    (llvm::ArrayRef<llvm::Instruction *>{Origin}));
        }
        ++TargetIndex;
      }
      EXPECT_TRUE(Graph.verify());
      EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());
      EXPECT_TRUE(Graph.verify());
    }
  }
}

TEST(LoopPeriodicObservationCombinePass,
     ProvenanceFallbackAcceptsOnlyLoadsAndStores) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @probe(ptr) memory(none)

define void @f(ptr %p) {
entry:
  br label %header
header:
  %index = phi i64 [ 0, %entry ], [ %next, %header ]
  %pointer = getelementptr i8, ptr %p, i64 %index
  %derived = getelementptr i8, ptr %pointer, i64 0
  %value = load i8, ptr %pointer, align 1
  store i8 0, ptr %pointer, align 1
  call void @probe(ptr %pointer)
  %next = add nuw i64 %index, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  ASSERT_EQ(Graph.children().size(), 1u);
  MAIRGraph &LoopGraph = *Graph.children().front();
  llvm::Instruction *Load = nullptr;
  llvm::Instruction *Store = nullptr;
  llvm::Instruction *GEP = nullptr;
  llvm::Instruction *Call = nullptr;
  for (llvm::BasicBlock &BB : F) {
    for (llvm::Instruction &Insn : BB) {
      if (llvm::isa<llvm::LoadInst>(Insn))
        Load = &Insn;
      if (llvm::isa<llvm::StoreInst>(Insn))
        Store = &Insn;
      if (Insn.getName() == "derived")
        GEP = &Insn;
      if (llvm::isa<llvm::CallInst>(Insn))
        Call = &Insn;
    }
  }
  ASSERT_NE(Load, nullptr);
  ASSERT_NE(Store, nullptr);
  ASSERT_NE(GEP, nullptr);
  ASSERT_NE(Call, nullptr);
  ProgramPoint *Source = findMutableMemoryProgramPoint(Graph, "header");
  ASSERT_NE(Source, nullptr);
  for (ProgramPoint &PP : LoopGraph)
    while (!PP.empty())
      PP.erase(PP.begin());
  AbstractAccess Region(F.getArg(0), AbstractValue::constant(0),
                        AbstractValue::constant(1));
  for (llvm::Instruction *Origin : {GEP, Load, Call, Store}) {
    Observation &Obs = Source->addObservation(
        Observation({Origin}, Region,
                    Origin == Store ? AccessKind::Write : AccessKind::Read));
    EXPECT_TRUE(Obs.isMovable());
  }
  ASSERT_TRUE(Graph.verify());
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  llvm::ScalarEvolution &SE = AM.getResult<LoopAnalysis>(LoopGraph).getSE();
  EXPECT_FALSE(llvm::isa<llvm::SCEVAddRecExpr>(SE.getSCEV(F.getArg(0))));
  const auto *Recurrence = llvm::dyn_cast<llvm::SCEVAddRecExpr>(
      SE.getSCEV(llvm::getLoadStorePointerOperand(Load)));
  ASSERT_NE(Recurrence, nullptr);
  EXPECT_EQ(Recurrence->getLoop(), LoopGraph.getLoop());
  EXPECT_EQ(llvm::getLoadStorePointerOperand(Store),
            llvm::getLoadStorePointerOperand(Load));
  EXPECT_EQ(llvm::getPointerOperand(GEP),
            llvm::getLoadStorePointerOperand(Load));

  LoopPeriodicObservationCombinePass Pass;
  EXPECT_FALSE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());
  ASSERT_EQ(Source->size(), 2u);
  EXPECT_EQ(Source->begin()->getInstructions(),
            (llvm::ArrayRef<llvm::Instruction *>{GEP}));
  EXPECT_EQ(std::next(Source->begin())->getInstructions(),
            (llvm::ArrayRef<llvm::Instruction *>{Call}));
  ASSERT_EQ(LoopGraph.getLoopExits().size(), 1u);
  const ProgramPoint &Target = *LoopGraph.getLoopExits().front();
  EXPECT_EQ(Target.getParent(), &Graph);
  EXPECT_TRUE(Target.hasAlwaysGuard());
  ASSERT_EQ(Target.size(), 2u);
  unsigned TargetIndex = 0;
  for (const Observation &Obs : Target) {
    EXPECT_EQ(Obs.getParent(), &Target);
    EXPECT_EQ(Obs.getInstructions(), (llvm::ArrayRef<llvm::Instruction *>{
                                         TargetIndex == 0u ? Load : Store}));
    ASSERT_NE(Obs.getContiguousRegion(), nullptr);
    EXPECT_EQ(*Obs.getContiguousRegion(),
              AbstractAccess(F.getArg(0), AbstractValue::constant(0),
                             AbstractValue::constant(4)));
    ++TargetIndex;
  }
  EXPECT_TRUE(Graph.verify());
  EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass, PreservesRangeBoundarySelection) {
  struct BoundaryCase {
    llvm::StringRef Name;
    llvm::StringRef Count;
    llvm::StringRef Start;
    int64_t Step;
    bool IsRange;
  };
  const BoundaryCase Cases[] = {
      {"zero count", "0", "0", 2, false},
      {"constant size overflow", "9223372036854775808", "0", 2, false},
      {"negative step underflow", "4", "4", -2, false},
      {"constant count symbolic start", "4", "%start", 2, true},
      {"negative step symbolic start", "4", "%start", -2, false},
      {"symbolic count symbolic start", "%count", "%start", 2, true},
      {"symbolic count negative step", "%count", "6", -2, false},
  };
  for (const BoundaryCase &Case : Cases) {
    SCOPED_TRACE(Case.Name.str());
    llvm::LLVMContext Ctx;
    auto M = parseModule(llvm::formatv(R"IR(
define void @f(ptr %base, i64 %count, i64 %start) {{
entry:
  %initial = getelementptr i8, ptr %base, i64 {0}
  br label %header
header:
  %iteration = phi i64 [ 0, %entry ], [ %next, %body ]
  %offset = phi i64 [ {0}, %entry ], [ %next.offset, %body ]
  %more = icmp ult i64 %iteration, {1}
  br i1 %more, label %body, label %exit
body:
  %address = getelementptr i8, ptr %base, i64 %offset
  %value = load i16, ptr %address, align 1
  %next.offset = add i64 %offset, {2}
  %next = add nuw i64 %iteration, 1
  br label %header
exit:
  ret void
}
)IR",
                                       Case.Start, Case.Count, Case.Step)
                             .str(),
                         Ctx);
    ASSERT_TRUE(M);
    ASSERT_FALSE(llvm::verifyModule(*M, &llvm::errs()));
    llvm::Function &F = *M->getFunction("f");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    registerLoopAnalyses(FAM, PIC);
    MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
    ASSERT_EQ(Graph.children().size(), 1u);
    MAIRGraph &LoopGraph = *Graph.children().front();
    ProgramPoint *Source = findMutableMemoryProgramPoint(Graph, "body");
    ASSERT_NE(Source, nullptr);
    ASSERT_EQ(Source->size(), 1u);
    llvm::Instruction *Origin = Source->begin()->getInstructions().front();
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, &PIC, &FAM);
    LoopPeriodicObservationCombinePass Pass;
    EXPECT_FALSE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());
    EXPECT_TRUE(Source->empty());
    ASSERT_EQ(LoopGraph.getLoopExits().size(), 1u);
    const ProgramPoint &Target = *LoopGraph.getLoopExits().front();
    EXPECT_EQ(Target.getParent(), &Graph);
    EXPECT_TRUE(Target.hasAlwaysGuard());
    ASSERT_EQ(Target.size(), 1u);
    const Observation &Combined = *Target.begin();
    EXPECT_EQ(Combined.getParent(), &Target);
    EXPECT_EQ(Combined.getInstructions(),
              (llvm::ArrayRef<llvm::Instruction *>{Origin}));
    EXPECT_EQ(Combined.getKind(), AccessKind::Read);
    if (Case.IsRange && Case.Count == "%count") {
      // [base + start, + 2 * count): the size is an expression of the count.
      const AbstractAccess *Range = Combined.getContiguousRegion();
      ASSERT_NE(Range, nullptr);
      EXPECT_EQ(Range->getBase(), F.getArg(0));
      EXPECT_EQ(Range->getOffset(), AbstractValue::symbol(*F.getArg(2)));
      ASSERT_TRUE(Range->hasSizeExpr());
      using Kind = MAIRScalarExpr::Kind;
      const MAIRScalarExpr Size = Range->getSizeExpr();
      ASSERT_EQ(Size.getKind(), Kind::Mul);
      ASSERT_EQ(Size.operands().size(), 2u);
      ASSERT_EQ(Size.operands()[0].getKind(), Kind::Constant);
      EXPECT_EQ(Size.operands()[0].getConstant(), llvm::APInt(65, 2));
      ASSERT_EQ(Size.operands()[1].getKind(), Kind::ZeroExtend);
      ASSERT_EQ(Size.operands()[1].operands()[0].getKind(), Kind::LLVMValue);
      EXPECT_EQ(Size.operands()[1].operands()[0].getLLVMValue(), F.getArg(1));
    } else if (Case.IsRange) {
      ASSERT_NE(Combined.getContiguousRegion(), nullptr);
      EXPECT_EQ(*Combined.getContiguousRegion(),
                AbstractAccess(F.getArg(0), AbstractValue::symbol(*F.getArg(2)),
                               AbstractValue::constant(8)));
    } else {
      const PeriodicRegion *Periodic = Combined.getPeriodicRegion();
      ASSERT_NE(Periodic, nullptr);
      EXPECT_EQ(Periodic->getBase(), F.getArg(0));
      const MAIRScalarExpr &Start = Periodic->getStart();
      using Kind = MAIRScalarExpr::Kind;
      EXPECT_TRUE(Start.getType()->isPointerTy());
      if (Case.Start == "0") {
        ASSERT_EQ(Start.getKind(), Kind::LLVMValue);
        EXPECT_EQ(Start.getLLVMValue(), F.getArg(0));
      } else {
        ASSERT_EQ(Start.getKind(), Kind::Add);
        ASSERT_EQ(Start.operands().size(), 2u);
        ASSERT_EQ(Start.operands()[0].getKind(), Kind::LLVMValue);
        EXPECT_EQ(Start.operands()[0].getLLVMValue(), F.getArg(0));
        const MAIRScalarExpr &Offset = Start.operands()[1];
        if (Case.Start == "%start") {
          ASSERT_EQ(Offset.getKind(), Kind::LLVMValue);
          EXPECT_EQ(Offset.getLLVMValue(), F.getArg(2));
        } else {
          ASSERT_EQ(Offset.getKind(), Kind::Constant);
          EXPECT_EQ(Offset.getConstant(), llvm::APInt(64, Case.Start, 10));
        }
      }
      ASSERT_EQ(Periodic->getStride().getKind(), Kind::Constant);
      EXPECT_EQ(Periodic->getStride().getConstant(),
                llvm::APInt(64, Case.Step));
      ASSERT_EQ(Periodic->getAccessSize().getKind(), Kind::Constant);
      EXPECT_EQ(Periodic->getAccessSize().getConstant(), llvm::APInt(64, 2));
      const MAIRScalarExpr &Count = Periodic->getTripCount();
      unsigned CountBits = Case.Count == "0" ? 2u : 65u;
      ASSERT_EQ(Count.getType()->getIntegerBitWidth(), CountBits);
      if (Case.Count == "%count") {
        ASSERT_EQ(Count.getKind(), Kind::ZeroExtend);
        ASSERT_EQ(Count.operands().size(), 1u);
        ASSERT_EQ(Count.operands()[0].getKind(), Kind::LLVMValue);
        EXPECT_EQ(Count.operands()[0].getLLVMValue(), F.getArg(1));
      } else {
        ASSERT_EQ(Count.getKind(), Kind::Constant);
        EXPECT_EQ(Count.getConstant(), llvm::APInt(CountBits, Case.Count, 10));
      }
    }
    EXPECT_TRUE(Graph.verify());
    EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(MAIRGraphPass, PeriodicCombineRejectsMismatchedProvenanceRecurrences) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, ptr %q) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %qi = getelementptr i8, ptr %q, i64 %i
  %pv = load i8, ptr %pi, align 1
  %qv = load i8, ptr %qi, align 1
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  ProgramPoint *Source = nullptr;
  ProgramPoint *OtherSource = nullptr;
  llvm::Instruction *PLoad = nullptr;
  llvm::Instruction *QLoad = nullptr;
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  for (ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.isMemoryInstSite() || PP.getBasicBlock()->getName() != "header")
      continue;
    const llvm::Instruction *I = &PP.getAnchor();
    if (I->getName() == "pv") {
      Source = &PP;
      PLoad = const_cast<llvm::Instruction *>(I);
    } else if (I->getName() == "qv") {
      OtherSource = &PP;
      QLoad = const_cast<llvm::Instruction *>(I);
    }
  }
  ASSERT_NE(Source, nullptr);
  ASSERT_NE(OtherSource, nullptr);
  ASSERT_NE(PLoad, nullptr);
  ASSERT_NE(QLoad, nullptr);
  while (!Source->empty())
    Source->erase(Source->begin());
  while (!OtherSource->empty())
    OtherSource->erase(OtherSource->begin());

  const llvm::Argument *P = F.getArg(0);
  Observation Combined(
      {PLoad, QLoad},
      AbstractAccess(P, AbstractValue::constant(0), AbstractValue::constant(1)),
      AccessKind::Read);
  Source->addObservation(Combined);

  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  LoopPeriodicObservationCombinePass Pass;
  runPassOnGraphTree(Pass, Graph, AM);

  EXPECT_EQ(Source->size(), 1u);
  const ProgramPoint *Exit = findBlockEntry(Graph, "exit");
  ASSERT_NE(Exit, nullptr);
  EXPECT_TRUE(Exit->empty());
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, PeriodicCombineCanPreserveSingleInstructionProvenance) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %a = load i8, ptr %pi, align 1
  %b = load i8, ptr %pi, align 1
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  LoopPeriodicObservationCombinePass Pass(
      /*MergeEquivalentObservations=*/false);
  EXPECT_FALSE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

  const ProgramPoint *ExitEntry = findBlockEntry(Graph, "exit");
  ASSERT_NE(ExitEntry, nullptr);
  ASSERT_EQ(ExitEntry->size(), 2u);
  for (const Observation &Obs : *ExitEntry)
    EXPECT_EQ(Obs.getInstructions().size(), 1u);
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, PeriodicCombineDoesNotCrossCallBarrier) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier() readonly

define void @f(ptr %p) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %value = load i8, ptr %pi, align 1
  call void @barrier()
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses<CallBarrierTrait>(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  LoopPeriodicObservationCombinePass Pass;
  EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

  const ProgramPoint *Source = findMemoryProgramPoint(Graph, "header");
  const ProgramPoint *ExitEntry = findBlockEntry(Graph, "exit");
  ASSERT_NE(Source, nullptr);
  ASSERT_NE(ExitEntry, nullptr);
  EXPECT_EQ(Source->size(), 1u);
  EXPECT_TRUE(ExitEntry->empty());
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, PeriodicCombineRejectsPrecedingCallBarrier) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier() readonly

define void @f(ptr %p) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  call void @barrier()
  %pi = getelementptr i8, ptr %p, i64 %i
  %value = load i8, ptr %pi, align 1
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses<CallBarrierTrait>(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  LoopPeriodicObservationCombinePass Pass;
  EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

  const ProgramPoint *Source = findMemoryProgramPoint(Graph, "header");
  const ProgramPoint *ExitEntry = findBlockEntry(Graph, "exit");
  ASSERT_NE(Source, nullptr);
  ASSERT_NE(ExitEntry, nullptr);
  EXPECT_EQ(Source->size(), 1u);
  EXPECT_TRUE(ExitEntry->empty());
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, PeriodicCombineRejectsFollowingForwardBarrier) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
declare void @barrier() readonly

define void @f(ptr %p) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %value = load i8, ptr %pi, align 1
  call void @barrier()
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph =
      createGraphWithFunctionAnalyses<ForwardCallBarrierTrait>(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  LoopPeriodicObservationCombinePass Pass;
  EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

  const ProgramPoint *Source = findMemoryProgramPoint(Graph, "header");
  const ProgramPoint *ExitEntry = findBlockEntry(Graph, "exit");
  ASSERT_NE(Source, nullptr);
  ASSERT_NE(ExitEntry, nullptr);
  EXPECT_EQ(Source->size(), 1u);
  EXPECT_TRUE(ExitEntry->empty());
  EXPECT_TRUE(Graph.verify());
}

TEST(MAIRGraphPass, PeriodicCombineRejectsFollowingReleaseBarrier) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @f(ptr %p, ptr %flag) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pi = getelementptr i8, ptr %p, i64 %i
  %value = load i8, ptr %pi, align 1
  store atomic i32 1, ptr %flag release, align 4
  %next = add i64 %i, 1
  %done = icmp eq i64 %next, 4
  br i1 %done, label %exit, label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);

  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph =
      createGraphWithFunctionAnalyses<ForwardReleaseBarrierTrait>(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  LoopPeriodicObservationCombinePass Pass;
  EXPECT_TRUE(runPassOnGraphTree(Pass, Graph, AM).areAllPreserved());

  const ProgramPoint *Source = findMemoryProgramPoint(Graph, "header");
  const ProgramPoint *ExitEntry = findBlockEntry(Graph, "exit");
  ASSERT_NE(Source, nullptr);
  ASSERT_NE(ExitEntry, nullptr);
  EXPECT_EQ(Source->size(), 1u);
  EXPECT_TRUE(ExitEntry->empty());
  EXPECT_TRUE(Graph.verify());
}

// Evaluates a size or count expression with \p Leaf bound to \p LeafValue.
llvm::APInt evaluate(const MAIRScalarExpr &Expr, const llvm::Value *Leaf,
                     uint64_t LeafValue) {
  using Kind = MAIRScalarExpr::Kind;
  unsigned Bits = Expr.getType()->getIntegerBitWidth();
  auto Operand = [&](unsigned Index) {
    return evaluate(Expr.operands()[Index], Leaf, LeafValue);
  };
  switch (Expr.getKind()) {
  case Kind::Constant:
    return Expr.getConstant();
  case Kind::LLVMValue:
    EXPECT_EQ(Expr.getLLVMValue(), Leaf);
    return llvm::APInt(Bits, LeafValue);
  case Kind::BackedgeCount:
    EXPECT_EQ(Expr.getLoopHeader(), Leaf);
    return llvm::APInt(Bits, LeafValue);
  case Kind::ZeroExtend:
    return Operand(0).zext(Bits);
  case Kind::Add:
    return Operand(0) + Operand(1);
  case Kind::Mul:
    return Operand(0) * Operand(1);
  case Kind::UDiv:
    return Operand(0).udiv(Operand(1));
  case Kind::UMin:
    return llvm::APIntOps::umin(Operand(0), Operand(1));
  default:
    ADD_FAILURE() << "unexpected expression kind";
    return llvm::APInt(Bits, 0);
  }
}

constexpr const char *DataDependentLoopIR = R"IR(
declare void @g()

define void @f(ptr %a, ptr %b) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %pa = getelementptr inbounds i64, ptr %a, i64 %i
  %v = load i64, ptr %pa, align 8
  %neg = icmp slt i64 %v, 0
  br i1 %neg, label %exit, label %body
body:
  %pb = getelementptr inbounds i64, ptr %b, i64 %i
  store i64 1, ptr %pb, align 8
  CALL
  %next = add nuw nsw i64 %i, 1
  br label %header
exit:
  ret void
}
)IR";

// SCEV computes no trip count for a loop that leaves on loaded data. At the
// exit, %i holds the backedge-taken count BTC: the load in the header ran
// BTC + 1 times, the store after the exit test BTC times.
TEST(LoopPeriodicObservationCombinePass, ReadsTheTripCountOffAnExitValue) {
  llvm::LLVMContext Ctx;
  std::string IR = DataDependentLoopIR;
  IR.replace(IR.find("CALL"), 4, "");
  auto M = parseModule(IR, Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);
  ASSERT_TRUE(isa<llvm::SCEVCouldNotCompute>(
      FAM.getResult<llvm::ScalarEvolutionAnalysis>(F).getBackedgeTakenCount(
          *FAM.getResult<llvm::LoopAnalysis>(F).begin())));

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "body"), 0u);
  ASSERT_EQ(observationCount(Graph, "exit"), 2u);
  const llvm::Value *I = nullptr;
  for (llvm::BasicBlock &Block : F)
    for (llvm::Instruction &Inst : Block)
      if (Inst.getName() == "i")
        I = &Inst;
  ASSERT_NE(I, nullptr);
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "exit")
      continue;
    for (const Observation &Obs : PP) {
      const AbstractAccess *Range = Obs.getContiguousRegion();
      ASSERT_NE(Range, nullptr);
      ASSERT_TRUE(Range->hasSizeExpr());
      bool IsLoad = Obs.getKind() == AccessKind::Read;
      EXPECT_EQ(Range->getBase(), F.getArg(IsLoad ? 0 : 1));
      for (uint64_t BTC : {0, 1, 7}) {
        SCOPED_TRACE(BTC);
        EXPECT_EQ(evaluate(Range->getSizeExpr(), I, BTC).getZExtValue(),
                  8 * (IsLoad ? BTC + 1 : BTC));
      }
    }
  }
  EXPECT_TRUE(Graph.verify());
}

// No induction variable gives the count at the exit: %n is an i8 that wraps
// after 256 iterations, %i has no wrap flags and steps by 2. The count is
// then the backedges of %header, counted by a counter inserted at
// materialization; the IR is not changed here.
constexpr const char *UncountedLoopIR = R"IR(
define void @f(ptr %a, ptr %b) {
entry:
  br label %header
header:
  %n = phi i8 [ 0, %entry ], [ %n.next, %body ]
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %pa = getelementptr i32, ptr %a, i64 %i
  %v = load i64, ptr %pa, align 8
  %neg = icmp slt i64 %v, 0
  br i1 %neg, label %exit, label %body
body:
  %pb = getelementptr i32, ptr %b, i64 %i
  store i64 1, ptr %pb, align 8
  %n.next = add i8 %n, 1
  %next = add i64 %i, 2
  br label %header
exit:
  ret void
}
)IR";

TEST(LoopPeriodicObservationCombinePass, CountsTheBackedgesWithoutACounter) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(UncountedLoopIR, Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  std::string Before = printModule(*M);
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(printModule(*M), Before);
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "body"), 0u);
  ASSERT_EQ(observationCount(Graph, "exit"), 2u);
  const llvm::BasicBlock *Header = &*std::next(F.begin());
  ASSERT_EQ(Header->getName(), "header");
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "exit")
      continue;
    for (const Observation &Obs : PP) {
      const AbstractAccess *Range = Obs.getContiguousRegion();
      ASSERT_NE(Range, nullptr);
      ASSERT_TRUE(Range->hasSizeExpr());
      bool IsLoad = Obs.getKind() == AccessKind::Read;
      EXPECT_EQ(Range->getBase(), F.getArg(IsLoad ? 0 : 1));
      // Past 256 iterations, where %n has wrapped.
      for (uint64_t BTC : {0, 1, 7, 300}) {
        SCOPED_TRACE(BTC);
        EXPECT_EQ(evaluate(Range->getSizeExpr(), Header, BTC).getZExtValue(),
                  8 * (IsLoad ? BTC + 1 : BTC));
      }
    }
  }
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass, ExitTripCountStopsAtACallBarrier) {
  llvm::LLVMContext Ctx;
  std::string IR = DataDependentLoopIR;
  IR.replace(IR.find("CALL"), 4, "call void @g()");
  auto M = parseModule(IR, Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses<CallBarrierTrait>(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_TRUE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 1u);
  EXPECT_EQ(observationCount(Graph, "body"), 1u);
  EXPECT_EQ(observationCount(Graph, "exit"), 0u);
  EXPECT_TRUE(Graph.verify());
}

// a[(unsigned char)i] before the exit test and b[(unsigned short)j] after it,
// in a loop that leaves on loaded data. Neither index carries wrap flags, so
// LPOC counts the backedges itself. The k-th access reads a[k mod 256]: the
// summary must cover exactly the distinct elements, without a hole and
// nothing past them (docs/mair-loops.md, 窄下标回环访问).
constexpr const char *WrappingIndexLoopIR = R"IR(
define void @f(ptr %a, ptr %b, ptr %key) {
entry:
  br label %header
header:
  %i = phi i8 [ 0, %entry ], [ %i.next, %body ]
  %j = phi i16 [ 0, %entry ], [ %j.next, %body ]
  %k = phi ptr [ %key, %entry ], [ %k.next, %body ]
  %v = load i64, ptr %k, align 8
  %ia = zext i8 %i to i64
  %pa = getelementptr inbounds i32, ptr %a, i64 %ia
  %x = load i32, ptr %pa, align 4
  %neg = icmp slt i64 %v, 0
  br i1 %neg, label %exit, label %body
body:
  %jb = zext i16 %j to i64
  %pb = getelementptr inbounds i32, ptr %b, i64 %jb
  store i32 %x, ptr %pb, align 4
  %i.next = add i8 %i, 1
  %j.next = add i16 %j, 1
  %k.next = getelementptr i8, ptr %k, i64 8
  br label %header
exit:
  ret void
}
)IR";

TEST(LoopPeriodicObservationCombinePass,
     CoversTheDistinctElementsOfAWrappingIndex) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(WrappingIndexLoopIR, Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "body"), 0u);
  ASSERT_EQ(observationCount(Graph, "exit"), 3u);
  const llvm::BasicBlock *Header = &*std::next(F.begin());
  ASSERT_EQ(Header->getName(), "header");
  unsigned Checked = 0;
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "exit")
      continue;
    for (const Observation &Obs : PP) {
      const AbstractAccess *Range = Obs.getContiguousRegion();
      if (!Range ||
          (Range->getBase() != F.getArg(0) && Range->getBase() != F.getArg(1)))
        continue;
      ASSERT_TRUE(Range->getOffset().isConstant());
      EXPECT_EQ(Range->getOffset().getConstant(), 0u);
      ASSERT_TRUE(Range->hasSizeExpr());
      bool IsLoad = Range->getBase() == F.getArg(0);
      unsigned Bits = IsLoad ? 8 : 16;
      for (uint64_t BTC :
           {0, 1, 7, 254, 255, 256, 299, 65534, 65535, 65536, 70000}) {
        SCOPED_TRACE(BTC);
        // The elements the accesses visit, by brute force.
        uint64_t Accesses = IsLoad ? BTC + 1 : BTC;
        std::set<uint64_t> Visited;
        for (uint64_t K = 0; K < Accesses; ++K)
          Visited.insert(K & ((uint64_t(1) << Bits) - 1));
        // They are the first Visited.size() elements: no hole.
        ASSERT_TRUE(Visited.empty() || *Visited.rbegin() + 1 == Visited.size());
        EXPECT_EQ(evaluate(Range->getSizeExpr(), Header, BTC).getZExtValue(),
                  4 * Visited.size());
      }
      ++Checked;
    }
  }
  EXPECT_EQ(Checked, 2u);
  EXPECT_TRUE(Graph.verify());
}

// a[(unsigned char)d] counting down from 255 and b[(unsigned char)q] from 1
// by 4, the second phase of a loop unrolled 4 times, in a loop that leaves on
// loaded data. Both summarize as periodic regions; the addresses they stand
// for must be exactly those the accesses visit (docs/mair-loops.md,
// 窄下标回环访问).
constexpr const char *WrappingPhasesLoopIR = R"IR(
define void @f(ptr %a, ptr %b, ptr %key) {
entry:
  br label %header
header:
  %d = phi i8 [ -1, %entry ], [ %d.next, %header ]
  %q = phi i8 [ 1, %entry ], [ %q.next, %header ]
  %k = phi ptr [ %key, %entry ], [ %k.next, %header ]
  %v = load i64, ptr %k, align 8
  %da = zext i8 %d to i64
  %pa = getelementptr inbounds i8, ptr %a, i64 %da
  %x = load i8, ptr %pa, align 1
  %qb = zext i8 %q to i64
  %pb = getelementptr inbounds i32, ptr %b, i64 %qb
  store i32 0, ptr %pb, align 4
  %d.next = add i8 %d, -1
  %q.next = add i8 %q, 4
  %k.next = getelementptr i8, ptr %k, i64 8
  %neg = icmp slt i64 %v, 0
  br i1 %neg, label %exit, label %header
exit:
  ret void
}
)IR";

// The constant byte offset of a periodic start Base or Base + C.
int64_t startOffset(const MAIRScalarExpr &Start, const llvm::Value *Base) {
  if (Start.getKind() == MAIRScalarExpr::Kind::LLVMValue) {
    EXPECT_EQ(Start.getLLVMValue(), Base);
    return 0;
  }
  EXPECT_EQ(Start.getKind(), MAIRScalarExpr::Kind::Add);
  EXPECT_EQ(Start.operands()[0].getLLVMValue(), Base);
  return Start.operands()[1].getConstant().getSExtValue();
}

TEST(LoopPeriodicObservationCombinePass,
     CoversTheDistinctElementsOfWrappingPhases) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(WrappingPhasesLoopIR, Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("f");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  const llvm::BasicBlock *Header = &*std::next(F.begin());
  unsigned Checked = 0;
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "exit")
      continue;
    for (const Observation &Obs : PP) {
      const PeriodicRegion *Region = Obs.getPeriodicRegion();
      if (!Region || (Region->getBase() != F.getArg(0) &&
                      Region->getBase() != F.getArg(1)))
        continue;
      bool IsA = Region->getBase() == F.getArg(0);
      int64_t Start = startOffset(Region->getStart(), Region->getBase());
      ASSERT_EQ(Region->getStride().getKind(), MAIRScalarExpr::Kind::Constant);
      int64_t Stride = Region->getStride().getConstant().getSExtValue();
      ASSERT_EQ(Region->getAccessSize().getKind(),
                MAIRScalarExpr::Kind::Constant);
      int64_t Size = Region->getAccessSize().getConstant().getSExtValue();
      for (uint64_t BTC : {0, 1, 62, 63, 64, 65, 200, 254, 255, 256, 299}) {
        SCOPED_TRACE(BTC);
        // The bytes the accesses touch, by brute force: each runs BTC + 1
        // times, the k-th at index 255 - k or 1 + 4k modulo 256.
        std::set<int64_t> Touched;
        for (uint64_t K = 0; K <= BTC; ++K) {
          int64_t Index = IsA ? (255 - K) & 255 : (1 + 4 * K) & 255;
          for (int64_t Byte = 0; Byte < (IsA ? 1 : 4); ++Byte)
            Touched.insert(Index * (IsA ? 1 : 4) + Byte);
        }
        std::set<int64_t> Covered;
        uint64_t Trips =
            evaluate(Region->getTripCount(), Header, BTC).getZExtValue();
        for (uint64_t K = 0; K < Trips; ++K)
          for (int64_t Byte = 0; Byte < Size; ++Byte)
            Covered.insert(Start + int64_t(K) * Stride + Byte);
        EXPECT_EQ(Covered, Touched);
      }
      ++Checked;
    }
  }
  EXPECT_EQ(Checked, 2u);
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass,
     SummarizesTwoExitSearchLoopWithExactPrefixPerExit) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define i64 @find_and_mark(ptr %a, ptr %b, i64 %n, i64 %x) {
entry:
  %pos = icmp sgt i64 %n, 0
  br i1 %pos, label %preheader, label %done
preheader:
  br label %header
header:
  %i = phi i64 [ 0, %preheader ], [ %inc, %latch ]
  %pa = getelementptr inbounds nuw i64, ptr %a, i64 %i
  %v = load i64, ptr %pa, align 8
  %hit = icmp eq i64 %v, %x
  br i1 %hit, label %found, label %latch
latch:
  %pb = getelementptr inbounds nuw i64, ptr %b, i64 %i
  store i64 1, ptr %pb, align 8
  %inc = add nuw nsw i64 %i, 1
  %end = icmp eq i64 %inc, %n
  br i1 %end, label %miss, label %header
found:
  br label %done
miss:
  br label %done
done:
  %r = phi i64 [ -1, %entry ], [ -1, %miss ], [ %i, %found ]
  ret i64 %r
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("find_and_mark");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "latch"), 0u);
  EXPECT_EQ(observationCount(Graph, "found"), 2u);
  EXPECT_EQ(observationCount(Graph, "miss"), 2u);
  ASSERT_TRUE(Graph.verify(&llvm::errs()));

  const llvm::Value *IV = &getBlock(F, "header").front();
  const llvm::Value *ArgN = F.getArg(2);
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock())
      continue;
    llvm::StringRef BBName = PP.getBasicBlock()->getName();
    if (BBName == "found") {
      for (const Observation &Obs : PP) {
        const AbstractAccess *Range = Obs.getContiguousRegion();
        ASSERT_NE(Range, nullptr);
        ASSERT_TRUE(Range->hasSizeExpr());
        const bool IsLoad = Obs.isRead();
        for (uint64_t BTC : {0, 1, 7}) {
          EXPECT_EQ(evaluate(Range->getSizeExpr(), IV, BTC).getZExtValue(),
                    8 * (IsLoad ? BTC + 1 : BTC));
        }
      }
    } else if (BBName == "miss") {
      for (const Observation &Obs : PP) {
        const AbstractAccess *Range = Obs.getContiguousRegion();
        ASSERT_NE(Range, nullptr);
        ASSERT_TRUE(Range->hasSizeExpr());
        for (uint64_t N : {1, 2, 8}) {
          EXPECT_EQ(evaluate(Range->getSizeExpr(), ArgN, N).getZExtValue(),
                    8 * N);
        }
      }
    }
  }
}

TEST(LoopPeriodicObservationCombinePass,
     SummarizesSingleDedicatedExitWithMultipleExitingEdgesAndMixedPhi) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define i64 @rotated_break_search(ptr %a, ptr %b, i64 %n, i64 %x) {
entry:
  %pos = icmp ugt i64 %n, 0
  br i1 %pos, label %preheader, label %ret
preheader:
  br label %header
header:
  %i = phi i64 [ 0, %preheader ], [ %inc, %latch ]
  %pa = getelementptr inbounds nuw i64, ptr %a, i64 %i
  %v = load i64, ptr %pa, align 8
  %hit = icmp eq i64 %v, %x
  br i1 %hit, label %loop.exit, label %latch
latch:
  %pb = getelementptr inbounds nuw i64, ptr %b, i64 %i
  store i64 1, ptr %pb, align 8
  %inc = add nuw i64 %i, 1
  %end = icmp eq i64 %inc, %n
  br i1 %end, label %loop.exit, label %header
loop.exit:
  ; Mixed LCSSA phi: %i on early break, %inc on full scan!
  ; LPOC must read BTC from %i (in %header), NOT from %res!
  %res = phi i64 [ %i, %header ], [ %inc, %latch ]
  br label %ret
ret:
  %out = phi i64 [ 0, %entry ], [ %res, %loop.exit ]
  ret i64 %out
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("rotated_break_search");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  // `a[i]` in %header dominates both exiting blocks (%header and %latch) -> BTC
  // + 1! `b[i]` in %latch runs BTC times on %header->%loop.exit and BTC + 1
  // times on %latch->%loop.exit, so it must stay in %latch!
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  EXPECT_EQ(observationCount(Graph, "latch"), 1u);
  ASSERT_EQ(observationCount(Graph, "loop.exit"), 1u);
  ASSERT_TRUE(Graph.verify(&llvm::errs()));

  const llvm::Value *IV = &getBlock(F, "header").front();
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "loop.exit" ||
        PP.empty())
      continue;
    const AbstractAccess *Range = PP.begin()->getContiguousRegion();
    ASSERT_NE(Range, nullptr);
    ASSERT_TRUE(Range->hasSizeExpr());
    for (uint64_t BTC : {0, 1, 5}) {
      EXPECT_EQ(evaluate(Range->getSizeExpr(), IV, BTC).getZExtValue(),
                8 * (BTC + 1));
    }
  }
}

TEST(LoopPeriodicObservationCombinePass,
     SuppressesMultiExitPeriodicSummaryForASanUnlessEnabled) {
  constexpr const char *StridedTwoExitIR = R"IR(
%struct.Entry = type { i64, i64 }

define i64 @find_strided(ptr %entries, i64 %n, i64 %key) {
entry:
  %pos = icmp sgt i64 %n, 0
  br i1 %pos, label %preheader, label %done
preheader:
  br label %header
header:
  %i = phi i64 [ 0, %preheader ], [ %inc, %latch ]
  %pk = getelementptr inbounds nuw %struct.Entry, ptr %entries, i64 %i, i32 0
  %k = load i64, ptr %pk, align 8
  %hit = icmp eq i64 %k, %key
  br i1 %hit, label %found, label %latch
latch:
  %inc = add nuw nsw i64 %i, 1
  %end = icmp eq i64 %inc, %n
  br i1 %end, label %miss, label %header
found:
  br label %done
miss:
  br label %done
done:
  %r = phi i64 [ -1, %entry ], [ -1, %miss ], [ %i, %found ]
  ret i64 %r
}
)IR";

  // 1. ASan suppresses multi-exit PeriodicRegion summaries by default.
  {
    llvm::LLVMContext Ctx;
    auto M = parseModule(StridedTwoExitIR, Ctx);
    ASSERT_TRUE(M);
    llvm::Function &F = *M->getFunction("find_strided");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    registerLoopAnalyses(FAM, PIC);
    MAIRGraph Graph = createGraphWithFunctionAnalyses(
        F, FAM, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, &PIC, &FAM);

    EXPECT_TRUE(
        runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "header"), 1u);
    EXPECT_EQ(observationCount(Graph, "found"), 0u);
    EXPECT_EQ(observationCount(Graph, "miss"), 0u);
    EXPECT_TRUE(Graph.verify());
  }

  // 2. TSan summarizes multi-exit PeriodicRegion onto both exits by default.
  {
    llvm::LLVMContext Ctx;
    auto M = parseModule(StridedTwoExitIR, Ctx);
    ASSERT_TRUE(M);
    llvm::Function &F = *M->getFunction("find_strided");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    registerLoopAnalyses(FAM, PIC);
    MAIRGraph Graph = createGraphWithFunctionAnalyses(
        F, FAM, MAIROptimizationConfig::forThreadSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, &PIC, &FAM);

    EXPECT_FALSE(
        runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "header"), 0u);
    EXPECT_EQ(observationCount(Graph, "found"), 1u);
    EXPECT_EQ(observationCount(Graph, "miss"), 1u);
    EXPECT_TRUE(Graph.verify());
  }

  // 3. Explicit override enables multi-exit PeriodicRegion under ASan too.
  {
    struct ScopedOverride {
      ScopedOverride() { setMultiExitPeriodicOverride(true); }
      ~ScopedOverride() { setMultiExitPeriodicOverride(std::nullopt); }
    } Enable;
    llvm::LLVMContext Ctx;
    auto M = parseModule(StridedTwoExitIR, Ctx);
    ASSERT_TRUE(M);
    llvm::Function &F = *M->getFunction("find_strided");
    llvm::PassInstrumentationCallbacks PIC;
    llvm::FunctionAnalysisManager FAM;
    registerLoopAnalyses(FAM, PIC);
    MAIRGraph Graph = createGraphWithFunctionAnalyses(
        F, FAM, MAIROptimizationConfig::forAddressSanitizer());
    MAIRGraphAnalysisManager AM;
    registerMAIRGraphAnalyses(AM, &PIC, &FAM);

    EXPECT_FALSE(
        runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
            .areAllPreserved());
    EXPECT_EQ(observationCount(Graph, "header"), 0u);
    EXPECT_EQ(observationCount(Graph, "found"), 1u);
    EXPECT_EQ(observationCount(Graph, "miss"), 1u);
    EXPECT_TRUE(Graph.verify());
  }
}

TEST(LoopPeriodicObservationCombinePass,
     RejectsSpeculatingInLoopPotentiallyZeroUDivStrideAtZeroTripExit) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define void @in_loop_udiv_stride(ptr %p, i64 %n, i64 %denom) {
entry:
  br label %header
header:
  %i = phi i64 [ 0, %entry ], [ %next, %body ]
  %more = icmp ult i64 %i, %n
  br i1 %more, label %body, label %exit
body:
  %step = udiv i64 16, %denom
  %off = mul i64 %i, %step
  %pi = getelementptr i8, ptr %p, i64 %off
  %v = load i8, ptr %pi, align 1
  %next = add i64 %i, 1
  br label %header
exit:
  ret void
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("in_loop_udiv_stride");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  // When %n == 0 and %denom == 0, %body never executes, so materializing
  // `udiv i64 16, %denom` unconditionally at %exit would introduce divide-by-0
  // UB. LPOC must keep the observation inside the loop.
  EXPECT_TRUE(
      runPassOnGraphTree(LoopPeriodicObservationCombinePass(), Graph, AM)
          .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "body"), 1u);
  EXPECT_EQ(observationCount(Graph, "exit"), 0u);
  EXPECT_TRUE(Graph.verify());
}

TEST(LoopPeriodicObservationCombinePass,
     ConvertsSequentialUMinExactCountAndDeduplicatesEqualDynamicExitRanges) {
  llvm::LLVMContext Ctx;
  auto M = parseModule(R"IR(
define i32 @umin_seq_and_dedup(ptr %a, i64 noundef %n, i64 noundef %m) {
entry:
  %n_pos = icmp ugt i64 %n, 0
  %m_pos = icmp ugt i64 %m, 0
  %go = and i1 %n_pos, %m_pos
  br i1 %go, label %header, label %done
header:
  %i = phi i64 [ 0, %entry ], [ %next, %header ]
  %pa = getelementptr inbounds i32, ptr %a, i64 %i
  %v1 = load i32, ptr %pa, align 4
  %v2 = load i32, ptr %pa, align 4
  %next = add nuw i64 %i, 1
  %c1 = icmp ult i64 %next, %n
  %c2 = icmp ult i64 %next, %m
  %more = select i1 %c1, i1 %c2, i1 false
  br i1 %more, label %header, label %exit
exit:
  %sum = add i32 %v1, %v2
  ret i32 %sum
done:
  ret i32 0
}
)IR",
                       Ctx);
  ASSERT_TRUE(M);
  llvm::Function &F = *M->getFunction("umin_seq_and_dedup");
  llvm::PassInstrumentationCallbacks PIC;
  llvm::FunctionAnalysisManager FAM;
  registerLoopAnalyses(FAM, PIC);
  MAIRGraph Graph = createGraphWithFunctionAnalyses(F, FAM);
  MAIRGraphAnalysisManager AM;
  registerMAIRGraphAnalyses(AM, &PIC, &FAM);

  EXPECT_FALSE(runPassOnGraphTree(LoopPeriodicObservationCombinePass(
                                      /*MergeEquivalentObservations=*/true),
                                  Graph, AM)
                   .areAllPreserved());
  EXPECT_EQ(observationCount(Graph, "header"), 0u);
  // Both %v1 and %v2 summarize to identical [a, 4 * umin(n, m)) at %exit and
  // should deduplicate to 1 observation without a synthetic backedge counter!
  ASSERT_EQ(observationCount(Graph, "exit"), 1u);
  for (const ProgramPoint &PP : testProgramPoints(Graph)) {
    if (!PP.getBasicBlock() || PP.getBasicBlock()->getName() != "exit" ||
        PP.empty())
      continue;
    const AbstractAccess *Range = PP.begin()->getContiguousRegion();
    ASSERT_NE(Range, nullptr);
    ASSERT_TRUE(Range->hasSizeExpr());
    std::string Printed;
    llvm::raw_string_ostream OS(Printed);
    Range->getSizeExpr().print(OS);
    EXPECT_EQ(Printed.find("backedges("), std::string::npos) << Printed;
  }
  EXPECT_TRUE(Graph.verify());
}

} // namespace
