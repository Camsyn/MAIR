#include "MAIR/MAIR.h"

#include "MAIR/MAIRInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace mair {

MAIRScalarExpr::Kind MAIRScalarExpr::getKind() const {
  assert(Node && "invalid MAIR scalar expression");
  return Node->Kind;
}

Type *MAIRScalarExpr::getType() const {
  assert(Node && "invalid MAIR scalar expression");
  return Node->ResultType;
}

const APInt &MAIRScalarExpr::getConstant() const {
  assert(Node && Node->Kind == Kind::Constant &&
         "MAIR scalar expression is not a constant");
  return Node->Constant;
}

const Value *MAIRScalarExpr::getLLVMValue() const {
  assert(Node && Node->Kind == Kind::LLVMValue &&
         "MAIR scalar expression is not an LLVM value");
  return Node->LLVMValue;
}

const BasicBlock *MAIRScalarExpr::getLoopHeader() const {
  assert(Node && Node->Kind == Kind::BackedgeCount &&
         "MAIR scalar expression is not a backedge count");
  return cast<BasicBlock>(Node->LLVMValue);
}

ArrayRef<MAIRScalarExpr> MAIRScalarExpr::operands() const {
  assert(Node && "invalid MAIR scalar expression");
  return Node->Operands;
}

const MAIRScalarExprOwner *MAIRScalarExpr::getOwner() const {
  return Node ? Node->Owner : nullptr;
}

bool MAIRScalarExpr::operator==(const MAIRScalarExpr &Other) const {
  if (Node == Other.Node)
    return true;
  if (!Node || !Other.Node || Node->Kind != Other.Node->Kind ||
      Node->ResultType != Other.Node->ResultType ||
      Node->LLVMValue != Other.Node->LLVMValue)
    return false;
  if (Node->Kind == Kind::Constant && Node->Constant != Other.Node->Constant)
    return false;
  return llvm::equal(Node->Operands, Other.Node->Operands);
}

void MAIRScalarExpr::print(raw_ostream &OS, bool Signed) const {
  if (!Node) {
    OS << "<invalid>";
    return;
  }
  auto PrintLLVMValue = [&] {
    if (Node->LLVMValue)
      printValueName(OS, *Node->LLVMValue);
    else
      OS << "<null>";
  };
  auto PrintBinary = [&](StringRef Operator) {
    OS << "(";
    if (!Node->Operands.empty())
      Node->Operands[0].print(OS, Signed);
    OS << " " << Operator << " ";
    if (Node->Operands.size() > 1)
      Node->Operands[1].print(OS, Signed);
    OS << ")";
  };
  auto PrintCast = [&](StringRef CastName) {
    OS << CastName << "(";
    if (!Node->Operands.empty())
      Node->Operands.front().print(OS, Signed);
    OS << " to ";
    if (Node->ResultType)
      Node->ResultType->print(OS);
    else
      OS << "<null>";
    OS << ")";
  };
  switch (Node->Kind) {
  case Kind::Constant:
    return Node->Constant.print(OS, Signed);
  case Kind::LLVMValue:
    return PrintLLVMValue();
  case Kind::BackedgeCount:
    OS << "backedges(";
    PrintLLVMValue();
    OS << ")";
    return;
  case Kind::Add:
    return PrintBinary("+");
  case Kind::Mul:
    return PrintBinary("*");
  case Kind::UDiv:
    return PrintBinary("udiv");
  case Kind::SMin:
    return PrintBinary("smin");
  case Kind::UMin:
    return PrintBinary("umin");
  case Kind::SMax:
    return PrintBinary("smax");
  case Kind::UMax:
    return PrintBinary("umax");
  case Kind::Truncate:
    return PrintCast("trunc");
  case Kind::ZeroExtend:
    return PrintCast("zext");
  case Kind::SignExtend:
    return PrintCast("sext");
  case Kind::PtrToInt:
    return PrintCast("ptrtoint");
  }
  llvm_unreachable("unknown MAIR scalar expression kind");
}

void PeriodicRegion::print(raw_ostream &OS) const {
  OS << "period start=";
  Start.print(OS);
  OS << ", stride=";
  Stride.print(OS, true);
  OS << ", access-size=";
  AccessSize.print(OS);
  OS << ", trips=";
  TripCount.print(OS);
  if (Alignment > 1)
    OS << ", align " << Alignment.value();
}

AbstractValue::Kind AbstractValue::getKind() const {
  if (isUnknown())
    return Kind::Unknown;
  if (isSymbol())
    return Kind::Symbol;
  return Kind::Constant;
}

AbstractValue AbstractValue::symbol(const Value &V) {
  AbstractValue Result;
  Result.Storage = &V;
  return Result;
}

bool isValueAvailableAt(const Value &V, const Instruction &At,
                        const DominatorTree &DT) {
  // Constants and arguments dominate every instruction. Other values, such
  // as blocks or metadata, are never operands of an observation.
  return isa<Instruction, Argument, Constant>(V) && DT.dominates(&V, &At);
}

bool isValueAvailableAt(const AbstractValue &V, const Instruction &At,
                        const DominatorTree &DT) {
  if (V.isConstant())
    return true;
  return V.isSymbol() && isValueAvailableAt(*V.getSymbol(), At, DT);
}

bool isValueAvailableAt(const MAIRScalarExpr &Expr, const Instruction &At,
                        const DominatorTree &DT, const LoopInfo &LI) {
  if (!Expr.isValid())
    return false;
  if (Expr.getKind() == MAIRScalarExpr::Kind::LLVMValue)
    return isValueAvailableAt(*Expr.getLLVMValue(), At, DT);
  if (Expr.getKind() == MAIRScalarExpr::Kind::BackedgeCount) {
    const BasicBlock *Header = Expr.getLoopHeader();
    return Expr.getType()->isIntegerTy() &&
           Header->getParent() == At.getFunction() && LI.isLoopHeader(Header) &&
           Header->getFirstInsertionPt() != Header->end() &&
           DT.dominates(Header, At.getParent());
  }
  return llvm::all_of(Expr.operands(), [&](const MAIRScalarExpr &Operand) {
    return isValueAvailableAt(Operand, At, DT, LI);
  });
}

namespace {
const Value *getBaseWithinAddressSpace(const Value *Ptr, const DataLayout &DL,
                                       APInt *ConstantOffset = nullptr) {
  SmallPtrSet<const Value *, 4> Visited;
  while (!isa<AddrSpaceCastOperator>(Ptr) && Visited.insert(Ptr).second) {
    const Value *Next = getUnderlyingObject(Ptr, /*MaxLookup=*/1);
    if (Next == Ptr)
      break;
    if (ConstantOffset) {
      if (const auto *GEP = dyn_cast<GEPOperator>(Ptr)) {
        APInt Delta(ConstantOffset->getBitWidth(), 0);
        if (!GEP->accumulateConstantOffset(DL, Delta))
          break;
        *ConstantOffset += Delta;
      } else if (const auto *Call = dyn_cast<CallBase>(Ptr)) {
        if (Call->getReturnedArgOperand() != Next)
          break;
      } else if (!isa<BitCastOperator, GlobalAlias>(Ptr)) {
        break;
      }
    }
    Ptr = Next;
    if (!ConstantOffset && Visited.size() == MaxLookupSearchDepth)
      break;
  }
  return Ptr;
}
} // namespace

const Value *getByteOffsetIndex(const Value &Ptr, const Value &Base,
                                const DataLayout &DL) {
  const auto *GEP = dyn_cast<GEPOperator>(&Ptr);
  if (!GEP || GEP->getNumIndices() != 1)
    return nullptr;
  TypeSize Stride = DL.getTypeAllocSize(GEP->getSourceElementType());
  if (!Stride.isFixed() || Stride.getFixedValue() != 1)
    return nullptr;
  APInt Offset(DL.getIndexSizeInBits(GEP->getPointerAddressSpace()), 0);
  if (getBaseWithinAddressSpace(GEP->getPointerOperand(), DL, &Offset) !=
          &Base ||
      !Offset.isZero())
    return nullptr;
  return GEP->getOperand(1);
}

namespace {
AbstractAccess accessAtPointer(const Value &Ptr, AbstractValue Size,
                               const DataLayout &DL) {
  APInt Offset(DL.getIndexTypeSizeInBits(Ptr.getType()), 0);
  const Value *Stripped = getBaseWithinAddressSpace(&Ptr, DL, &Offset);
  const Value *Underlying = getBaseWithinAddressSpace(Stripped, DL);

  std::optional<uint64_t> ConcreteOffset = getNonNegativeU64(Offset);
  if (Stripped == Underlying && ConcreteOffset)
    return AbstractAccess(Underlying, AbstractValue::constant(*ConcreteOffset),
                          Size);

  // gep i8 p, %i has byte offset %i. The GEP itself is not the offset: %i and
  // %i+1 are symbolic byte offsets of the same object.
  if (const Value *Index = getByteOffsetIndex(Ptr, *Underlying, DL)) {
    if (Index->getType()->isIntegerTy() && !isa<ConstantInt>(Index))
      return AbstractAccess(Underlying, AbstractValue::symbol(*Index), Size);
  }

  if (Underlying != &Ptr)
    return AbstractAccess(Underlying, AbstractValue::symbol(Ptr), Size);

  return AbstractAccess(&Ptr, AbstractValue::constant(0), Size);
}
} // namespace

AbstractAccess AbstractAccess::fromPointerAndSize(const Value &Ptr,
                                                  AbstractValue Size,
                                                  const DataLayout &DL,
                                                  Align Alignment) {
  // Each form accessAtPointer builds starts at Ptr itself.
  AbstractAccess Result = accessAtPointer(Ptr, std::move(Size), DL);
  Result.setAlign(Alignment);
  return Result;
}

namespace {
std::optional<int64_t> constantAddressDelta(const AbstractAccess &A,
                                            const AbstractAccess &B,
                                            const DataLayout *DL,
                                            ScalarEvolution *SE);
} // namespace

bool AbstractAccess::contains(const AbstractAccess &Other,
                              ScalarEvolution *SE) const {
  if (!hasKnownSize() || !Other.hasKnownSize())
    return false;
  if (*this == Other)
    return true;
  if (Base != Other.Base)
    return false;
  if (hasSizeExpr() || Other.hasSizeExpr())
    return hasSameExpressionBounds(Other);
  if (!Size.isConstant() || !Other.Size.isConstant())
    return false;
  if (!Offset.isConstant() || !Other.Offset.isConstant()) {
    // Other starts Delta bytes past this start.
    std::optional<int64_t> Delta;
    if (Offset.isSymbol() && Offset == Other.Offset)
      Delta = 0;
    else if (SE)
      Delta = constantAddressDelta(*this, Other, /*DL=*/nullptr, SE);
    if (!Delta || *Delta < 0)
      return false;
    APInt OtherEnd = APInt(128, *Delta) + APInt(128, Other.Size.getConstant());
    return OtherEnd.ule(APInt(128, Size.getConstant()));
  }

  auto ThisBounds = getConcreteBounds(*this);
  auto OtherBounds = getConcreteBounds(Other);
  return ThisBounds && OtherBounds && ThisBounds->first <= OtherBounds->first &&
         OtherBounds->second <= ThisBounds->second;
}

const SCEV *AbstractAccess::getAddressSCEV(ScalarEvolution &SE,
                                           ZeroOffsetBase ZeroOffset) const {
  if (!Base || !Base->getType()->isPointerTy())
    return nullptr;
  Type *ByteTy = Type::getInt8Ty(Base->getContext());
  Value *BaseValue = const_cast<Value *>(Base);
  if (Offset.isConstant()) {
    if (Offset.getConstant() == 0)
      return ZeroOffset == ZeroOffsetBase::Opaque ? SE.getUnknown(BaseValue)
                                                  : SE.getSCEV(BaseValue);
    Type *IndexTy = SE.getEffectiveSCEVType(Base->getType());
    unsigned Width = cast<IntegerType>(IndexTy)->getBitWidth();
    if (Width < 64 && (Offset.getConstant() >> Width) != 0)
      return nullptr;
    const SCEV *Index = SE.getConstant(IndexTy, Offset.getConstant(), true);
    return SE.getGEPExpr(SE.getUnknown(BaseValue), Index, ByteTy);
  }
  if (!Offset.isSymbol())
    return nullptr;
  // A pointer-typed symbol is the complete address, not an offset.
  Value *Symbol = const_cast<Value *>(Offset.getSymbol());
  if (Symbol->getType()->isPointerTy())
    return SE.getSCEV(Symbol);
  if (!Symbol->getType()->isIntegerTy())
    return nullptr;
  return SE.getGEPExpr(SE.getUnknown(BaseValue), SE.getSCEV(Symbol), ByteTy);
}

ConstantRange MAIRScalarExpr::computeConstantRange(
    const DataLayout *DL,
    SmallDenseMap<const void *, ConstantRange, 8> *Memo) const {
  SmallDenseMap<const void *, ConstantRange, 8> LocalMemo;
  auto &Cache = Memo ? *Memo : LocalMemo;
  if (auto It = Cache.find(getOpaqueNode()); It != Cache.end())
    return It->second;

  unsigned Bits = getType()->getIntegerBitWidth();
  ConstantRange Result = ConstantRange::getFull(Bits);
  switch (getKind()) {
  case Kind::Constant:
    Result = ConstantRange(getConstant());
    break;
  case Kind::LLVMValue:
    if (DL) {
      if (const Value *V = getLLVMValue(); V && V->getType()->isIntegerTy(Bits))
        Result = computeConstantRangeIncludingKnownBits(V, /*ForSigned=*/false,
                                                        SimplifyQuery(*DL));
    }
    break;
  case Kind::ZeroExtend:
    Result =
        operands().front().computeConstantRange(DL, &Cache).zeroExtend(Bits);
    break;
  case Kind::SignExtend:
    Result =
        operands().front().computeConstantRange(DL, &Cache).signExtend(Bits);
    break;
  case Kind::Truncate:
    Result = operands().front().computeConstantRange(DL, &Cache).truncate(Bits);
    break;
  case Kind::Add:
  case Kind::Mul: {
    Result = ConstantRange(APInt(Bits, getKind() == Kind::Mul ? 1 : 0));
    for (const MAIRScalarExpr &Operand : operands()) {
      ConstantRange OpRange = Operand.computeConstantRange(DL, &Cache);
      Result = getKind() == Kind::Mul ? Result.multiply(OpRange)
                                      : Result.add(OpRange);
    }
    break;
  }
  case Kind::UDiv:
    if (operands().size() == 2)
      Result = operands()[0]
                   .computeConstantRange(DL, &Cache)
                   .udiv(operands()[1].computeConstantRange(DL, &Cache));
    break;
  case Kind::SMin:
  case Kind::UMin:
  case Kind::SMax:
  case Kind::UMax: {
    if (!operands().empty()) {
      Result = operands().front().computeConstantRange(DL, &Cache);
      for (const MAIRScalarExpr &Operand : operands().drop_front()) {
        ConstantRange OpRange = Operand.computeConstantRange(DL, &Cache);
        if (getKind() == Kind::SMin)
          Result = Result.smin(OpRange);
        else if (getKind() == Kind::UMin)
          Result = Result.umin(OpRange);
        else if (getKind() == Kind::SMax)
          Result = Result.smax(OpRange);
        else
          Result = Result.umax(OpRange);
      }
    }
    break;
  }
  default:
    break;
  }
  Cache.try_emplace(getOpaqueNode(), Result);
  return Result;
}

namespace {

std::optional<int64_t> constantAddressDelta(const AbstractAccess &A,
                                            const AbstractAccess &B,
                                            const DataLayout *DL,
                                            ScalarEvolution *SE) {
  if (SE) {
    const SCEV *AddrA =
        A.getAddressSCEV(*SE, AbstractAccess::ZeroOffsetBase::Opaque);
    const SCEV *AddrB =
        B.getAddressSCEV(*SE, AbstractAccess::ZeroOffsetBase::Opaque);
    if (AddrA && AddrB && AddrA->getType() == AddrB->getType())
      if (std::optional<APInt> Diff =
              SE->computeConstantDifference(AddrB, AddrA))
        return Diff->trySExtValue();
    return std::nullopt;
  }
  if (!DL || !A.getBase() || !A.getBase()->getType()->isPointerTy())
    return std::nullopt;
  unsigned IndexBits = DL->getIndexTypeSizeInBits(A.getBase()->getType());
  auto StripOffset = [&](const AbstractAccess &Access,
                         APInt &Offset) -> std::optional<AbstractValue> {
    const AbstractValue &Start = Access.getOffset();
    if (Start.isUnknown())
      return std::nullopt;
    if (!Start.isSymbol() || !Start.getSymbol()->getType()->isPointerTy())
      return Start;
    const Value *Pointer = Start.getSymbol();
    if (Pointer->getType() != Access.getBase()->getType())
      return std::nullopt;
    const Value *Stripped = getBaseWithinAddressSpace(Pointer, *DL, &Offset);
    AbstractAccess Anchor =
        AbstractAccess::fromPointerAndSize(*Stripped, Access.getSize(), *DL);
    if (Anchor.getBase() != Access.getBase())
      return std::nullopt;
    return Anchor.getOffset();
  };
  APInt OffsetA(IndexBits, 0), OffsetB(IndexBits, 0);
  auto AnchorA = StripOffset(A, OffsetA);
  auto AnchorB = StripOffset(B, OffsetB);
  if (!AnchorA || !AnchorB || *AnchorA != *AnchorB)
    return std::nullopt;
  APInt Difference = OffsetB.sext(IndexBits + 1) - OffsetA.sext(IndexBits + 1);
  return Difference.trySExtValue();
}

std::optional<AbstractAccess>
mergeExpressionSizedRanges(const AbstractAccess &A, const AbstractAccess &B,
                           const DataLayout *DL, MAIRGraph *ExprGraph) {
  if (!ExprGraph || !A.hasSizeExpr() || !B.hasSizeExpr() ||
      A.getSizeExpr() != B.getSizeExpr() || !A.getOffset().isConstant() ||
      !B.getOffset().isConstant())
    return std::nullopt;
  uint64_t ABegin = A.getOffset().getConstant();
  uint64_t BBegin = B.getOffset().getConstant();
  if (ABegin == BBegin)
    return A;
  uint64_t Low = std::min(ABegin, BBegin);
  uint64_t High = std::max(ABegin, BBegin);
  uint64_t Delta = High - Low;
  MAIRScalarExpr SizeExpr = A.getSizeExpr();
  Type *SizeTy = SizeExpr.getType();
  if (!SizeTy || !SizeTy->isIntegerTy())
    return std::nullopt;
  unsigned Bits = SizeTy->getIntegerBitWidth();
  unsigned ScratchBits = std::max(Bits, 64u) + 1;
  ConstantRange SizeRange = SizeExpr.computeConstantRange(DL);
  APInt ExtraSize(ScratchBits, Delta);
  if (SizeRange.getUnsignedMin().zext(ScratchBits).ult(ExtraSize))
    return std::nullopt;
  APInt MaxMerged = SizeRange.getUnsignedMax().zext(ScratchBits) + ExtraSize;
  unsigned MergedBits = std::max(Bits, MaxMerged.getActiveBits());
  if (MergedBits > IntegerType::MAX_INT_BITS)
    return std::nullopt;
  if (MergedBits > Bits) {
    SizeTy = IntegerType::get(SizeTy->getContext(), MergedBits);
    SizeExpr = ExprGraph->createUnaryExpr(MAIRScalarExpr::Kind::ZeroExtend,
                                          *SizeTy, SizeExpr);
  }
  MAIRScalarExpr Extra =
      ExprGraph->createConstantExpr(*SizeTy, APInt(MergedBits, Delta));
  MAIRScalarExpr Merged = ExprGraph->createBinaryExpr(MAIRScalarExpr::Kind::Add,
                                                      *SizeTy, SizeExpr, Extra);
  AbstractAccess Result(A.getBase(), AbstractValue::constant(Low),
                        AbstractValue());
  Result.setSizeExpr(Merged);
  return Result;
}

/// A pointer start expression split as Root + (Constant + Terms...), where
/// the integer offset is a tree of adds.
struct PeriodicStart {
  MAIRScalarExpr Root;
  SmallVector<MAIRScalarExpr, 4> Terms;
  std::optional<APInt> Constant;
  Type *OffsetType = nullptr;
};

void collectAddTerms(MAIRScalarExpr Expr, PeriodicStart &Start) {
  using Kind = MAIRScalarExpr::Kind;
  if (Expr.getKind() == Kind::Add) {
    for (MAIRScalarExpr Operand : Expr.operands())
      collectAddTerms(Operand, Start);
    return;
  }
  if (Expr.getKind() == Kind::Constant) {
    Start.Constant = Start.Constant ? *Start.Constant + Expr.getConstant()
                                    : Expr.getConstant();
    return;
  }
  Start.Terms.push_back(Expr);
}

PeriodicStart splitPeriodicStart(MAIRScalarExpr Start) {
  PeriodicStart Result;
  if (Start.getKind() != MAIRScalarExpr::Kind::Add ||
      !Start.getType()->isPointerTy()) {
    Result.Root = Start;
    return Result;
  }
  // A pointer add is a pointer plus an integer offset (MAIRVerifier).
  Result.Root = Start.operands()[0];
  MAIRScalarExpr Offset = Start.operands()[1];
  Result.OffsetType = Offset.getType();
  collectAddTerms(Offset, Result);
  return Result;
}

/// B.Start - A.Start in bytes, if the starts differ only by constants. The
/// offsets are lowered as i8 GEP indices, so they must be as wide as the
/// pointer index for the difference to be exact.
std::optional<int64_t> constantStartDelta(const PeriodicRegion &A,
                                          const PeriodicRegion &B,
                                          const DataLayout &DL) {
  Type *PointerType = A.getStart().getType();
  if (!PointerType || !PointerType->isPointerTy() ||
      B.getStart().getType() != PointerType)
    return std::nullopt;
  const unsigned IndexBits = DL.getIndexTypeSizeInBits(PointerType);
  PeriodicStart SA = splitPeriodicStart(A.getStart());
  PeriodicStart SB = splitPeriodicStart(B.getStart());
  if (SA.Root != SB.Root || !llvm::equal(SA.Terms, SB.Terms))
    return std::nullopt;
  for (const PeriodicStart *S : {&SA, &SB})
    if (S->OffsetType && S->OffsetType->getIntegerBitWidth() != IndexBits)
      return std::nullopt;
  APInt CA = SA.Constant.value_or(APInt(IndexBits, 0));
  APInt CB = SB.Constant.value_or(APInt(IndexBits, 0));
  return (CB.sext(IndexBits + 1) - CA.sext(IndexBits + 1)).trySExtValue();
}

uint64_t absValue(int64_t V) {
  return V < 0 ? -static_cast<uint64_t>(V) : static_cast<uint64_t>(V);
}

bool ownsPeriodicRegion(const MAIRGraph &Graph, const PeriodicRegion &R) {
  for (MAIRScalarExpr E :
       {R.getStart(), R.getStride(), R.getAccessSize(), R.getTripCount()})
    if (!Graph.ownsScalarExpr(E))
      return false;
  return true;
}

} // namespace

std::optional<PeriodicRegion> PeriodicRegion::merge(const PeriodicRegion &A,
                                                    const PeriodicRegion &B,
                                                    const DataLayout *DL,
                                                    MAIRGraph *ExprGraph) {
  using Kind = MAIRScalarExpr::Kind;
  if (A == B) {
    PeriodicRegion Result = A;
    Result.Alignment = std::max(A.Alignment, B.Alignment);
    return Result;
  }
  if (!DL || !ExprGraph || A.Base != B.Base || A.Stride != B.Stride ||
      A.TripCount != B.TripCount || A.AccessSize.getKind() != Kind::Constant ||
      B.AccessSize.getKind() != Kind::Constant ||
      A.AccessSize.getType() != B.AccessSize.getType() ||
      !ownsPeriodicRegion(*ExprGraph, A) || !ownsPeriodicRegion(*ExprGraph, B))
    return std::nullopt;
  std::optional<int64_t> Delta = constantStartDelta(A, B, *DL);
  if (!Delta)
    return std::nullopt;

  const PeriodicRegion &Low = *Delta < 0 ? B : A;
  const PeriodicRegion &High = *Delta < 0 ? A : B;
  APInt Distance = APInt(128, static_cast<uint64_t>(*Delta), true).abs();
  APInt LowSize = Low.AccessSize.getConstant().zext(128);
  APInt HighEnd = Distance + High.AccessSize.getConstant().zext(128);
  // A gap between the two footprints of one trip is not covered.
  if (Distance.ugt(LowSize))
    return std::nullopt;
  // Each trip of the union starts where the lower region's trip does, and
  // the higher region's trip starts Distance bytes past it.
  Align Alignment = std::max(
      Low.Alignment, commonAlignment(High.Alignment, Distance.getZExtValue()));
  if (HighEnd.ule(LowSize)) {
    PeriodicRegion Result = Low;
    Result.Alignment = Alignment;
    return Result;
  }
  Type *SizeType = Low.AccessSize.getType();
  if (HighEnd.getActiveBits() > SizeType->getIntegerBitWidth())
    return std::nullopt;
  MAIRScalarExpr Size = ExprGraph->createConstantExpr(
      *SizeType, HighEnd.trunc(SizeType->getIntegerBitWidth()));
  return PeriodicRegion(Low.Base, Low.Start, Low.Stride, Size, Low.TripCount,
                        Alignment);
}

std::optional<int64_t> PeriodicRegion::getInterleaveDistance(
    const PeriodicRegion &A, const PeriodicRegion &B, const DataLayout &DL) {
  using Kind = MAIRScalarExpr::Kind;
  if (A.Base != B.Base || A.Stride != B.Stride || A.TripCount != B.TripCount ||
      A.AccessSize != B.AccessSize || A.Stride.getKind() != Kind::Constant ||
      A.AccessSize.getKind() != Kind::Constant)
    return std::nullopt;
  std::optional<int64_t> Delta = constantStartDelta(A, B, DL);
  // |S| must fit in 63 bits for mergeInterleaved's arithmetic.
  const APInt &Stride = A.Stride.getConstant();
  if (!Delta || *Delta == 0 || Stride.getSignificantBits() > 63 ||
      absValue(*Delta) >= absValue(Stride.getSExtValue()))
    return std::nullopt;
  return Delta;
}

std::optional<PeriodicRegion>
PeriodicRegion::mergeInterleaved(ArrayRef<const PeriodicRegion *> Slices,
                                 const DataLayout *DL, MAIRGraph *ExprGraph) {
  using Kind = MAIRScalarExpr::Kind;
  const uint64_t M = Slices.size();
  if (M < 2 || !DL || !ExprGraph ||
      !llvm::all_of(
          Slices,
          [&](const PeriodicRegion *R) {
            return ownsPeriodicRegion(*ExprGraph, *R);
          }))
    return std::nullopt;

  // The starts by distance from the first slice. Each distance is less than
  // |S| < 2^63, so the arithmetic below cannot overflow.
  const PeriodicRegion &First = *Slices.front();
  SmallVector<std::pair<int64_t, const PeriodicRegion *>, 4> Starts;
  Starts.push_back({0, &First});
  for (const PeriodicRegion *R : Slices.drop_front()) {
    std::optional<int64_t> Delta = getInterleaveDistance(First, *R, *DL);
    if (!Delta)
      return std::nullopt;
    Starts.push_back({*Delta, R});
  }
  auto *TripType = dyn_cast<IntegerType>(First.TripCount.getType());
  const int64_t S = First.Stride.getConstant().getSExtValue();
  if (!TripType || absValue(S) % M != 0)
    return std::nullopt;
  const int64_t Gap = absValue(S) / M;
  llvm::sort(Starts, llvm::less_first());
  for (uint64_t K = 0; K < M; ++K)
    if (Starts[K].first != Starts.front().first + static_cast<int64_t>(K) * Gap)
      return std::nullopt;

  MAIRScalarExpr Start =
      S > 0 ? Starts.front().second->Start : Starts.back().second->Start;
  Type &StrideType = *First.Stride.getType();
  MAIRScalarExpr Stride = ExprGraph->createConstantExpr(
      StrideType, APInt(StrideType.getIntegerBitWidth(),
                        S / static_cast<int64_t>(M), /*isSigned=*/true));

  // m * T fits in ceil(log2 m) more bits than T.
  const unsigned Width = TripType->getBitWidth();
  auto *WideType =
      IntegerType::get(TripType->getContext(), Width + Log2_64_Ceil(M));
  MAIRScalarExpr Trips;
  if (First.TripCount.getKind() == Kind::Constant) {
    APInt Product =
        First.TripCount.getConstant().zext(WideType->getBitWidth()) * M;
    Trips = Product.getActiveBits() <= Width
                ? ExprGraph->createConstantExpr(*TripType, Product.trunc(Width))
                : ExprGraph->createConstantExpr(*WideType, Product);
  } else {
    Trips = ExprGraph->createBinaryExpr(
        Kind::Mul, *WideType,
        ExprGraph->createConstantExpr(*WideType,
                                      APInt(WideType->getBitWidth(), M)),
        ExprGraph->createUnaryExpr(Kind::ZeroExtend, *WideType,
                                   First.TripCount));
  }
  // Every trip of the union is a trip of some slice.
  Align Alignment = First.Alignment;
  for (const PeriodicRegion *R : Slices)
    Alignment = std::min(Alignment, R->Alignment);
  return PeriodicRegion(First.Base, Start, Stride, First.AccessSize, Trips,
                        Alignment);
}

namespace {
/// How many bytes \p Part starts past \p Start, if their offsets tell.
std::optional<uint64_t> startDistance(const AbstractAccess &Start,
                                      const AbstractAccess &Part) {
  const AbstractValue &From = Start.getOffset();
  const AbstractValue &To = Part.getOffset();
  if (From.isUnknown() || To.isUnknown())
    return std::nullopt;
  if (From == To)
    return 0;
  if (From.isConstant() && To.isConstant() &&
      To.getConstant() >= From.getConstant())
    return To.getConstant() - From.getConstant();
  return std::nullopt;
}

/// Strengthen the alignment known for the start of \p Result with what
/// \p Part proves: an address aligned to A lies \p Distance bytes past the
/// start, so the start is aligned to what A and Distance have in common.
void proveStartAlign(AbstractAccess &Result, const AbstractAccess &Part,
                     uint64_t Distance) {
  Result.setAlign(
      std::max(Result.getAlign(), commonAlignment(Part.getAlign(), Distance)));
}
} // namespace

std::optional<AbstractAccess> AbstractAccess::merge(const AbstractAccess &A,
                                                    const AbstractAccess &B,
                                                    const DataLayout *DL,
                                                    ScalarEvolution *SE,
                                                    MAIRGraph *ExprGraph) {
  // Each union below starts where A or B starts, so it knows that one's
  // alignment, and the other proves more if its distance is known.
  auto WithStartAlign = [&](AbstractAccess Result) {
    for (const AbstractAccess *Part : {&A, &B})
      if (std::optional<uint64_t> Distance = startDistance(Result, *Part))
        proveStartAlign(Result, *Part, *Distance);
    return Result;
  };
  if (A.Base != B.Base)
    return std::nullopt;
  if (A.contains(B, SE))
    return WithStartAlign(A);
  if (B.contains(A, SE))
    return WithStartAlign(B);
  if (A.hasSizeExpr() || B.hasSizeExpr()) {
    std::optional<AbstractAccess> Merged =
        mergeExpressionSizedRanges(A, B, DL, ExprGraph);
    if (!Merged)
      return std::nullopt;
    return WithStartAlign(*Merged);
  }
  if (!A.Size.isConstant() || !B.Size.isConstant())
    return std::nullopt;

  if (!A.Offset.isConstant() || !B.Offset.isConstant()) {
    std::optional<int64_t> PointerDelta = constantAddressDelta(A, B, DL, SE);
    if (!PointerDelta)
      return std::nullopt;

    APInt BBegin(128, static_cast<uint64_t>(*PointerDelta), true);
    APInt AEnd(128, A.Size.getConstant());
    APInt BEnd = BBegin + APInt(128, B.Size.getConstant());
    APInt Zero(128, 0);
    if (AEnd.slt(BBegin) || BEnd.slt(Zero))
      return std::nullopt;

    const APInt &Begin = BBegin.slt(Zero) ? BBegin : Zero;
    const APInt &End = AEnd.sgt(BEnd) ? AEnd : BEnd;
    APInt MergedSize = End - Begin;
    if (MergedSize.getActiveBits() > 64)
      return std::nullopt;

    // The offsets are not comparable, so the distance of the later part is
    // the pointer delta.
    const bool BFirst = BBegin.slt(Zero);
    const AbstractAccess &First = BFirst ? B : A;
    AbstractAccess Result(First.Base, First.Offset,
                          AbstractValue::constant(MergedSize.getZExtValue()),
                          First.Alignment);
    proveStartAlign(Result, BFirst ? A : B, BBegin.abs().getZExtValue());
    return Result;
  }

  auto ABounds = getConcreteBounds(A);
  auto BBounds = getConcreteBounds(B);
  if (!ABounds || !BBounds || ABounds->second < BBounds->first ||
      BBounds->second < ABounds->first)
    return std::nullopt;

  uint64_t Begin = std::min(ABounds->first, BBounds->first);
  uint64_t End = std::max(ABounds->second, BBounds->second);

  return WithStartAlign(AbstractAccess(A.Base, AbstractValue::constant(Begin),
                                       AbstractValue::constant(End - Begin)));
}

void AbstractAccess::print(raw_ostream &OS) const {
  if (!Base && Offset.isUnknown()) {
    OS << "<unknown>";
    return;
  }
  if (Base)
    printValueName(OS, *Base);
  else
    OS << "unknown";
  if (Offset.isConstant()) {
    if (Offset.getConstant() != 0)
      OS << " + " << Offset.getConstant();
  } else {
    OS << " + ";
    printAbstractValue(OS, Offset);
  }
}

MaskedRegion::MaskedRegion(AbstractAccess B, const Value &Mask,
                           uint64_t ElementBytes, bool Comparable)
    : Bounds(std::move(B)), DynamicMask(&Mask), ElementSize(ElementBytes),
      IsComparable(Comparable) {}

MaskedRegion::MaskedRegion(AbstractAccess B, SmallBitVector Mask,
                           uint64_t ElementBytes)
    : Bounds(std::move(B)), ConstantMask(std::move(Mask)),
      ElementSize(ElementBytes), IsConstant(true) {}

unsigned MaskedRegion::getNumLanes() const {
  if (IsConstant)
    return ConstantMask.size();
  const auto *MaskType = dyn_cast<VectorType>(DynamicMask->getType());
  assert(MaskType && "masked region mask must be a vector");
  return MaskType->getElementCount().getKnownMinValue();
}

/// Whether \p A and \p B mask the same lanes of the same bounds, so that the
/// masks alone decide containment.
static bool haveComparableLanes(const MaskedRegion &A, const MaskedRegion &B) {
  return A.isComparable() && B.isComparable() &&
         A.getBounds() == B.getBounds() &&
         A.getElementSize() == B.getElementSize() &&
         A.getNumLanes() == B.getNumLanes();
}

bool MaskedRegion::contains(const MaskedRegion &Other) const {
  if (!haveComparableLanes(*this, Other) || IsConstant != Other.IsConstant)
    return false;
  return IsConstant ? Other.ConstantMask.subsetOf(ConstantMask)
                    : DynamicMask == Other.DynamicMask;
}

std::optional<MaskedRegion> MaskedRegion::merge(const MaskedRegion &A,
                                                const MaskedRegion &B) {
  if (!haveComparableLanes(A, B) || A.IsConstant != B.IsConstant)
    return std::nullopt;
  if (!A.IsConstant)
    return A.DynamicMask == B.DynamicMask ? std::optional(A) : std::nullopt;
  SmallBitVector Combined = A.ConstantMask;
  Combined |= B.ConstantMask;
  // Comparable lanes have equal bounds, so both alignments hold.
  AbstractAccess Bounds = A.Bounds;
  Bounds.setAlign(std::max(A.Bounds.getAlign(), B.Bounds.getAlign()));
  return MaskedRegion(std::move(Bounds), std::move(Combined), A.ElementSize);
}

bool MaskedRegion::operator==(const MaskedRegion &Other) const {
  if (Bounds != Other.Bounds || ElementSize != Other.ElementSize ||
      IsConstant != Other.IsConstant || IsComparable != Other.IsComparable)
    return false;
  return IsConstant ? ConstantMask == Other.ConstantMask
                    : DynamicMask == Other.DynamicMask;
}

void MaskedRegion::print(raw_ostream &OS) const {
  OS << "ptr ";
  Bounds.print(OS);
  OS << ", ";
  printAbstractValue(OS, Bounds.getSize());
  OS << ", mask ";
  if (!IsConstant) {
    printValueName(OS, *DynamicMask);
  } else {
    OS << "<";
    ListSeparator Separator(",");
    for (unsigned Lane = 0; Lane < ConstantMask.size(); ++Lane)
      OS << Separator << (ConstantMask.test(Lane) ? '1' : '0');
    OS << ">";
  }
  if (Bounds.getAlign() > 1)
    OS << ", align " << Bounds.getAlign().value();
}

} // namespace mair
