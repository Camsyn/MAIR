#include "MAIR/Transforms/LoopPeriodicObservationCombinePass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

#define DEBUG_TYPE "mair-loop-periodic-combine"

STATISTIC(NumAggregatedObservations,
          "Number of observations aggregated across loop iterations");
STATISTIC(NumInputObservations,
          "Number of observations entering loop periodic combination");
STATISTIC(NumRangeAggregates,
          "Number of loop observations aggregated into contiguous ranges");
STATISTIC(NumPeriodicAggregates,
          "Number of loop observations aggregated into periodic regions");

namespace mair {

namespace {

cl::opt<bool> ClMultiExitPeriodic(
    "mair-multi-exit-periodic", cl::Hidden, cl::init(false),
    cl::desc("Allow periodic loop summaries across multiple exits even when "
             "disabled by the target optimization config"));

std::optional<bool> MultiExitPeriodicOverride;

bool allowMultiExitPeriodic(const MAIRGraph &G) {
  if (MultiExitPeriodicOverride)
    return *MultiExitPeriodicOverride;
  if (ClMultiExitPeriodic.getNumOccurrences() > 0)
    return ClMultiExitPeriodic;
  return G.getOptimizationConfig().allowsMultiExitPeriodicSummary();
}

std::optional<uint64_t> matchStartOffset(const SCEV *Start,
                                         const Value *ExpectedBase) {
  if (const auto *Unknown = dyn_cast<SCEVUnknown>(Start))
    if (Unknown->getValue() == ExpectedBase)
      return 0;

  const auto *Add = dyn_cast<SCEVAddExpr>(Start);
  if (!Add)
    return std::nullopt;

  const Value *Base = nullptr;
  std::optional<uint64_t> Offset;
  for (const SCEV *Op : Add->operands()) {
    if (const auto *Unknown = dyn_cast<SCEVUnknown>(Op)) {
      if (Base || Unknown->getValue() != ExpectedBase)
        return std::nullopt;
      Base = Unknown->getValue();
      continue;
    }

    const auto *Const = dyn_cast<SCEVConstant>(Op);
    if (!Const || Offset || Const->getAPInt().isNegative() ||
        Const->getAPInt().getActiveBits() > 64)
      return std::nullopt;
    Offset = Const->getAPInt().getZExtValue();
  }

  if (Base == ExpectedBase)
    return Offset.value_or(0);
  return std::nullopt;
}

/// Whether \p V computes \p Expr and an observation at \p Site may use it.
bool canReuseValue(const SCEV *Expr, const Value *V, ScalarEvolution &SE,
                   const MAIRLoopInfo &Loops, const ProgramPointSite &Site,
                   const Instruction *Dereference = nullptr) {
  if (!V || !SE.isSCEVable(V->getType()) || V->getType() != Expr->getType() ||
      !Loops.isValueAvailableAt(*V, Site) ||
      SE.getSCEV(const_cast<Value *>(V)) != Expr)
    return false;
  if (const auto *Insn = dyn_cast<Instruction>(V)) {
    SmallVector<Instruction *, 4> DropPoisonGeneratingInsts;
    return SE.canReuseInstruction(Expr, const_cast<Instruction *>(Insn),
                                  DropPoisonGeneratingInsts) &&
           (DropPoisonGeneratingInsts.empty() ||
            (Dereference && Loops.isValueAvailableAt(*Dereference, Site)));
  }
  return true;
}

const Value *findValueForSCEV(const SCEV *Expr, const Observation &Obs,
                              ScalarEvolution &SE, const MAIRLoopInfo &Loops,
                              const ProgramPointSite &Site) {
  if (!Expr)
    return nullptr;
  auto Matches = [&](const Value *V) {
    return canReuseValue(Expr, V, SE, Loops, Site);
  };
  if (const auto *Unknown = dyn_cast<SCEVUnknown>(Expr))
    return Matches(Unknown->getValue()) ? Unknown->getValue() : nullptr;

  for (Instruction *I : Obs.getInstructions()) {
    const Value *Cur = I ? llvm::getLoadStorePointerOperand(I) : nullptr;
    for (unsigned Hop = 0; Cur && Hop < 8; ++Hop) {
      if (const auto *GEP = dyn_cast<GEPOperator>(Cur)) {
        const Value *PtrOp = GEP->getPointerOperand();
        if (canReuseValue(Expr, PtrOp, SE, Loops, Site, I))
          return PtrOp;
        if (Matches(Cur))
          return Cur;
        Cur = PtrOp;
        continue;
      }
      if (Matches(Cur))
        return Cur;
      break;
    }
  }
  const Function *F = Site.getAnchor().getFunction();
  if (!F)
    return nullptr;
  for (const Argument &Arg : F->args())
    if (Matches(&Arg))
      return &Arg;
  if (const auto *AddRec = dyn_cast<SCEVAddRecExpr>(Expr)) {
    for (const PHINode &PN : AddRec->getLoop()->getHeader()->phis())
      if (Matches(&PN))
        return &PN;
  }
  const BasicBlock *SiteBB = Site.getAnchor().getParent();
  const DominatorTree *DT = Loops.getDominatorTree();
  if (!DT || !SiteBB)
    return nullptr;
  // Walk only the idom chain of SiteBB (rather than all blocks in F), checking
  // type-matching instructions within a bounded SCEV query budget.
  unsigned Probes = 0;
  for (const DomTreeNode *N = DT->getNode(SiteBB); N; N = N->getIDom()) {
    for (const Instruction &Insn : *N->getBlock()) {
      if (Insn.getType() != Expr->getType())
        continue;
      if (++Probes > 64)
        return nullptr;
      if (Matches(&Insn))
        return &Insn;
    }
  }
  return nullptr;
}

// The inner AddRec start is often an outer induction, not base+constant.
// Keep that induction as the byte offset of the widened range so the parent
// loop can fold the next AddRec.
std::optional<AbstractValue>
representStartOffset(const SCEV *Start, const Value *ExpectedBase,
                     const Observation &Obs, ScalarEvolution &SE,
                     const MAIRLoopInfo &Loops, const ProgramPointSite &Site) {
  if (std::optional<uint64_t> Offset = matchStartOffset(Start, ExpectedBase))
    return AbstractValue::constant(*Offset);
  const Value *StartPtr = findValueForSCEV(Start, Obs, SE, Loops, Site);
  if (!StartPtr || !StartPtr->getType()->isPointerTy() || !ExpectedBase)
    return std::nullopt;

  AbstractAccess StartAccess = AbstractAccess::fromPointerAndSize(
      *StartPtr, AbstractValue(), Site.getAnchor().getDataLayout());
  if (StartAccess.getBase() == ExpectedBase &&
      Loops.isValueAvailableAt(StartAccess.getOffset(), Site))
    return StartAccess.getOffset();
  return std::nullopt;
}

class SCEVExprConverter {
  MAIRGraph &Graph;
  const MAIRLoopInfo &Loops;
  const ProgramPointSite &Site;
  // The loop whose exit Site is, if its trip count counts the backedges with
  // a counter of its own (MAIRLoopInfo::getExitValueExecutionCountSCEV). A
  // recurrence {Start,+,Step} of it has the value of the last iteration
  // there, Start + Step * backedges, backedges being its BackedgeCount.
  // Without such a count recurrences are not converted: the counter is
  // inserted only for loops no induction variable counts.
  const Loop *Counted;

  bool canConvertExitValue(const SCEVAddRecExpr &AddRec) const {
    if (!Counted || AddRec.getLoop() != Counted || !AddRec.isAffine() ||
        !AddRec.getType()->isIntegerTy())
      return false;
    return canConvert(AddRec.getStart()) && canConvert(AddRec.getOperand(1));
  }

  MAIRScalarExpr convertExitValue(const SCEVAddRecExpr &AddRec) {
    auto &Ty = *cast<llvm::IntegerType>(AddRec.getType());
    auto &CountTy = *Type::getInt64Ty(Ty.getContext());
    MAIRScalarExpr Count =
        Graph.createBackedgeCountExpr(*Counted->getHeader(), CountTy);
    // The count is below 2^64, so extending it loses nothing.
    if (Ty.getBitWidth() > CountTy.getBitWidth())
      Count =
          Graph.createUnaryExpr(MAIRScalarExpr::Kind::ZeroExtend, Ty, Count);
    else if (Ty.getBitWidth() < CountTy.getBitWidth())
      Count = Graph.createUnaryExpr(MAIRScalarExpr::Kind::Truncate, Ty, Count);
    const SCEV *Start = AddRec.getStart();
    const SCEV *Step = AddRec.getOperand(1);
    if (!Step->isOne())
      Count = Graph.createBinaryExpr(MAIRScalarExpr::Kind::Mul, Ty,
                                     convert(Step), Count);
    if (Start->isZero())
      return Count;
    return Graph.createBinaryExpr(MAIRScalarExpr::Kind::Add, Ty, convert(Start),
                                  Count);
  }

  bool canConvertNAry(const SCEVNAryExpr &Expr, bool IsAdd) const {
    if (Expr.getNumOperands() < 2)
      return false;
    for (const SCEV *Operand : Expr.operands())
      if (!canConvert(Operand))
        return false;

    Type *ResultType = Expr.getType();
    if (IsAdd && ResultType->isPointerTy()) {
      unsigned PointerOperands = 0;
      Type *IntegerType = nullptr;
      for (const SCEV *Operand : Expr.operands()) {
        Type *OperandType = Operand->getType();
        if (OperandType->isPointerTy()) {
          if (OperandType != ResultType)
            return false;
          ++PointerOperands;
          continue;
        }
        if (!OperandType->isIntegerTy() ||
            (IntegerType && IntegerType != OperandType))
          return false;
        IntegerType = OperandType;
      }
      return PointerOperands == 1 && IntegerType;
    }

    if (!ResultType->isIntegerTy())
      return false;
    return llvm::all_of(Expr.operands(), [&](const SCEV *Operand) {
      return Operand->getType() == ResultType;
    });
  }

  MAIRScalarExpr convertNAry(const SCEVNAryExpr &Expr,
                             MAIRScalarExpr::Kind Kind) {
    auto It = Expr.operands().begin();
    MAIRScalarExpr Result = convert(*It++);
    for (; It != Expr.operands().end(); ++It)
      Result =
          Graph.createBinaryExpr(Kind, *Expr.getType(), Result, convert(*It));
    return Result;
  }

  MAIRScalarExpr convertAdd(const SCEVAddExpr &Add) {
    if (!Add.getType()->isPointerTy())
      return convertNAry(Add, MAIRScalarExpr::Kind::Add);

    const SCEV *PointerOperand = nullptr;
    SmallVector<const SCEV *, 4> IntegerOperands;
    for (const SCEV *Operand : Add.operands()) {
      if (Operand->getType()->isPointerTy())
        PointerOperand = Operand;
      else
        IntegerOperands.push_back(Operand);
    }

    MAIRScalarExpr Offset = convert(IntegerOperands.front());
    Type *OffsetType = IntegerOperands.front()->getType();
    for (const SCEV *Operand : ArrayRef(IntegerOperands).drop_front())
      Offset = Graph.createBinaryExpr(MAIRScalarExpr::Kind::Add, *OffsetType,
                                      Offset, convert(Operand));
    return Graph.createBinaryExpr(MAIRScalarExpr::Kind::Add, *Add.getType(),
                                  convert(PointerOperand), Offset);
  }

public:
  SCEVExprConverter(MAIRGraph &G, const MAIRLoopInfo &L,
                    const ProgramPointSite &S, const Loop *Counted = nullptr)
      : Graph(G), Loops(L), Site(S), Counted(Counted) {}

  bool canConvert(const SCEV *Expr) const {
    if (!Expr || isa<SCEVCouldNotCompute>(Expr))
      return false;
    if (const auto *Constant = dyn_cast<SCEVConstant>(Expr))
      return Constant->getType()->isIntegerTy();
    if (const auto *Unknown = dyn_cast<SCEVUnknown>(Expr)) {
      const Value *V = Unknown->getValue();
      return V &&
             (V->getType()->isIntegerTy() || V->getType()->isPointerTy()) &&
             Loops.isValueAvailableAt(*V, Site);
    }
    if (const auto *Cast = dyn_cast<SCEVIntegralCastExpr>(Expr)) {
      Type *SourceType = Cast->getOperand()->getType();
      Type *ResultType = Cast->getType();
      if (!SourceType->isIntegerTy() || !ResultType->isIntegerTy() ||
          !canConvert(Cast->getOperand()))
        return false;
      unsigned SourceWidth = cast<llvm::IntegerType>(SourceType)->getBitWidth();
      unsigned ResultWidth = cast<llvm::IntegerType>(ResultType)->getBitWidth();
      if (isa<SCEVTruncateExpr>(Cast))
        return ResultWidth < SourceWidth;
      return ResultWidth > SourceWidth;
    }
    if (const auto *Cast = dyn_cast<SCEVPtrToIntExpr>(Expr))
      return Cast->getOperand()->getType()->isPointerTy() &&
             canConvert(Cast->getOperand());
    if (const auto *Add = dyn_cast<SCEVAddExpr>(Expr))
      return canConvertNAry(*Add, true);
    if (const auto *Mul = dyn_cast<SCEVMulExpr>(Expr))
      return canConvertNAry(*Mul, false);
    if (const auto *MinMax = dyn_cast<SCEVMinMaxExpr>(Expr))
      return canConvertNAry(*MinMax, false);
    if (const auto *SeqMin = dyn_cast<SCEVSequentialUMinExpr>(Expr)) {
      if (!canConvertNAry(*SeqMin, false))
        return false;
      AssumptionCache *AC =
          Loops.isAvailable() ? &Loops.getAssumptionCache() : nullptr;
      const DominatorTree *DT = Loops.getDominatorTree();
      auto IsNonPoison = [&](auto &Self, const SCEV *S) -> bool {
        if (isa<SCEVConstant>(S))
          return true;
        if (const auto *U = dyn_cast<SCEVUnknown>(S))
          return isGuaranteedNotToBeUndefOrPoison(U->getValue(), AC,
                                                  &Site.getAnchor(), DT);
        if (const auto *Cast = dyn_cast<SCEVIntegralCastExpr>(S))
          return Self(Self, Cast->getOperand());
        if (isa<SCEVAddExpr, SCEVMulExpr, SCEVMinMaxExpr,
                SCEVSequentialUMinExpr>(S))
          return llvm::all_of(S->operands(),
                              [&](const SCEV *Op) { return Self(Self, Op); });
        return false;
      };
      return llvm::all_of(SeqMin->operands().drop_front(), [&](const SCEV *Op) {
        return IsNonPoison(IsNonPoison, Op);
      });
    }
    if (const auto *AddRec = dyn_cast<SCEVAddRecExpr>(Expr))
      return canConvertExitValue(*AddRec);
    if (const auto *UDiv = dyn_cast<SCEVUDivExpr>(Expr)) {
      Type *ResultType = UDiv->getType();
      if (!ResultType->isIntegerTy() ||
          UDiv->getLHS()->getType() != ResultType ||
          UDiv->getRHS()->getType() != ResultType ||
          !canConvert(UDiv->getLHS()) || !canConvert(UDiv->getRHS()))
        return false;
      ScalarEvolution &SE = Loops.getSE();
      if (SE.isKnownNonZero(UDiv->getRHS()))
        return true;
      const auto *UnknownRHS = dyn_cast<SCEVUnknown>(UDiv->getRHS());
      const DominatorTree *DT = Loops.getDominatorTree();
      if (!UnknownRHS || !DT)
        return false;
      const Value *Divisor = UnknownRHS->getValue();
      const Instruction &Anchor = Site.getAnchor();
      for (const User *Usr : Divisor->users()) {
        const auto *BO = dyn_cast<BinaryOperator>(Usr);
        if (!BO || BO->getOperand(1) != Divisor)
          continue;
        if ((BO->getOpcode() == Instruction::UDiv ||
             BO->getOpcode() == Instruction::SDiv ||
             BO->getOpcode() == Instruction::URem ||
             BO->getOpcode() == Instruction::SRem) &&
            DT->dominates(BO, &Anchor))
          return true;
      }
      return false;
    }
    return false;
  }

  MAIRScalarExpr convert(const SCEV *Expr) {
    assert(canConvert(Expr) &&
           "unsupported SCEV must be rejected in preflight");
    if (const auto *Constant = dyn_cast<SCEVConstant>(Expr))
      return Graph.createConstantExpr(*Constant->getType(),
                                      Constant->getAPInt());
    if (const auto *Unknown = dyn_cast<SCEVUnknown>(Expr))
      return Graph.createValueExpr(*Unknown->getValue());
    if (const auto *Cast = dyn_cast<SCEVIntegralCastExpr>(Expr)) {
      MAIRScalarExpr::Kind Kind = MAIRScalarExpr::Kind::SignExtend;
      if (isa<SCEVTruncateExpr>(Cast))
        Kind = MAIRScalarExpr::Kind::Truncate;
      else if (isa<SCEVZeroExtendExpr>(Cast))
        Kind = MAIRScalarExpr::Kind::ZeroExtend;
      return Graph.createUnaryExpr(Kind, *Cast->getType(),
                                   convert(Cast->getOperand()));
    }
    if (const auto *Cast = dyn_cast<SCEVPtrToIntExpr>(Expr))
      return Graph.createUnaryExpr(MAIRScalarExpr::Kind::PtrToInt,
                                   *Cast->getType(),
                                   convert(Cast->getOperand()));
    if (const auto *Add = dyn_cast<SCEVAddExpr>(Expr))
      return convertAdd(*Add);
    if (const auto *Mul = dyn_cast<SCEVMulExpr>(Expr))
      return convertNAry(*Mul, MAIRScalarExpr::Kind::Mul);
    if (const auto *UDiv = dyn_cast<SCEVUDivExpr>(Expr))
      return Graph.createBinaryExpr(MAIRScalarExpr::Kind::UDiv,
                                    *UDiv->getType(), convert(UDiv->getLHS()),
                                    convert(UDiv->getRHS()));
    if (const auto *AddRec = dyn_cast<SCEVAddRecExpr>(Expr))
      return convertExitValue(*AddRec);
    if (const auto *SeqMin = dyn_cast<SCEVSequentialUMinExpr>(Expr))
      return convertNAry(*SeqMin, MAIRScalarExpr::Kind::UMin);
    if (const auto *MinMax = dyn_cast<SCEVMinMaxExpr>(Expr)) {
      MAIRScalarExpr::Kind Kind = MAIRScalarExpr::Kind::SMin;
      if (isa<SCEVUMinExpr>(MinMax))
        Kind = MAIRScalarExpr::Kind::UMin;
      else if (isa<SCEVSMaxExpr>(MinMax))
        Kind = MAIRScalarExpr::Kind::SMax;
      else if (isa<SCEVUMaxExpr>(MinMax))
        Kind = MAIRScalarExpr::Kind::UMax;
      return convertNAry(*MinMax, Kind);
    }
    llvm_unreachable("unsupported SCEV passed conversion preflight");
  }
};

/// The product of the unsigned \p Factors in an integer type wide enough that
/// it cannot wrap, or null if there is none. A constant factor counts with
/// its active bits only, so that a count times a small access size stays as
/// narrow as it can.
const SCEV *getUnsignedProduct(ScalarEvolution &SE,
                               ArrayRef<const SCEV *> Factors) {
  unsigned ScratchBits = 0;
  for (const SCEV *Factor : Factors) {
    if (!Factor->getType()->isIntegerTy())
      return nullptr;
    ScratchBits += Factor->getType()->getIntegerBitWidth();
  }
  APInt Max(ScratchBits, 1);
  unsigned Bits = 0;
  for (const SCEV *Factor : Factors) {
    Max *= SE.getUnsignedRangeMax(Factor).zext(ScratchBits);
    if (const auto *Constant = dyn_cast<SCEVConstant>(Factor))
      Bits = std::max(Bits, Constant->getAPInt().getActiveBits());
    else
      Bits = std::max(Bits, Factor->getType()->getIntegerBitWidth());
  }
  Bits = std::max({Bits, Max.getActiveBits(), 1u});
  if (Bits > IntegerType::MAX_INT_BITS)
    return nullptr;
  Type *ProductTy = IntegerType::get(SE.getContext(), Bits);
  SmallVector<const SCEV *, 3> Operands;
  for (const SCEV *Factor : Factors) {
    if (const auto *Constant = dyn_cast<SCEVConstant>(Factor))
      Operands.push_back(
          SE.getConstant(Constant->getAPInt().zextOrTrunc(Bits)));
    else
      Operands.push_back(SE.getNoopOrZeroExtend(Factor, ProductTy));
  }
  return SE.getMulExpr(Operands);
}

/// The start of a periodic region as a MAIR expression. A start that moves
/// with an outer loop is a recurrence, which has none. An IR value that
/// computes it does, or a pointer the access is based on (the pointer
/// operand of its GEP) plus a distance that has one.
std::optional<MAIRScalarExpr>
representPeriodicStart(const SCEV *Start, const Observation &Obs,
                       SCEVExprConverter &Converter, MAIRGraph &ExprGraph,
                       ScalarEvolution &SE, const MAIRLoopInfo &Loops,
                       const ProgramPointSite &Site) {
  if (Converter.canConvert(Start))
    return Converter.convert(Start);
  if (const Value *StartValue = findValueForSCEV(Start, Obs, SE, Loops, Site))
    return ExprGraph.createValueExpr(*StartValue);
  Type *OffsetTy = SE.getEffectiveSCEVType(Start->getType());
  for (Instruction *I : Obs.getInstructions()) {
    const auto *GEP = dyn_cast_or_null<GEPOperator>(
        I ? llvm::getLoadStorePointerOperand(I) : nullptr);
    if (!GEP)
      continue;
    const Value *Candidate = GEP->getPointerOperand();
    if (Candidate->getType() != Start->getType())
      continue;
    const SCEV *CandidateSCEV = SE.getSCEV(const_cast<Value *>(Candidate));
    if (!canReuseValue(CandidateSCEV, Candidate, SE, Loops, Site))
      continue;
    // Pointers into different objects have no distance.
    const SCEV *Distance = SE.getMinusSCEV(Start, CandidateSCEV);
    if (isa<SCEVCouldNotCompute>(Distance) || Distance->getType() != OffsetTy ||
        !Converter.canConvert(Distance))
      continue;
    return ExprGraph.createBinaryExpr(
        MAIRScalarExpr::Kind::Add, *Start->getType(),
        ExprGraph.createValueExpr(*Candidate), Converter.convert(Distance));
  }
  return std::nullopt;
}

void addOrMergeObservation(ProgramPoint &Target, const Observation &Obs,
                           const MemoryRegion &Region,
                           bool MergeEquivalentObservations) {
  Observation NewObservation(Obs.getInstructions(), Region, Obs.getKind(),
                             Obs.getProperties());
  Target.getParent()->getOptimizationConfig().initializeObservation(
      NewObservation);
  if (MergeEquivalentObservations && NewObservation.isMergeable()) {
    const auto *NewContig = std::get_if<AbstractAccess>(&Region);
    for (Observation &Existing : Target) {
      if (&Existing.getMemoryObject() != &Obs.getMemoryObject() ||
          !Existing.isMergeable())
        continue;
      const AbstractAccess *ExistContig = Existing.getContiguousRegion();
      const bool SameBounds =
          Existing.getRegion() == Region ||
          (NewContig && ExistContig &&
           ExistContig->hasSameExpressionBounds(*NewContig));
      if (SameBounds && Existing.mergeWith(NewObservation))
        return;
    }
  }
  Target.addObservation(NewObservation);
}

std::optional<AbstractAccess>
buildContiguousAggregate(MAIRGraph &ExprGraph, const Observation &Obs,
                         const SCEVAddRecExpr &Recurrence,
                         const SCEV *ExecutionCount, uint64_t AccessSize,
                         ScalarEvolution &SE, const MAIRLoopInfo &Loops,
                         const ProgramPointSite &Site, const Loop *Counted) {
  const auto *Step = dyn_cast<SCEVConstant>(Recurrence.getStepRecurrence(SE));
  const AbstractAccess *Location = Obs.getContiguousRegion();
  if (!Step || !Location)
    return std::nullopt;

  const APInt &StepValue = Step->getAPInt();
  APInt AbsoluteStep = StepValue.abs();
  if (StepValue.isZero() || AbsoluteStep.getActiveBits() > 64 ||
      AbsoluteStep.getZExtValue() != AccessSize)
    return std::nullopt;

  const auto *Count = dyn_cast<SCEVConstant>(ExecutionCount);
  // Bytes covered by all trips when the trip count is a constant.
  uint64_t RangeSize = 0;
  if (Count) {
    const APInt &CountValue = Count->getAPInt();
    if (CountValue.isNegative() || CountValue.getActiveBits() > 64 ||
        CountValue.isZero())
      return std::nullopt;
    std::optional<uint64_t> Size =
        checkedMulUnsigned(CountValue.getZExtValue(), AccessSize);
    if (!Size)
      return std::nullopt;
    RangeSize = *Size;
  } else if (StepValue.isNegative()) {
    return std::nullopt;
  }

  std::optional<AbstractValue> StartOffset = representStartOffset(
      Recurrence.getStart(), Location->getBase(), Obs, SE, Loops, Site);
  if (!StartOffset)
    return std::nullopt;

  // Every trip starts at an address Location's alignment holds for, and the
  // range starts at the first trip upward and at the last one downward.
  const Align TripAlign = Location->getAlign();
  if (Count) {
    if (StepValue.isNegative()) {
      if (!StartOffset->isConstant())
        return std::nullopt;
      uint64_t RangeOffset = StartOffset->getConstant();
      // The last trip starts one access short of the whole range below
      // the first.
      uint64_t Distance = RangeSize - AccessSize;
      if (RangeOffset < Distance)
        return std::nullopt;
      StartOffset = AbstractValue::constant(RangeOffset - Distance);
    }
    return AbstractAccess(Location->getBase(), *StartOffset,
                          AbstractValue::constant(RangeSize), TripAlign);
  }
  const SCEV *SizeSCEV = getUnsignedProduct(
      SE, {ExecutionCount,
           SE.getConstant(Type::getInt64Ty(SE.getContext()), AccessSize)});
  SCEVExprConverter Converter(ExprGraph, Loops, Site, Counted);
  if (!SizeSCEV || !Converter.canConvert(SizeSCEV))
    return std::nullopt;
  MAIRScalarExpr SizeExpr = Converter.convert(SizeSCEV);

  AbstractAccess Range(Location->getBase(), *StartOffset, AbstractValue(),
                       TripAlign);
  Range.setSizeExpr(SizeExpr);
  return Range;
}

/// The range of all trips of \p Recurrence when trip i covers \p TripBytes
/// bytes from Recurrence(i) and \p Recurrence steps by exactly that many: the
/// trips abut, so their union is [Recurrence(0), + Count * TripBytes). Each
/// factor of \p TotalFactors is an unsigned count, their product the size.
/// The range starts where the first trip does, which \p TripAlign holds for.
std::optional<AbstractAccess>
buildAbuttingRange(MAIRGraph &ExprGraph, const Observation &Obs,
                   const Value &Base, const SCEVAddRecExpr &Recurrence,
                   const SCEV *TripBytes, ArrayRef<const SCEV *> TotalFactors,
                   Align TripAlign, ScalarEvolution &SE,
                   const MAIRLoopInfo &Loops, const ProgramPointSite &Site,
                   const Loop *Counted) {
  // Addresses wrap modulo the index width, so trip i + 1 starts where trip i
  // ends exactly when the step and the trip size agree in that width.
  const SCEV *Step = Recurrence.getStepRecurrence(SE);
  if (!TripBytes || !TripBytes->getType()->isIntegerTy() ||
      !Step->getType()->isIntegerTy() ||
      SE.getTruncateOrZeroExtend(TripBytes, Step->getType()) != Step)
    return std::nullopt;
  std::optional<AbstractValue> StartOffset =
      representStartOffset(Recurrence.getStart(), &Base, Obs, SE, Loops, Site);
  const SCEV *Total = getUnsignedProduct(SE, TotalFactors);
  if (!StartOffset || !Total || Total->isZero())
    return std::nullopt;
  if (const auto *Constant = dyn_cast<SCEVConstant>(Total))
    if (Constant->getAPInt().getActiveBits() <= 64)
      return AbstractAccess(
          &Base, *StartOffset,
          AbstractValue::constant(Constant->getAPInt().getZExtValue()),
          TripAlign);
  SCEVExprConverter Converter(ExprGraph, Loops, Site, Counted);
  if (!Converter.canConvert(Total))
    return std::nullopt;
  AbstractAccess Range(&Base, *StartOffset, AbstractValue(), TripAlign);
  Range.setSizeExpr(Converter.convert(Total));
  return Range;
}

/// A range an inner loop summarized whose size S is an expression, such as
/// the row [A + 4ni, + 4n) of A[i][k] over k. If the parent loop advances its
/// start by S, the rows abut: [A, + Count * S).
std::optional<AbstractAccess>
buildNestedRangeAggregate(MAIRGraph &ExprGraph, const Observation &Obs,
                          const SCEVAddRecExpr &Recurrence,
                          const SCEV *ExecutionCount, ScalarEvolution &SE,
                          const MAIRLoopInfo &Loops,
                          const ProgramPointSite &Site, const Loop *Counted) {
  const AbstractAccess &Location = *Obs.getContiguousRegion();
  const SCEV *Size = getSCEVOf(Location.getSizeExpr(), SE);
  if (!Size || !SE.isLoopInvariant(Size, Recurrence.getLoop()))
    return std::nullopt;
  return buildAbuttingRange(ExprGraph, Obs, *Location.getBase(), Recurrence,
                            Size, {ExecutionCount, Size}, Location.getAlign(),
                            SE, Loops, Site, Counted);
}

/// A periodic region an inner loop summarized: T trips of access size a,
/// stride S, starting at s(j), such as the column of B[k][j] over k. If the
/// parent loop advances s(j) by a and its Count iterations cover a stride,
/// Count * a == S, then for each trip k the iterations j fill
/// [s(0) + k * S, + S), and the trips abut: [s(0), + T * Count * a).
std::optional<AbstractAccess> buildNestedPeriodicAggregate(
    MAIRGraph &ExprGraph, const Observation &Obs,
    const PeriodicRegion &Periodic, const SCEVAddRecExpr &Recurrence,
    const SCEV *ExecutionCount, ScalarEvolution &SE, const MAIRLoopInfo &Loops,
    const ProgramPointSite &Site, const Loop *Counted) {
  const Loop *L = Recurrence.getLoop();
  const SCEV *Stride = getSCEVOf(Periodic.getStride(), SE);
  const SCEV *Size = getSCEVOf(Periodic.getAccessSize(), SE);
  const SCEV *Trips = getSCEVOf(Periodic.getTripCount(), SE);
  Type *StepTy = Recurrence.getStepRecurrence(SE)->getType();
  if (!Stride || !Size || !Trips || !Stride->getType()->isIntegerTy() ||
      !Size->getType()->isIntegerTy() || !StepTy->isIntegerTy() ||
      !SE.isLoopInvariant(Stride, L) || !SE.isLoopInvariant(Size, L) ||
      !SE.isLoopInvariant(Trips, L))
    return std::nullopt;
  const SCEV *Run =
      SE.getMulExpr(SE.getTruncateOrZeroExtend(ExecutionCount, StepTy),
                    SE.getTruncateOrZeroExtend(Size, StepTy));
  if (Run != SE.getTruncateOrSignExtend(Stride, StepTy))
    return std::nullopt;
  return buildAbuttingRange(ExprGraph, Obs, *Periodic.getBase(), Recurrence,
                            Size, {Trips, ExecutionCount, Size},
                            Periodic.getAlign(), SE, Loops, Site, Counted);
}

/// An address Base + Scale * ext(Index), Index an affine recurrence of the
/// loop in an integer narrower than the address and extended to it, such as
/// a[(unsigned char)i]. SCEV keeps the extension outside the recurrence when
/// it cannot prove that the index does not wrap, so the address is no
/// recurrence of the loop (docs/mair-loops.md, 窄下标回环访问).
struct NarrowIndex {
  // Both invariant in the loop; Scale has the type of the address index.
  const SCEV *Base = nullptr;
  const SCEV *Scale = nullptr;
  const SCEVAddRecExpr *Index = nullptr;
  bool IsSigned = false;
};

std::optional<NarrowIndex> matchNarrowIndex(const SCEV *Address, const Loop &L,
                                            ScalarEvolution &SE) {
  const auto *Add = dyn_cast_or_null<SCEVAddExpr>(Address);
  if (!Add || !Add->getType()->isPointerTy())
    return std::nullopt;
  auto SplitInvariantOperands =
      [&](ArrayRef<const SCEV *> Operands,
          SmallVectorImpl<const SCEV *> &Invariant) -> const SCEV * {
    const SCEV *Variant = nullptr;
    for (const SCEV *Operand : Operands) {
      if (SE.isLoopInvariant(Operand, &L)) {
        Invariant.push_back(Operand);
        continue;
      }
      if (Variant)
        return nullptr;
      Variant = Operand;
    }
    return Variant;
  };
  SmallVector<const SCEV *, 4> Invariant;
  const SCEV *Term = SplitInvariantOperands(Add->operands(), Invariant);
  if (!Term || !Term->getType()->isIntegerTy())
    return std::nullopt;
  // Term is ext(Index) or a product of it and invariant factors.
  const SCEV *Scale = SE.getOne(Term->getType());
  const SCEV *Extended = Term;
  if (const auto *Mul = dyn_cast<SCEVMulExpr>(Term)) {
    SmallVector<const SCEV *, 4> Factors;
    Extended = SplitInvariantOperands(Mul->operands(), Factors);
    if (!Extended || Factors.empty())
      return std::nullopt;
    Scale = SE.getMulExpr(Factors);
  }
  const auto *Ext = dyn_cast<SCEVIntegralCastExpr>(Extended);
  if (!Ext || isa<SCEVTruncateExpr>(Ext))
    return std::nullopt;
  const auto *Index = dyn_cast<SCEVAddRecExpr>(Ext->getOperand());
  if (!Index || !Index->isAffine() || Index->getLoop() != &L)
    return std::nullopt;
  return NarrowIndex{SE.getAddExpr(Invariant), Scale, Index,
                     isa<SCEVSignExtendExpr>(Ext)};
}

/// Whether the sign of \p Scale is known and |Scale| * (2^w - 1) stays below
/// 2^(N - 1), N the width of the address index. Every offset Scale * j,
/// 0 <= j < 2^w, is then a true integer of that sign, so the trips of the
/// region go one way without wrapping around the address space, as the users
/// of periodic regions assume (ASan's hull, LocationMerge, the parent loop).
/// The addresses themselves would agree modulo 2^N either way.
bool isScaleBounded(const SCEV *Scale, unsigned IndexBits,
                    ScalarEvolution &SE) {
  unsigned AddressBits = Scale->getType()->getIntegerBitWidth();
  APInt Magnitude;
  if (const auto *Constant = dyn_cast<SCEVConstant>(Scale))
    Magnitude = Constant->getAPInt().abs();
  else if (SE.isKnownNonNegative(Scale))
    Magnitude = SE.getUnsignedRangeMax(Scale);
  else if (SE.isKnownNegative(Scale))
    Magnitude = SE.getSignedRangeMin(Scale).abs();
  else
    return false;
  // |Scale| * (2^w - 1) < 2^(active bits + w) <= 2^(AddressBits - 1).
  return !Magnitude.isZero() &&
         Magnitude.getActiveBits() + IndexBits < AddressBits;
}

/// The recurrence the accesses at \p Narrow follow, and how many distinct
/// addresses \p Count of them visit. The k-th access has index S + k * s
/// modulo 2^w. If s = 2^p and S < 2^p, the indices S, S + s, ... do not wrap
/// until S + 2^(w-p) * s = S + 2^w, which is S again: Count accesses visit
/// exactly the first min(Count, 2^(w-p)) indices of {S,+,s}, without a hole
/// and nothing more. Counting down, s = -2^p and S >= 2^w - 2^p, likewise.
/// They are the first min(Count, 2^(w-p)) addresses of {Base + Scale * S,
/// +, Scale * s}. Any other start or step, or a sign extension, visits
/// indices on both sides of the start or out of order once the index wraps,
/// so the addresses are no prefix of one recurrence: none is returned.
std::optional<std::pair<const SCEVAddRecExpr *, const SCEV *>>
resolveNarrowIndex(const NarrowIndex &Narrow, const SCEV *Count, const Loop &L,
                   ScalarEvolution &SE) {
  const auto *Step =
      dyn_cast<SCEVConstant>(Narrow.Index->getStepRecurrence(SE));
  if (Narrow.IsSigned || !Step || !Count->getType()->isIntegerTy())
    return std::nullopt;
  const APInt &StepValue = Step->getAPInt();
  APInt Period = StepValue.abs();
  if (!Period.isPowerOf2())
    return std::nullopt;
  const SCEV *Start = Narrow.Index->getStart();
  ConstantRange Starts = SE.getUnsignedRange(Start);
  if (StepValue.isNegative() ? Starts.getUnsignedMin().ult(-Period)
                             : Starts.getUnsignedMax().uge(Period))
    return std::nullopt;
  unsigned IndexBits = StepValue.getBitWidth();
  if (!isScaleBounded(Narrow.Scale, IndexBits, SE))
    return std::nullopt;
  // 2^(w-p) distinct indices; a count no wider is below that already.
  unsigned DistinctBits = IndexBits - Period.logBase2();
  const SCEV *Distinct = Count;
  unsigned CountBits = Count->getType()->getIntegerBitWidth();
  if (CountBits > DistinctBits)
    Distinct = SE.getUMinExpr(
        Count, SE.getConstant(APInt::getOneBitSet(CountBits, DistinctBits)));
  Type *OffsetTy = Narrow.Scale->getType();
  const SCEV *First = SE.getAddExpr(
      Narrow.Base,
      SE.getMulExpr(Narrow.Scale, SE.getZeroExtendExpr(Start, OffsetTy)));
  const SCEV *Stride = SE.getMulExpr(
      Narrow.Scale,
      SE.getConstant(StepValue.sext(OffsetTy->getIntegerBitWidth())));
  const auto *Recurrence = dyn_cast<SCEVAddRecExpr>(
      SE.getAddRecExpr(First, Stride, &L, SCEV::FlagAnyWrap));
  if (!Recurrence)
    return std::nullopt;
  return std::make_pair(Recurrence, Distinct);
}

struct ExitAggregateTarget {
  LoopProgramPoint *Boundary = nullptr;
  MemoryRegion Region;
};

struct AggregatePlan {
  SmallVector<ExitAggregateTarget, 4> Targets;
  // The trip count was read off induction variables at an exit, or counts
  // the backedges with a counter materialization inserts.
  bool UsesExitTrip = false;
  bool UsesExitCounter = false;
  // The address is a narrow index (resolveNarrowIndex).
  bool UsesWrapIndex = false;
};

std::optional<AggregatePlan> buildAggregatePlan(MAIRGraph &G,
                                                MAIRLoopInfo &Loops,
                                                ProgramPoint &PP,
                                                Observation &Obs) {
  // 1. Validate the candidate region and its per-trip access size.
  const AbstractAccess *Location = Obs.getContiguousRegion();
  const PeriodicRegion *Periodic = Obs.getPeriodicRegion();
  const Value *Base = Obs.getBase();
  if ((!Location && !Periodic) || !Obs.isMovable() || !Base ||
      Obs.getInstructions().empty() || G.blocksLoopMotion(Obs))
    return std::nullopt;
  // A region an inner loop summarized: a range whose size is an expression,
  // or a periodic region. Both are folded only into a range (buildNested*).
  const bool IsNested = Periodic || Location->hasSizeExpr();
  if (!IsNested && (!Location->getSize().isConstant() ||
                    Location->getSize().getConstant() == 0))
    return std::nullopt;
  const uint64_t AccessSize = IsNested ? 0 : Location->getSize().getConstant();

  // 2. Peel an affine recurrence or narrow wrapping index of this loop. A
  // range produced by an inner loop keeps the outer induction as its start, so
  // the address SCEV — not the original inner pointer — is the recurrence of
  // the parent loop. So is the start of a periodic region.
  const Loop &RelevantLoop = *G.getLoop();
  ScalarEvolution &SE = Loops.getSE();
  const SCEV *Address = Periodic
                            ? getSCEVOf(Periodic->getStart(), SE)
                            : Location->getAddressSCEV(
                                  SE, AbstractAccess::ZeroOffsetBase::Analyzed);
  const SCEVAddRecExpr *BaseRecurrence = nullptr;
  if (const auto *AddRec = dyn_cast_or_null<SCEVAddRecExpr>(Address))
    if (AddRec->isAffine() && AddRec->getLoop() == &RelevantLoop)
      BaseRecurrence = AddRec;
  // Otherwise the address may be a narrow index of this loop, resolved once
  // the count is known.
  std::optional<NarrowIndex> Narrow;
  if (!BaseRecurrence && !IsNested) {
    for (Instruction *I : Obs.getInstructions()) {
      const Value *Pointer = I ? llvm::getLoadStorePointerOperand(I) : nullptr;
      if (!Pointer)
        return std::nullopt;
      const auto *Candidate =
          dyn_cast<SCEVAddRecExpr>(SE.getSCEV(const_cast<Value *>(Pointer)));
      if (!Candidate || !Candidate->isAffine() ||
          (BaseRecurrence && BaseRecurrence != Candidate)) {
        BaseRecurrence = nullptr;
        break;
      }
      BaseRecurrence = Candidate;
    }
    if (!BaseRecurrence)
      Narrow = matchNarrowIndex(Address, RelevantLoop, SE);
  }
  if (!Narrow &&
      (!BaseRecurrence || BaseRecurrence->getLoop() != &RelevantLoop))
    return std::nullopt;

  // 3. Resolve 1..4 dedicated exits and synthesize an exact prefix summary for
  // every exit block before committing.
  SmallVector<LoopProgramPoint *, 4> Boundaries;
  if (!Loops.executesOncePerRelevantIteration(PP, RelevantLoop) ||
      !Loops.canSinkToExits(PP, RelevantLoop, Boundaries))
    return std::nullopt;
  if (Boundaries.size() > 1 &&
      SE.getSmallConstantMaxTripCount(&RelevantLoop) == 1)
    return std::nullopt;

  auto BuildForExit = [&](LoopProgramPoint &Boundary, bool AllowExactSCEV,
                          MemoryRegion &OutRegion, bool &ExitTrip,
                          bool &ExitCounter) -> bool {
    const BasicBlock *ExitBB = Boundary.getBasicBlock();
    const ProgramPointSite &TargetSite = Boundary.getSite();
    if (!ExitBB || !Loops.isValueAvailableAt(*Base, TargetSite))
      return false;

    const SCEV *ExecutionCount = Loops.getExecutionCountAtExitSCEV(
        PP, RelevantLoop, *ExitBB, TargetSite, ExitTrip, ExitCounter,
        AllowExactSCEV);
    if (!ExecutionCount)
      return false;

    const Loop *Counted = ExitCounter ? &RelevantLoop : nullptr;
    const SCEVAddRecExpr *Recurrence = BaseRecurrence;
    if (Narrow) {
      auto Resolved =
          resolveNarrowIndex(*Narrow, ExecutionCount, RelevantLoop, SE);
      if (!Resolved)
        return false;
      std::tie(Recurrence, ExecutionCount) = *Resolved;
    }

    // 4. Build the aggregate as a contiguous range or an explicit periodic
    // region with no later dependence on LLVM SCEV objects.
    MAIRGraph &ExprOwner = *G.getParent();
    if (IsNested) {
      std::optional<AbstractAccess> Range =
          Periodic
              ? buildNestedPeriodicAggregate(ExprOwner, Obs, *Periodic,
                                             *Recurrence, ExecutionCount, SE,
                                             Loops, TargetSite, Counted)
              : buildNestedRangeAggregate(ExprOwner, Obs, *Recurrence,
                                          ExecutionCount, SE, Loops, TargetSite,
                                          Counted);
      if (!Range)
        return false;
      OutRegion = *Range;
      return true;
    }
    if (std::optional<AbstractAccess> Range = buildContiguousAggregate(
            ExprOwner, Obs, *Recurrence, ExecutionCount, AccessSize, SE, Loops,
            TargetSite, Counted)) {
      OutRegion = *Range;
      return true;
    }
    if (Boundaries.size() > 1 && !allowMultiExitPeriodic(G))
      return false;

    const SCEV *Start = Recurrence->getStart();
    const SCEV *Stride = Recurrence->getStepRecurrence(SE);
    if (!Start->getType()->isPointerTy() || !Stride->getType()->isIntegerTy() ||
        !ExecutionCount->getType()->isIntegerTy())
      return false;
    if (const auto *ConstantStride = dyn_cast<SCEVConstant>(Stride))
      if (ConstantStride->getAPInt().isZero())
        return false;

    SCEVExprConverter Converter(ExprOwner, Loops, TargetSite, Counted);
    if (!Converter.canConvert(Stride) || !Converter.canConvert(ExecutionCount))
      return false;
    std::optional<MAIRScalarExpr> StartExpr = representPeriodicStart(
        Start, Obs, Converter, ExprOwner, SE, Loops, TargetSite);
    if (!StartExpr)
      return false;
    MAIRScalarExpr StrideExpr = Converter.convert(Stride);
    Type *SizeType = Type::getInt64Ty(Start->getType()->getContext());
    MAIRScalarExpr SizeExpr =
        ExprOwner.createConstantExpr(*SizeType, APInt(64, AccessSize));
    MAIRScalarExpr CountExpr = Converter.convert(ExecutionCount);
    OutRegion = PeriodicRegion(Location->getBase(), *StartExpr, StrideExpr,
                               SizeExpr, CountExpr, Location->getAlign());
    return true;
  };

  AggregatePlan Plan;
  Plan.UsesWrapIndex = Narrow.has_value();
  Plan.Targets.reserve(Boundaries.size());
  for (LoopProgramPoint *Boundary : Boundaries) {
    MemoryRegion ExitRegion;
    bool ExitTrip = false;
    bool ExitCounter = false;
    if (!BuildForExit(*Boundary, /*AllowExactSCEV=*/true, ExitRegion, ExitTrip,
                      ExitCounter)) {
      // If a multi-exit loop's exact SCEV exit count could not be lowered at
      // this exit site, retry reading the dynamic header IV / backedge count.
      if (RelevantLoop.getExitingBlock() ||
          !BuildForExit(*Boundary, /*AllowExactSCEV=*/false, ExitRegion,
                        ExitTrip, ExitCounter))
        return std::nullopt;
    }
    Plan.UsesExitTrip |= ExitTrip;
    Plan.UsesExitCounter |= ExitCounter;
    Plan.Targets.push_back({Boundary, std::move(ExitRegion)});
  }
  return Plan;
}

void commitAggregate(MAIRGraph &, Observation &Obs, AggregatePlan Plan,
                     bool MergeEquivalentObservations) {
  assert(!Plan.Targets.empty() && "aggregate plan has no exit targets");
  bool AnyRange = false;
  for (ExitAggregateTarget &Entry : Plan.Targets) {
    AnyRange |= std::holds_alternative<AbstractAccess>(Entry.Region);
    addOrMergeObservation(*Entry.Boundary, Obs, Entry.Region,
                          MergeEquivalentObservations);
  }
  Obs.getParent()->erase(Obs);
  ++NumAggregatedObservations;
  if (Plan.UsesExitTrip)
    MAIRStatScope::add(MAIRStatField::ExitTrip);
  if (Plan.UsesExitCounter)
    MAIRStatScope::add(MAIRStatField::ExitCounter);
  if (Plan.UsesWrapIndex)
    MAIRStatScope::add(MAIRStatField::WrapIndex);
  if (AnyRange) {
    ++NumRangeAggregates;
    MAIRStatScope::add(MAIRStatField::Range);
  } else {
    ++NumPeriodicAggregates;
    MAIRStatScope::add(MAIRStatField::Periodic);
  }
}

const SCEVAddRecExpr *findAffineRecurrenceOf(const Observation &Obs,
                                             const Loop &L,
                                             ScalarEvolution &SE) {
  auto AsRecurrence = [&](const SCEV *Expr) -> const SCEVAddRecExpr * {
    const auto *AddRec = dyn_cast_or_null<SCEVAddRecExpr>(Expr);
    return AddRec && AddRec->isAffine() && AddRec->getLoop() == &L ? AddRec
                                                                   : nullptr;
  };
  if (const AbstractAccess *Location = Obs.getContiguousRegion())
    if (const SCEVAddRecExpr *AddRec = AsRecurrence(Location->getAddressSCEV(
            SE, AbstractAccess::ZeroOffsetBase::Analyzed)))
      return AddRec;
  for (Instruction *I : Obs.getInstructions())
    if (const Value *Pointer =
            I ? llvm::getLoadStorePointerOperand(I) : nullptr)
      if (const SCEVAddRecExpr *AddRec =
              AsRecurrence(SE.getSCEV(const_cast<Value *>(Pointer))))
        return AddRec;
  return nullptr;
}

// Why buildAggregatePlan left \p Obs in the loop of \p G, for -mair-stats.
// The checks are diagnostic: in the order below, the first that fails names
// the reason. Loop-invariant observations are left to LIOM and not counted.
std::optional<MAIRStatField> classifyRejection(MAIRGraph &G,
                                               MAIRLoopInfo &Loops,
                                               const ProgramPoint &PP,
                                               const Observation &Obs) {
  const Loop &L = *G.getLoop();
  if (Loops.isLoopInvariant(Obs, L))
    return std::nullopt;
  if (!Obs.isMovable() || !Obs.getContiguousRegion())
    return MAIRStatField::RejectOther;
  if (G.blocksLoopMotion(Obs))
    return MAIRStatField::RejectBarrier;
  ScalarEvolution &SE = Loops.getSE();
  std::optional<NarrowIndex> Narrow;
  if (!findAffineRecurrenceOf(Obs, L, SE)) {
    Narrow = matchNarrowIndex(Obs.getContiguousRegion()->getAddressSCEV(
                                  SE, AbstractAccess::ZeroOffsetBase::Analyzed),
                              L, SE);
    if (!Narrow)
      return MAIRStatField::RejectNonAffine;
  }
  if (!Loops.executesOncePerRelevantIteration(PP, L))
    return MAIRStatField::RejectConditional;
  if (Loops.hasUnsupportedMultiExitCount(L))
    return MAIRStatField::RejectMultiExit;
  SmallVector<LoopProgramPoint *, 4> Exits;
  if (!Loops.canSinkToExits(PP, L, Exits))
    return MAIRStatField::RejectOther;
  for (LoopProgramPoint *Boundary : Exits) {
    bool ExitTrip = false;
    bool ExitCounter = false;
    const SCEV *Count = Loops.getExecutionCountAtExitSCEV(
        PP, L, *Boundary->getBasicBlock(), Boundary->getSite(), ExitTrip,
        ExitCounter);
    if (!Count)
      return MAIRStatField::RejectNoCount;
    if (Narrow && !resolveNarrowIndex(*Narrow, Count, L, SE))
      return MAIRStatField::RejectWrap;
  }
  if (Exits.size() > 1 && !allowMultiExitPeriodic(G))
    return MAIRStatField::RejectMultiExit;
  return MAIRStatField::RejectOther;
}

bool aggregateObservations(MAIRGraph &G, MAIRLoopInfo &Loops,
                           bool MergeEquivalentObservations) {
  if (!Loops.isAvailable() || !G.getLoop())
    return false;

  bool Changed = false;
  for (ProgramPoint &PP : G) {
    for (Observation &Obs : make_early_inc_range(PP)) {
      std::optional<AggregatePlan> Plan = buildAggregatePlan(G, Loops, PP, Obs);
      if (!Plan) {
        if (mairStatsEnabled())
          if (std::optional<MAIRStatField> Reason =
                  classifyRejection(G, Loops, PP, Obs))
            MAIRStatScope::add(*Reason);
        continue;
      }
      commitAggregate(G, Obs, std::move(*Plan), MergeEquivalentObservations);
      Changed = true;
    }
  }
  return Changed;
}

} // namespace

void setMultiExitPeriodicOverride(std::optional<bool> Override) {
  MultiExitPeriodicOverride = Override;
}

PreservedAnalyses
LoopPeriodicObservationCombinePass::run(MAIRGraph &G,
                                        MAIRGraphAnalysisManager &AM) {
  MAIRStatScope Scope("lpoc", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  bool Changed = aggregateObservations(G, Loops, MergeEquivalentObservations);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
