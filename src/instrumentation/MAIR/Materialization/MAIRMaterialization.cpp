#include "MAIR/Materialization/MAIRMaterialization.h"
#include "MAIR/MAIRPostOpt.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/DomTreeUpdater.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include "llvm/Transforms/Utils/SSAUpdater.h"

#include <optional>

using namespace llvm;

#define DEBUG_TYPE "mair-materialization"

STATISTIC(NumSelectionInputs,
          "Number of observations a sanitizer selects lowering for");

namespace mair {
namespace {

struct PendingProgramPoint {
  const MaterializationUnit *Unit;
  Instruction *Cursor;
  bool Guarded;
  SmallVector<MaterializedObservation, 4> Observations;
};

bool isPatchBLoopExit(const BasicBlock &From, const BasicBlock &To,
                      const LoopInfo &LI) {
  for (Loop *L = LI.getLoopFor(&From); L; L = L->getParentLoop()) {
    if (L->contains(&To))
      continue;
    if (L->getUniqueExitBlock() == &To && L->getExitingBlock() == &From)
      return true;
  }
  return false;
}

Error validateGuard(const ProgramPoint &PP, const Instruction &Target) {
  const auto *Guard = std::get_if<AnyProvenanceExecutedGuard>(&PP.getGuard());
  if (!Guard)
    return Error::success();
  if (const BasicBlock *Reset = Guard->getResetBlock())
    if (Reset->getParent() != Target.getFunction())
      return createStringError(
          "execution guard reset is outside the target function");

  for (Instruction *I : Guard->getProvenance()) {
    if (!I || I->getFunction() != Target.getFunction())
      return createStringError(
          "execution guard provenance is outside the target function");
    if (I->getParent() == Target.getParent() && !I->comesBefore(&Target))
      return createStringError(
          "execution guard provenance does not precede its sink");
  }
  return Error::success();
}

Error validateObservation(const Observation &Obs, const Instruction &Target,
                          const DominatorTree &DT, const LoopInfo &LI) {
  auto ValidateBounds = [&](const AbstractAccess &Region) -> Error {
    const Value *Base = Region.getBase();
    const AbstractValue &Offset = Region.getOffset();
    const AbstractValue &Size = Region.getSize();
    bool OffsetIsCompletePointer =
        Offset.isSymbol() && Offset.getSymbol()->getType()->isPointerTy();
    bool OffsetHasMaterializableType =
        !Offset.isSymbol() || OffsetIsCompletePointer ||
        Offset.getSymbol()->getType()->isIntegerTy();
    bool SizeHasMaterializableType = Region.hasSizeExpr() || !Size.isSymbol() ||
                                     Size.getSymbol()->getType()->isIntegerTy();
    bool SizeAvailable =
        Region.hasSizeExpr()
            ? isValueAvailableAt(Region.getSizeExpr(), Target, DT, LI)
            : isValueAvailableAt(Size, Target, DT);
    if (!Base || !Base->getType()->isPointerTy() ||
        (!OffsetIsCompletePointer && !isValueAvailableAt(*Base, Target, DT)) ||
        !OffsetHasMaterializableType || !SizeHasMaterializableType ||
        !isValueAvailableAt(Offset, Target, DT) || !SizeAvailable)
      return createStringError(
          "contiguous region has an unavailable or unknown value");
    return Error::success();
  };

  if (const AbstractAccess *Region = Obs.getContiguousRegion())
    return ValidateBounds(*Region);

  if (const MaskedRegion *Region = Obs.getMaskedRegion()) {
    if (Error Err = ValidateBounds(Region->getBounds()))
      return Err;
    if (const Value *Mask = Region->getDynamicMask())
      if (!isValueAvailableAt(*Mask, Target, DT))
        return createStringError("masked region has an unavailable mask");
    return Error::success();
  }

  const PeriodicRegion *Region = Obs.getPeriodicRegion();
  if (!Region || !Region->getBase() ||
      !isValueAvailableAt(Region->getStart(), Target, DT, LI) ||
      !isValueAvailableAt(Region->getStride(), Target, DT, LI) ||
      !isValueAvailableAt(Region->getAccessSize(), Target, DT, LI) ||
      !isValueAvailableAt(Region->getTripCount(), Target, DT, LI))
    return createStringError(
        "periodic region has an unavailable or invalid expression");
  return Error::success();
}

Expected<MAIRMaterializationPlan> buildPlan(const MAIRGraph &Graph, Function &F,
                                            const DominatorTree &DT,
                                            const LoopInfo &LI) {
#ifndef NDEBUG
  // A full walk of the graph per function. The checks below cover what the
  // lowering itself relies on, so release compiles skip it, as they skip the
  // verification after the MAIR pipeline (MAOpt::optimize).
  if (!Graph.verify())
    return createStringError("cannot instantiate an invalid MAIRGraph");
#endif

  MAIRMaterializationPlan Plan;
  for (const ProgramPoint *Point : Graph.allProgramPoints()) {
    const ProgramPoint &PP = *Point;
    if (PP.empty())
      continue;

    const Instruction *Target = nullptr;
    if (PP.isEdgeSite()) {
      const BasicBlock *From = PP.getEdgeFrom();
      const BasicBlock *To = PP.getEdgeTo();
      if (!From || !To || From->getParent() != &F || To->getParent() != &F)
        return createStringError("edge site is outside the graph function");
      unsigned SuccNo = GetSuccessorNumber(From, To);
      if (!isCriticalEdge(From->getTerminator(), SuccNo,
                          /*AllowIdenticalEdges=*/true) ||
          !isPatchBLoopExit(*From, *To, LI))
        return createStringError(
            "unsupported edge site: expected a critical Patch B loop exit");
      Target = &PP.getAnchor();
    } else {
      const BasicBlock *BB = PP.getBasicBlock();
      const Instruction &Anchor = PP.getAnchor();
      if (!BB || BB->getParent() != &F || Anchor.getParent() != BB)
        return createStringError("anchored program point has a stale anchor");
      BasicBlock::const_iterator FirstInsertion = BB->getFirstInsertionPt();
      if (FirstInsertion == BB->end() ||
          (&Anchor != &*FirstInsertion &&
           !FirstInsertion->comesBefore(&Anchor)))
        return createStringError(
            "anchored program point has no legal insertion point");
      Target = &Anchor;
    }

    if (Error Err = validateGuard(PP, *Target))
      return std::move(Err);
    MaterializationUnit Unit{&PP, PP.getSite(), PP.getGuard(), {}};
    for (const Observation &Obs : PP) {
      if (Error Err = validateObservation(Obs, *Target, DT, LI))
        return std::move(Err);
      Unit.Observations.push_back(
          {&Obs, Obs.getKind(), Obs.getProperties(), Obs.getRegion()});
    }
    Plan.addUnit(std::move(Unit));
  }
  return Plan;
}

/// The backedge counters apply inserted, one per loop header and type. The
/// counter of header H is
///   %mair.count = phi [0, entering block], ..., [%mair.count.next, latch]
///   %mair.count.next = add %mair.count, 1
/// so at any point H dominates it holds the backedges taken in the most
/// recent run of the loop. It starts at 0 on every entry: a run of an inner
/// loop does not inherit the count of the previous one. It is as wide as the
/// expression asks, 64 bits from LPOC, and a plain add: it wraps only after
/// 2^64 iterations (docs/mair-loops.md, 数据相关的出口).
class BackedgeCounters {
  const DominatorTree &DT;
  DenseMap<std::pair<const BasicBlock *, Type *>, PHINode *> Counters;

public:
  explicit BackedgeCounters(const DominatorTree &DT) : DT(DT) {}

  Value *get(const BasicBlock &ConstHeader, Type &Ty) {
    PHINode *&Counter = Counters[{&ConstHeader, &Ty}];
    if (Counter)
      return Counter;
    BasicBlock &Header = const_cast<BasicBlock &>(ConstHeader);
    Counter = PHINode::Create(&Ty, pred_size(&Header), "mair.count");
    Counter->insertBefore(Header.getFirstNonPHIIt());
    auto *Next = BinaryOperator::CreateAdd(Counter, ConstantInt::get(&Ty, 1),
                                           "mair.count.next");
    Next->insertBefore(Header.getFirstInsertionPt());
    // A predecessor the header dominates comes around a backedge, any other
    // one enters the loop. DT is current: splits so far updated it.
    for (BasicBlock *Pred : predecessors(&Header))
      Counter->addIncoming(DT.dominates(&Header, Pred)
                               ? static_cast<Value *>(Next)
                               : ConstantInt::get(&Ty, 0),
                           Pred);
    return Counter;
  }
};

Value *lowerExpr(const MAIRScalarExpr &Expr, IRBuilder<> &Builder,
                 SmallDenseMap<const void *, Value *, 8> &Cache,
                 BackedgeCounters &Counters, unsigned &LoweredExpressions) {
  ++LoweredExpressions;
  const void *Key = Expr.getOpaqueNode();
  if (Value *Cached = Cache.lookup(Key))
    return Cached;

  // Lower the operands first and in order. As call arguments their order,
  // and with it the order of the emitted instructions, would be unspecified.
  SmallVector<Value *, 2> Ops;
  for (const MAIRScalarExpr &Operand : Expr.operands())
    Ops.push_back(
        lowerExpr(Operand, Builder, Cache, Counters, LoweredExpressions));

  using Kind = MAIRScalarExpr::Kind;
  Type *Ty = Expr.getType();
  Value *Result = nullptr;
  switch (Expr.getKind()) {
  case Kind::Constant:
    Result = ConstantInt::get(Ty, Expr.getConstant());
    break;
  case Kind::LLVMValue:
    Result = const_cast<Value *>(Expr.getLLVMValue());
    break;
  case Kind::BackedgeCount:
    Result = Counters.get(*Expr.getLoopHeader(), *Ty);
    break;
  case Kind::Add:
    // A pointer-typed add is a pointer plus a byte offset.
    Result = Ty->isPointerTy()
                 ? Builder.CreateGEP(Type::getInt8Ty(Builder.getContext()),
                                     Ops[0], Ops[1], "mair.expr.gep")
                 : Builder.CreateAdd(Ops[0], Ops[1], "mair.expr.add");
    break;
  case Kind::Mul:
    Result = Builder.CreateMul(Ops[0], Ops[1], "mair.expr.mul");
    break;
  case Kind::UDiv:
    Result = Builder.CreateUDiv(Ops[0], Ops[1], "mair.expr.udiv");
    break;
  case Kind::Truncate:
    Result = Builder.CreateTrunc(Ops[0], Ty, "mair.expr.trunc");
    break;
  case Kind::ZeroExtend:
    Result = Builder.CreateZExt(Ops[0], Ty, "mair.expr.zext");
    break;
  case Kind::SignExtend:
    Result = Builder.CreateSExt(Ops[0], Ty, "mair.expr.sext");
    break;
  case Kind::PtrToInt:
    Result = Builder.CreatePtrToInt(Ops[0], Ty, "mair.expr.ptrtoint");
    break;
  case Kind::SMin:
    Result = Builder.CreateBinaryIntrinsic(Intrinsic::smin, Ops[0], Ops[1], {},
                                           "mair.expr.smin");
    break;
  case Kind::UMin:
    Result = Builder.CreateBinaryIntrinsic(Intrinsic::umin, Ops[0], Ops[1], {},
                                           "mair.expr.umin");
    break;
  case Kind::SMax:
    Result = Builder.CreateBinaryIntrinsic(Intrinsic::smax, Ops[0], Ops[1], {},
                                           "mair.expr.smax");
    break;
  case Kind::UMax:
    Result = Builder.CreateBinaryIntrinsic(Intrinsic::umax, Ops[0], Ops[1], {},
                                           "mair.expr.umax");
    break;
  }
  Cache[Key] = Result;
  return Result;
}

Value *lowerAbstractValue(const AbstractValue &V, IRBuilder<> &Builder) {
  if (V.isConstant())
    return ConstantInt::get(Type::getInt64Ty(Builder.getContext()),
                            V.getConstant());
  return const_cast<Value *>(V.getSymbol());
}

Value *lowerContiguous(const AbstractAccess &Region, IRBuilder<> &Builder) {
  Value *Base = const_cast<Value *>(Region.getBase());
  const AbstractValue &Offset = Region.getOffset();
  if (Offset == 0)
    return Base;
  if (Offset.isSymbol() && Offset.getSymbol()->getType()->isPointerTy())
    return const_cast<Value *>(Offset.getSymbol());
  return Builder.CreateGEP(Type::getInt8Ty(Builder.getContext()), Base,
                           lowerAbstractValue(Offset, Builder),
                           "mair.observation.gep");
}

// A basic block has no internal control flow. If every provenance instruction
// is in the insertion block, that block's execution is exactly the guard, so
// the branch would be constant true and should not be created.
bool provenanceExecutesWithTarget(const AnyProvenanceExecutedGuard &Guard,
                                  const BasicBlock &Target) {
  ArrayRef<Instruction *> Provenance = Guard.getProvenance();
  if (Provenance.empty())
    return false;
  return llvm::all_of(Provenance, [&](const Instruction *I) {
    return I && I->getParent() == &Target;
  });
}

Value *materializeGuard(const AnyProvenanceExecutedGuard &Guard,
                        BasicBlock *Target, Function &F) {
  LLVMContext &Ctx = F.getContext();
  SSAUpdater Updater;
  Updater.Initialize(Type::getInt1Ty(Ctx), "mair.executed");
  SmallPtrSet<BasicBlock *, 8> Seen;
  BasicBlock *Reset = const_cast<BasicBlock *>(Guard.getResetBlock());
  if (Reset) {
    Updater.AddAvailableValue(Reset, ConstantInt::getFalse(Ctx));
    Seen.insert(Reset);
  }
  BasicBlock *Entry = &F.getEntryBlock();
  bool EntryHasProvenance = false;
  for (Instruction *I : Guard.getProvenance())
    if (I->getParent() == Entry)
      EntryHasProvenance = true;
    else if (Seen.insert(I->getParent()).second)
      Updater.AddAvailableValue(I->getParent(), ConstantInt::getTrue(Ctx));
  if (Reset != Entry)
    Updater.AddAvailableValue(Entry,
                              ConstantInt::getBool(Ctx, EntryHasProvenance));
  return Updater.GetValueInMiddleOfBlock(Target);
}

MaterializedObservation
lowerObservation(const PlannedObservation &Obs, IRBuilder<> &Builder,
                 SmallDenseMap<const void *, Value *, 8> &Cache,
                 BackedgeCounters &Counters, unsigned &LoweredExpressions) {
  MaterializedObservation Materialized;
  Materialized.Source = Obs.Source;
  Materialized.Kind = Obs.Kind;
  Materialized.Properties = Obs.Properties;
  if (const auto *Contiguous = std::get_if<AbstractAccess>(&Obs.Region)) {
    Materialized.Address = lowerContiguous(*Contiguous, Builder);
    Materialized.AccessSize =
        Contiguous->hasSizeExpr()
            ? lowerExpr(Contiguous->getSizeExpr(), Builder, Cache, Counters,
                        LoweredExpressions)
            : lowerAbstractValue(Contiguous->getSize(), Builder);
  } else if (const auto *Masked = std::get_if<MaskedRegion>(&Obs.Region)) {
    Materialized.Address = lowerContiguous(Masked->getBounds(), Builder);
    Materialized.AccessSize =
        lowerAbstractValue(Masked->getBounds().getSize(), Builder);
    Materialized.MaskElementSize = Masked->getElementSize();
    if (Masked->isConstantMask()) {
      SmallVector<Constant *, 8> Elements;
      for (unsigned Lane = 0; Lane < Masked->getNumLanes(); ++Lane)
        Elements.push_back(ConstantInt::getBool(
            Builder.getContext(), Masked->getConstantMask().test(Lane)));
      Materialized.Mask = ConstantVector::get(Elements);
    } else {
      Materialized.Mask = const_cast<Value *>(Masked->getDynamicMask());
    }
  } else {
    const PeriodicRegion &Periodic = std::get<PeriodicRegion>(Obs.Region);
    Materialized.Address = lowerExpr(Periodic.getStart(), Builder, Cache,
                                     Counters, LoweredExpressions);
    Materialized.Stride = lowerExpr(Periodic.getStride(), Builder, Cache,
                                    Counters, LoweredExpressions);
    Materialized.AccessSize = lowerExpr(Periodic.getAccessSize(), Builder,
                                        Cache, Counters, LoweredExpressions);
    Materialized.TripCount = lowerExpr(Periodic.getTripCount(), Builder, Cache,
                                       Counters, LoweredExpressions);
  }
  return Materialized;
}

} // namespace

Expected<MAIRInstantiationResult>
MAIRGraph::instantiate(FunctionAnalysisManager &FAM,
                       MAIRObservationBackend &Backend) {
  if (getParent())
    return createStringError("instantiate requires the root MAIRGraph");
  if (!isLive())
    return createStringError("graph already consumed");
  if (!MutableF)
    return createStringError(
        "instantiate requires a graph built from a mutable Function");
  Function &F = *MutableF;

  // 1. Preflight-validate the graph and build a read-only materialization
  // plan before any IR mutation, reusing the graph's borrowed DT/LI unless
  // CFG splits are required.
  std::optional<DominatorTree> OwnedDT;
  std::optional<LoopInfo> OwnedLI;
  if (!Analyses.DT || !Analyses.LI) {
    OwnedDT.emplace(F);
    OwnedLI.emplace(*OwnedDT);
  }
  const DominatorTree *ReadDT = OwnedDT ? &*OwnedDT : Analyses.DT;
  const LoopInfo *ReadLI = OwnedLI ? &*OwnedLI : Analyses.LI;
  Expected<MAIRMaterializationPlan> PlanOrErr =
      buildPlan(*this, F, *ReadDT, *ReadLI);
  if (!PlanOrErr)
    return PlanOrErr.takeError();
  MAIRMaterializationPlan Plan = std::move(*PlanOrErr);
  if (Error Err = Backend.prepare(Plan))
    return std::move(Err);

  // mem2reg promotes only the allocas of the entry block. Those there now
  // are the user's, which the pipeline has already promoted where it could.
  SmallPtrSet<const AllocaInst *, 8> UserAllocas;
  for (const Instruction &I : F.getEntryBlock())
    if (const auto *AI = dyn_cast<AllocaInst>(&I))
      UserAllocas.insert(AI);

  const bool NeedsCFGUpdate =
      llvm::any_of(Plan.units(), [](const MaterializationUnit &Unit) {
        if (Unit.Site.isEdge())
          return true;
        const auto *Guard =
            std::get_if<AnyProvenanceExecutedGuard>(&Unit.Guard);
        return Guard && !provenanceExecutesWithTarget(
                            *Guard, *Unit.Site.getBasicBlock());
      });
  std::optional<DomTreeUpdater> DTU;
  if (NeedsCFGUpdate) {
    if (!OwnedDT) {
      OwnedDT.emplace(F);
      OwnedLI.emplace(*OwnedDT);
      ReadDT = &*OwnedDT;
      ReadLI = &*OwnedLI;
    }
    DTU.emplace(*OwnedDT, DomTreeUpdater::UpdateStrategy::Eager);
  }

  // The cursor of each split edge is the terminator of its new exit block.
  SmallDenseMap<std::pair<const BasicBlock *, const BasicBlock *>,
                Instruction *, 8>
      EdgeCursors;
  SmallVector<PendingProgramPoint, 8> Pending;
  MAIRInstantiationResult Result;
  BackedgeCounters Counters(*ReadDT);

  // 2. Split critical loop-exit edges required by edge program points.
  for (const MaterializationUnit &Unit : Plan.units()) {
    if (!Unit.Site.isEdge())
      continue;
    const BasicBlock *From = Unit.Site.getEdgeFrom();
    const BasicBlock *To = Unit.Site.getEdgeTo();
    if (EdgeCursors.contains({From, To}))
      continue;
    unsigned SuccNo = GetSuccessorNumber(From, To);
    CriticalEdgeSplittingOptions Options(&*OwnedDT, &*OwnedLI);
    Options.setPreserveLCSSA().setMergeIdenticalEdges();
    BasicBlock *VirtualExit =
        SplitKnownCriticalEdge(const_cast<Instruction *>(From->getTerminator()),
                               SuccNo, Options, "mair.edge");
    if (!VirtualExit)
      report_fatal_error(
          "Patch C edge split failed after successful preflight");
    EdgeCursors[{From, To}] = VirtualExit->getTerminator();
    ++Result.SplitEdges;
    Result.CFGChanged = true;
  }

  // 3. Materialize execution guards and lower observation operands before the
  // first backend emit.
  for (const MaterializationUnit &Unit : Plan.units()) {
    Instruction *Cursor = nullptr;
    if (Unit.Site.isEdge()) {
      Cursor =
          EdgeCursors.lookup({Unit.Site.getEdgeFrom(), Unit.Site.getEdgeTo()});
      assert(Cursor && "preflight edge must have an apply cursor");
    } else {
      Cursor = const_cast<Instruction *>(&Unit.Site.getAnchor());
    }

    Instruction *InsertPt = Cursor;
    BasicBlock *Head = Cursor->getParent();
    const auto *Guard = std::get_if<AnyProvenanceExecutedGuard>(&Unit.Guard);
    bool IsGuarded = Guard && !provenanceExecutesWithTarget(*Guard, *Head);
    if (IsGuarded) {
      Value *Condition = materializeGuard(*Guard, Head, F);
      InsertPt = SplitBlockAndInsertIfThen(
          Condition, Cursor, /*Unreachable=*/false, nullptr, &*DTU, &*OwnedLI);
      // The split moves Cursor into the tail block. Earlier points pending at
      // Cursor emit at the head's new branch, ahead of this guard.
      for (PendingProgramPoint &Point : Pending)
        if (Point.Cursor == Cursor)
          Point.Cursor = Head->getTerminator();
      ++Result.GuardBranches;
      Result.CFGChanged = true;
    }

    IRBuilder<> Builder(InsertPt);
    SmallVector<MaterializedObservation, 4> Lowered;
    SmallDenseMap<const void *, Value *, 8> ExprCache;
    for (const PlannedObservation &Obs : Unit.Observations)
      Lowered.push_back(lowerObservation(Obs, Builder, ExprCache, Counters,
                                         Result.LoweredExpressions));

    Pending.push_back({&Unit, InsertPt, IsGuarded, std::move(Lowered)});
  }

  // 4. Emit backend checks at each prepared insertion cursor.
  for (const PendingProgramPoint &Point : Pending) {
    IRBuilder<> Builder(Point.Cursor);
    MaterializedProgramPoint PP{Point.Unit->Source, Point.Unit->Site.getKind(),
                                Point.Guarded, Point.Observations};
    Backend.emit(PP, Builder);
    ++Result.LoweredProgramPoints;
  }

  // 5. Tag lowered functions for tiered MAIRPostOptPass cleanup and consume
  // the graph.
  if (Result.LoweredProgramPoints) {
    bool NeedsMem2Reg = any_of(F.getEntryBlock(), [&](const Instruction &I) {
      const auto *AI = dyn_cast<AllocaInst>(&I);
      return AI && !UserAllocas.contains(AI) && isAllocaPromotable(AI);
    });
    StringRef PostOptMode;
    if (NeedsMem2Reg)
      PostOptMode = MAIRPostOptMem2Reg;
    else if (Result.LoweredExpressions && Result.CFGChanged)
      PostOptMode = "";
    else if (Result.LoweredExpressions)
      PostOptMode = MAIRPostOptInstCombine;
    else if (Result.CFGChanged)
      PostOptMode = MAIRPostOptCFG;
    else
      PostOptMode = MAIRPostOptNone;
    F.addFnAttr(MAIRPostOptAttr, PostOptMode);
  }

#ifndef NDEBUG
  // The IR verifier visits every instruction of the function. Release
  // compiles leave it to the pipeline, as clang does with
  // -disable-llvm-verifier.
  if (verifyFunction(F, &errs()))
    report_fatal_error("Patch C produced invalid LLVM IR");
#endif
  if (!Result.CFGChanged && Backend.preservesCFG()) {
    PreservedAnalyses PA;
    PA.preserveSet<CFGAnalyses>();
    FAM.invalidate(F, PA);
  } else {
    FAM.invalidate(F, PreservedAnalyses::none());
  }
  markConsumed();
  return Result;
}

namespace {

/// Why a sanitizer could not lower \p Obs through MAIR, for `-mair-stats`.
/// Only reasons visible on the observation itself are named.
std::optional<MAIRStatField> classifyNativeObservation(const Observation &Obs) {
  if (Obs.getInstructions().size() > 1)
    return MAIRStatField::Multi;
  if (!Obs.hasConcreteRange())
    return MAIRStatField::Symbolic;
  const Instruction *Source = Obs.getInstruction();
  if (isa_and_nonnull<LoadInst, StoreInst>(Source) &&
      getLoadStoreType(Source)->isVectorTy())
    return MAIRStatField::Vector;
  return std::nullopt;
}

} // namespace

Instruction *getFirstSource(const Observation &Obs, const DominatorTree &DT) {
  ArrayRef<Instruction *> Sources = Obs.getInstructions();
  assert(!Sources.empty() && "an observation has at least one source");
  Instruction *First = Sources.front();
  // Each replacement strictly dominates the one it replaces, so no source
  // strictly dominates the result, and a source that dominates all others
  // is found.
  for (Instruction *Source : Sources.drop_front())
    if (Source != First && DT.dominates(Source, First))
      First = Source;
  return First;
}

MAIRObservationSelection selectMaterializableObservations(
    const MAIRGraph &Graph,
    const SmallPtrSetImpl<const Instruction *> &ModeledSources,
    function_ref<bool(const Observation &)> CanInstrument) {
  const auto Points = Graph.allProgramPoints();
  MAIRStatScope Scope("select", /*Ordinal=*/0, Graph, NumSelectionInputs, [&] {
    uint64_t N = 0;
    for (const ProgramPoint *Point : Points)
      N += count_if(*Point,
                    [](const Observation &Obs) { return !Obs.isCallLike(); });
    return N;
  });

  // 1. Partition non-call observations into initial candidates and native
  // fallbacks.
  SmallVector<const Observation *, 32> Candidates;
  SmallPtrSet<const Instruction *, 32> NativeSources;
  for (const ProgramPoint *Point : Points) {
    for (const Observation &Obs : *Point) {
      if (Obs.isCallLike())
        continue;
      if (CanInstrument(Obs)) {
        Candidates.push_back(&Obs);
        continue;
      }
      MAIRStatScope::add(MAIRStatField::Native);
      if (std::optional<MAIRStatField> Reason = classifyNativeObservation(Obs))
        MAIRStatScope::add(*Reason);
      NativeSources.insert_range(Obs.getInstructions());
    }
  }
  // 2. Cascade fallback across candidates that share a source with a fallback
  // observation until fixed point.
  auto SharesNativeSource = [&](const Observation *Obs) {
    return any_of(Obs->getInstructions(), [&](const Instruction *I) {
      return NativeSources.contains(I);
    });
  };
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (const Observation *&Obs : Candidates) {
      if (!Obs || !SharesNativeSource(Obs))
        continue;
      MAIRStatScope::add(MAIRStatField::Native);
      MAIRStatScope::add(MAIRStatField::Shared);
      NativeSources.insert_range(Obs->getInstructions());
      Obs = nullptr;
      Changed = true;
    }
  }
  // 3. Finalize selected observations and the sources exclusively owned by
  // MAIR.
  MAIRObservationSelection Result;
  for (const Observation *Obs : Candidates)
    if (Obs)
      Result.Targets.insert(Obs);
  MAIRStatScope::add(MAIRStatField::Lowered, Result.Targets.size());
  MAIRStatScope::add(MAIRStatField::Fallback, NativeSources.size());
  Result.HandledSources.insert_range(ModeledSources);
  for (const Instruction *Source : NativeSources)
    Result.HandledSources.erase(Source);
  return Result;
}

} // namespace mair
