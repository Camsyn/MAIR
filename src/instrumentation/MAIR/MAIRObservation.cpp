#include "MAIR/MAIR.h"

#include "MAIR/MAIRInternal.h"

#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace mair {

namespace {
static AbstractValue getStoreSize(Type &Ty, const DataLayout &DL) {
  TypeSize Size = DL.getTypeStoreSize(&Ty);
  if (Size.isScalable())
    return AbstractValue::unknown();
  return AbstractValue::constant(Size.getFixedValue());
}

static std::optional<SmallBitVector> getConstantMask(const Value &Mask) {
  const auto *MaskType = dyn_cast<FixedVectorType>(Mask.getType());
  const auto *MaskConstant = dyn_cast<Constant>(&Mask);
  if (!MaskType || !MaskConstant)
    return std::nullopt;

  SmallBitVector Bits(MaskType->getNumElements());
  for (unsigned Lane = 0; Lane < MaskType->getNumElements(); ++Lane) {
    Constant *Element = MaskConstant->getAggregateElement(Lane);
    const auto *Bit = dyn_cast_or_null<ConstantInt>(Element);
    if (!Bit)
      return std::nullopt;
    if (!Bit->isZero())
      Bits.set(Lane);
  }
  return Bits;
}

static AccessProperty getInstructionProperties(const Instruction &I) {
  AccessProperty Properties = AccessProperty::None;
  if (I.isAtomic())
    Properties |= AccessProperty::Atomic;
  if (I.isVolatile())
    Properties |= AccessProperty::Volatile;
  if (const auto *MI = dyn_cast<AnyMemIntrinsic>(&I)) {
    Properties |= AccessProperty::CallLike;
    if (MI->isAtomic())
      Properties |= AccessProperty::Atomic;
  }
  return Properties;
}

static StringRef getAccessKindName(AccessKind Kind) {
  switch (Kind) {
  case AccessKind::Read:
    return "read";
  case AccessKind::Write:
    return "write";
  case AccessKind::ReadWrite:
    return "read/write";
  }
  llvm_unreachable("unknown access kind");
}

static AbstractValue getAccessSize(const Value &Value) {
  if (const auto *Size = dyn_cast<ConstantInt>(&Value))
    if (std::optional<uint64_t> Bytes = getNonNegativeU64(Size->getValue()))
      return AbstractValue::constant(*Bytes);
  return AbstractValue::symbol(Value);
}

struct ParsedObservation {
  Instruction *Inst = nullptr;
  MemoryRegion Region;
  AccessKind Kind = AccessKind::Read;
  AccessProperty Properties = AccessProperty::None;
};

static ParsedObservation
parsePointerObservation(const Instruction &I, const Value &Ptr,
                        AbstractValue Size, AccessKind Kind,
                        const DataLayout &DL, Align Alignment) {
  AbstractAccess Access =
      AbstractAccess::fromPointerAndSize(Ptr, std::move(Size), DL, Alignment);
  return {const_cast<Instruction *>(&I), MemoryRegion(std::move(Access)), Kind,
          getInstructionProperties(I)};
}

static ParsedObservation
parseSingleInstructionObservation(const Instruction &I, const DataLayout &DL) {
  if (isa<LoadInst, StoreInst, AtomicRMWInst, AtomicCmpXchgInst>(I)) {
    // LLVM knows the pointer, the store size and the alignment of these
    // accesses.
    MemoryLocation Location = MemoryLocation::get(&I);
    if (!Location.Ptr)
      report_fatal_error("memory access instruction has no modeled pointer");
    Align Alignment;
    if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I))
      Alignment = RMW->getAlign();
    else if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I))
      Alignment = CmpXchg->getAlign();
    else
      Alignment = getLoadStoreAlignment(&I);
    AbstractValue Size =
        Location.Size.hasValue() && !Location.Size.isScalable()
            ? AbstractValue::constant(Location.Size.getValue().getFixedValue())
            : AbstractValue::unknown();
    AccessKind Kind = isa<LoadInst>(I)    ? AccessKind::Read
                      : isa<StoreInst>(I) ? AccessKind::Write
                                          : AccessKind::ReadWrite;
    return parsePointerObservation(I, *Location.Ptr, Size, Kind, DL, Alignment);
  }
  if (isa<AnyMemTransferInst>(I))
    report_fatal_error(
        "Observation::fromInstruction cannot represent a memory transfer");
  if (const auto *MI = dyn_cast<AnyMemSetInst>(&I)) {
    if (!MI->getRawDest())
      report_fatal_error("memory access instruction has no modeled pointer");
    return parsePointerObservation(
        I, *MI->getRawDest(), getAccessSize(*MI->getLength()),
        AccessKind::Write, DL, MI->getDestAlign().valueOrOne());
  }
  if (isMaskedMemoryIntrinsic(I)) {
    const auto &II = cast<IntrinsicInst>(I);
    bool IsWrite = II.getIntrinsicID() == Intrinsic::masked_store;
    unsigned PtrOperand = IsWrite ? 1 : 0;
    unsigned MaskOperand = IsWrite ? 2 : 1;
    Type *AccessType = IsWrite ? II.getArgOperand(0)->getType() : II.getType();
    TypeSize ElementStoreSize =
        DL.getTypeStoreSize(cast<VectorType>(AccessType)->getElementType());
    if (ElementStoreSize.isScalable())
      report_fatal_error("masked access has scalable element size");
    AbstractAccess Bounds = AbstractAccess::fromPointerAndSize(
        *II.getArgOperand(PtrOperand), getStoreSize(*AccessType, DL), DL,
        II.getParamAlign(PtrOperand).valueOrOne());
    const Value &Mask = *II.getArgOperand(MaskOperand);
    std::optional<SmallBitVector> ConstantMask = getConstantMask(Mask);
    MaskedRegion Region =
        ConstantMask
            ? MaskedRegion(Bounds, std::move(*ConstantMask),
                           ElementStoreSize.getFixedValue())
            : MaskedRegion(Bounds, Mask, ElementStoreSize.getFixedValue(),
                           /*Comparable=*/!isa<Constant>(Mask));
    return {const_cast<Instruction *>(&I), MemoryRegion(std::move(Region)),
            IsWrite ? AccessKind::Write : AccessKind::Read,
            getInstructionProperties(I)};
  }
  if (!I.mayReadOrWriteMemory())
    report_fatal_error(
        "Observation::fromInstruction expects a memory access instruction");
  report_fatal_error("memory access instruction has no modeled pointer");
}

} // namespace

bool isMaskedMemoryIntrinsic(const Instruction &I) {
  const auto *II = dyn_cast<IntrinsicInst>(&I);
  if (!II)
    return false;
  switch (II->getIntrinsicID()) {
  case Intrinsic::masked_load:
  case Intrinsic::masked_store:
    return true;
  default:
    return false;
  }
}

void emplaceInstructionObservations(ProgramPoint &PP, const Instruction &Anchor,
                                    const DataLayout &DL) {
  if (const auto *Transfer = dyn_cast<AnyMemTransferInst>(&Anchor)) {
    AbstractValue Length = getAccessSize(*Transfer->getLength());
    ParsedObservation Dest = parsePointerObservation(
        Anchor, *Transfer->getRawDest(), Length, AccessKind::Write, DL,
        Transfer->getDestAlign().valueOrOne());
    PP.emplaceObservation(Dest.Inst, std::move(Dest.Region), Dest.Kind,
                          Dest.Properties);
    ParsedObservation Src = parsePointerObservation(
        Anchor, *Transfer->getRawSource(), std::move(Length), AccessKind::Read,
        DL, Transfer->getSourceAlign().valueOrOne());
    PP.emplaceObservation(Src.Inst, std::move(Src.Region), Src.Kind,
                          Src.Properties);
    return;
  }
  ParsedObservation Parsed = parseSingleInstructionObservation(Anchor, DL);
  PP.emplaceObservation(Parsed.Inst, std::move(Parsed.Region), Parsed.Kind,
                        Parsed.Properties);
}

void MemoryUse::set(MemoryObject *NewObject) {
  if (Object == NewObject)
    return;
  removeFromList();
  Object = NewObject;
  if (Object) {
    addToList(&Object->UseList);
    ++Object->NumUses;
  }
}

void MemoryUse::addToList(MemoryUse **List) {
  assert(!Prev && !Next && "MAIR memory use is already linked");
  Next = *List;
  if (Next)
    Next->Prev = &Next;
  Prev = List;
  *Prev = this;
}

void MemoryUse::removeFromList() {
  if (!Prev)
    return;
  *Prev = Next;
  if (Next)
    Next->Prev = Prev;
  --Object->NumUses;
  Object = nullptr;
  Next = nullptr;
  Prev = nullptr;
}

MAIROptimizationConfig
MAIROptimizationConfig::generic(bool DistinguishVolatile) {
  return MAIROptimizationConfig(/*ReadLevel=*/1, /*WriteLevel=*/2,
                                /*ReadWriteLevel=*/3,
                                /*IgnoreAtomic=*/false, DistinguishVolatile);
}

/// ASan checks a volatile access like any other, and prefers keeping cheap
/// inline scalar checks over duplicating out-of-line periodic callbacks across
/// multiple loop exits.
MAIROptimizationConfig MAIROptimizationConfig::forAddressSanitizer() {
  return MAIROptimizationConfig(/*ReadLevel=*/1, /*WriteLevel=*/1,
                                /*ReadWriteLevel=*/1,
                                /*IgnoreAtomic=*/true,
                                /*DistinguishVolatile=*/false,
                                /*AllowMultiExitPeriodic=*/false);
}

/// TSan reports volatile accesses separately only under
/// -ts-distinguish-volatile.
MAIROptimizationConfig
MAIROptimizationConfig::forThreadSanitizer(bool DistinguishVolatile) {
  return generic(DistinguishVolatile);
}

uint8_t MAIROptimizationConfig::getLevel(AccessKind Kind) const {
  switch (Kind) {
  case AccessKind::Read:
    return ReadLevel;
  case AccessKind::Write:
    return WriteLevel;
  case AccessKind::ReadWrite:
    return ReadWriteLevel;
  }
  llvm_unreachable("unknown access kind");
}

void MAIROptimizationConfig::initializeObservation(Observation &Obs) const {
  const AbstractAccess *Contiguous = Obs.getContiguousRegion();
  const MaskedRegion *Masked = Obs.getMaskedRegion();
  const bool IsComparable = (!Contiguous || Contiguous->hasKnownSize()) &&
                            (!Masked || Masked->isComparable());
  const bool KeepVolatile = DistinguishVolatile && Obs.isVolatile();
  const bool CanDelete =
      !KeepVolatile && !Obs.isCallLike() && (IgnoreAtomic || !Obs.isAtomic());
  // TODO: CallLike observations, currently modeled memory intrinsics, should
  // become movable and mergeable. They remain pinned until that is proven.
  const bool CanMerge = CanDelete && IsComparable;
  // A volatile access stays where it is, but its observation may move even
  // when volatile is distinguished.
  const bool CanMove = !Obs.isCallLike() && !Obs.isAtomic();
  Obs.setOptimizationProperties(CanMerge, CanMove, CanDelete,
                                getLevel(Obs.getKind()));
}

namespace {
const MAIROptimizationConfig &getOptimizationConfig(const Observation &Obs) {
  if (const ProgramPoint *PP = Obs.getParent())
    if (const MAIRGraph *Graph = PP->getParent())
      return Graph->getOptimizationConfig();
  static const MAIROptimizationConfig Generic =
      MAIROptimizationConfig::generic();
  return Generic;
}
} // namespace

void Observation::refreshOptimizationProperties() {
  getOptimizationConfig(*this).initializeObservation(*this);
}

void Observation::mergeKind(AccessKind Other) {
  if (Kind != Other)
    Kind = AccessKind::ReadWrite;
  refreshOptimizationProperties();
  if (ProgramPoint *PP = getParent())
    PP->invalidateSort();
}

void Observation::eraseFromParent() {
  ProgramPoint *PP = getParent();
  assert(PP && "observation has no parent");
  PP->erase(*this);
}

const Value *Observation::getBase() const {
  return std::visit([](const auto &R) { return R.getBase(); }, Region);
}

bool Observation::hasConcreteRange() const {
  const AbstractAccess *Location = getContiguousRegion();
  return Location && Location->getOffset().isConstant() &&
         Location->getSize().isConstant();
}

namespace {
bool isDefinedOutside(const Value *V, const Cycle &C) {
  const auto *I = dyn_cast_or_null<Instruction>(V);
  return !I || !C.contains(I->getParent());
}

bool isDefinedOutside(const AbstractValue &V, const Cycle &C) {
  return !V.isSymbol() || isDefinedOutside(V.getSymbol(), C);
}

bool isDefinedOutside(const MAIRScalarExpr &Expr, const Cycle &C) {
  if (!Expr.isValid())
    return true;
  if (Expr.getKind() == MAIRScalarExpr::Kind::LLVMValue)
    return isDefinedOutside(Expr.getLLVMValue(), C);
  if (Expr.getKind() == MAIRScalarExpr::Kind::BackedgeCount)
    return !C.contains(Expr.getLoopHeader());
  return llvm::all_of(Expr.operands(), [&](const MAIRScalarExpr &Operand) {
    return isDefinedOutside(Operand, C);
  });
}

bool isDefinedOutside(const AbstractAccess &Access, const Cycle &C) {
  return isDefinedOutside(Access.getBase(), C) &&
         isDefinedOutside(Access.getOffset(), C) &&
         isDefinedOutside(Access.getSize(), C) &&
         (!Access.hasSizeExpr() || isDefinedOutside(Access.getSizeExpr(), C));
}

bool canMergeObservations(const Observation &LHS, const Observation &RHS) {
  return LHS.getBase() == RHS.getBase() && LHS.isMergeable() &&
         RHS.isMergeable() && LHS.getLevel() == RHS.getLevel();
}

} // namespace

bool Observation::isInvariantIn(const Cycle &C) const {
  if (const AbstractAccess *Access = getContiguousRegion())
    return isDefinedOutside(*Access, C);
  if (const MaskedRegion *Masked = getMaskedRegion())
    return isDefinedOutside(Masked->getBounds(), C) &&
           isDefinedOutside(Masked->getDynamicMask(), C);
  const PeriodicRegion *Periodic = getPeriodicRegion();
  return isDefinedOutside(Periodic->getBase(), C) &&
         isDefinedOutside(Periodic->getStart(), C) &&
         isDefinedOutside(Periodic->getStride(), C) &&
         isDefinedOutside(Periodic->getAccessSize(), C) &&
         isDefinedOutside(Periodic->getTripCount(), C);
}

const BarrierRestriction &Observation::getBarrierRestriction() const {
  return getMemoryObject().getBarrierRestriction(
      getParent()->getParent()->getOptimizationConfig().getBarrierPolicy());
}

bool ProgramPointEdge::isOpenTo(const Observation &Obs) const {
  const Cycle *Iterated = getIteratedCycle();
  return Obs.canCross(getBarrier()) &&
         (!Iterated || Obs.isInvariantIn(*Iterated));
}

ObservationCoverage Observation::covers(const Observation &Other,
                                        ScalarEvolution *SE) const {
  using Coverage = ObservationCoverage;
  // The witness may be pinned. Only the observation being deleted must be
  // deletable, so a retained memset can cover a later ordinary store.
  if (getBase() != Other.getBase() || !Other.isDeletable() ||
      getLevel() < Other.getLevel())
    return {Coverage::None};
  if (isAtomic() != Other.isAtomic() &&
      (!isMergeable() || !Other.isMergeable()))
    return {Coverage::None};
  if (isVolatile() != Other.isVolatile() &&
      getOptimizationConfig(*this).distinguishesVolatile())
    return {Coverage::None};

  if (const auto *ThisAccess = getContiguousRegion()) {
    if (const auto *OtherAccess = Other.getContiguousRegion()) {
      if (ThisAccess->contains(*OtherAccess, SE))
        return {Coverage::Full};
      auto ThisBounds = getConcreteBounds(*ThisAccess);
      auto OtherBounds = getConcreteBounds(*OtherAccess);
      if (ThisBounds && OtherBounds) {
        uint64_t Begin = std::max(ThisBounds->first, OtherBounds->first);
        uint64_t End = std::min(ThisBounds->second, OtherBounds->second);
        if (Begin < End)
          return {Coverage::Partial, Begin, End};
      }
      return {Coverage::None};
    }
    if (const auto *OtherMasked = Other.getMaskedRegion())
      return {ThisAccess->contains(OtherMasked->getBounds(), SE)
                  ? Coverage::Full
                  : Coverage::None};
    return {Coverage::None};
  }
  if (const auto *ThisMasked = getMaskedRegion()) {
    const auto *OtherMasked = Other.getMaskedRegion();
    return {OtherMasked && ThisMasked->contains(*OtherMasked) ? Coverage::Full
                                                              : Coverage::None};
  }
  const auto *ThisPeriodic = getPeriodicRegion();
  const auto *OtherPeriodic = Other.getPeriodicRegion();
  return {ThisPeriodic && OtherPeriodic && *ThisPeriodic == *OtherPeriodic
              ? Coverage::Full
              : Coverage::None};
}

void Observation::retainResidual(Observation &Witness,
                                 AbstractAccess Residual) {
  assert(isDeletable() && !Witness.isPartiallyCovered() &&
         Residual.getBase() == getBase());
  Region = Residual;
  Role = CoverageRole::Residual;
  Witness.Role = CoverageRole::Witness;
  getParent()->invalidateSort();
  Witness.getParent()->invalidateSort();
}

bool Observation::mergeWith(const Observation &Other, ScalarEvolution *SE) {
  // 1. Check base, capability, and coverage-level compatibility.
  if (!canMergeObservations(*this, Other))
    return false;

  // 2. Merge the underlying region and choose provenance order.
  bool PrependOther = false;
  auto CommitMerge = [&](auto Merged, const auto &ThisRegion,
                         const auto &OtherRegion) {
    if (!Merged)
      return false;
    PrependOther = *Merged == OtherRegion && *Merged != ThisRegion;
    Region = std::move(*Merged);
    return true;
  };
  const Instruction *Provenance = getInstruction();
  const DataLayout *DL = Provenance ? &Provenance->getDataLayout() : nullptr;
  MAIRGraph *ExprGraph = nullptr;
  if (ProgramPoint *PP = getParent())
    ExprGraph = PP->getParent();
  if (const auto *ThisAccess = getContiguousRegion()) {
    const auto *OtherAccess = Other.getContiguousRegion();
    if (!OtherAccess ||
        !CommitMerge(
            AbstractAccess::merge(*ThisAccess, *OtherAccess, DL, SE, ExprGraph),
            *ThisAccess, *OtherAccess))
      return false;
  } else if (const auto *ThisMasked = getMaskedRegion()) {
    const auto *OtherMasked = Other.getMaskedRegion();
    if (!OtherMasked ||
        !CommitMerge(MaskedRegion::merge(*ThisMasked, *OtherMasked),
                     *ThisMasked, *OtherMasked))
      return false;
  } else {
    const auto &ThisPeriodic = *getPeriodicRegion();
    const auto *OtherPeriodic = Other.getPeriodicRegion();
    if (!OtherPeriodic ||
        !CommitMerge(
            PeriodicRegion::merge(ThisPeriodic, *OtherPeriodic, DL, ExprGraph),
            ThisPeriodic, *OtherPeriodic))
      return false;
  }

  // 3. Combine source provenance, access properties, and kind.
  if (PrependOther)
    Insts.prepend(Other.getInstructions());
  else
    Insts.append(Other.getInstructions());

  Properties |= Other.Properties;
  mergeKind(Other.Kind);
  return true;
}

bool Observation::mergeContiguous(const Observation &Other,
                                  AbstractAccess Merged) {
  if (!canMergeObservations(*this, Other) || Merged.getBase() != getBase())
    return false;
  const auto *ThisAccess = getContiguousRegion();
  const auto *OtherAccess = Other.getContiguousRegion();
  if (!ThisAccess || !OtherAccess)
    return false;
  const bool PrependOther = Merged == *OtherAccess && Merged != *ThisAccess;
  Region = std::move(Merged);
  if (PrependOther)
    Insts.prepend(Other.getInstructions());
  else
    Insts.append(Other.getInstructions());
  Properties |= Other.Properties;
  mergeKind(Other.Kind);
  return true;
}

bool Observation::mergeInterleaved(ArrayRef<const Observation *> Others) {
  const PeriodicRegion *ThisPeriodic = getPeriodicRegion();
  const Instruction *Provenance = getInstruction();
  ProgramPoint *PP = getParent();
  if (!ThisPeriodic || !Provenance || !PP || !isMergeable())
    return false;
  SmallVector<const PeriodicRegion *, 4> Slices{ThisPeriodic};
  for (const Observation *Other : Others) {
    if (!canMergeObservations(*this, *Other) || !Other->getPeriodicRegion())
      return false;
    Slices.push_back(Other->getPeriodicRegion());
  }
  std::optional<PeriodicRegion> Merged = PeriodicRegion::mergeInterleaved(
      Slices, &Provenance->getDataLayout(), PP->getParent());
  if (!Merged)
    return false;

  // No slice contains another, so the sources are appended in order.
  Region = std::move(*Merged);
  for (const Observation *Other : Others) {
    Insts.append(Other->getInstructions());
    Properties |= Other->Properties;
    if (Kind != Other->Kind)
      Kind = AccessKind::ReadWrite;
  }
  refreshOptimizationProperties();
  PP->invalidateSort();
  return true;
}

DebugLoc Observation::getStableDebugLoc() const {
  for (const Instruction *I : getInstructions())
    if (const DebugLoc &Loc = I->getStableDebugLoc())
      return Loc;
  return DebugLoc();
}

std::string Observation::toString() const { return printToString(*this); }

Observation Observation::fromInstruction(const Instruction &I,
                                         const DataLayout &DL) {
  ParsedObservation Parsed = parseSingleInstructionObservation(I, DL);
  return Observation(Parsed.Inst, std::move(Parsed.Region), Parsed.Kind,
                     Parsed.Properties);
}

void Observation::print(raw_ostream &OS) const {
  OS << "o: " << getAccessKindName(Kind);
  if (isVolatile())
    OS << " volatile";
  if (isAtomic())
    OS << " atomic";
  if (isCallLike())
    OS << " call";
  if (isMasked())
    OS << " masked";
  if (const auto *Access = getContiguousRegion()) {
    OS << " ptr ";
    Access->print(OS);
    OS << ", ";
    if (Access->hasSizeExpr())
      Access->getSizeExpr().print(OS);
    else
      printAbstractValue(OS, Access->getSize());
    if (Access->getAlign() > 1)
      OS << ", align " << Access->getAlign().value();
    return;
  }
  OS << " ";
  if (const MaskedRegion *Masked = getMaskedRegion())
    Masked->print(OS);
  else
    getPeriodicRegion()->print(OS);
}

} // namespace mair
