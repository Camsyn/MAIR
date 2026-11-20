#include "MAIR/MAIR.h"

#include "MAIR/MAIRInternal.h"

#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CheckedArithmetic.h"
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

AbstractValue getAccessSize(const Value &Value) {
  if (const auto *Size = dyn_cast<ConstantInt>(&Value))
    if (std::optional<uint64_t> Bytes = getNonNegativeU64(Size->getValue()))
      return AbstractValue::constant(*Bytes);
  return AbstractValue::symbol(Value);
}

Observation makeObservation(const Instruction &I, const Value &Ptr,
                            AbstractValue Size, AccessKind Kind,
                            const DataLayout &DL, Align Alignment) {
  AbstractAccess Access =
      AbstractAccess::fromPointerAndSize(Ptr, std::move(Size), DL, Alignment);
  Instruction *Inst = const_cast<Instruction *>(&I);
  return Observation(Inst, std::move(Access), Kind,
                     getInstructionProperties(I));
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
                                /*IgnoreAtomic=*/false, DistinguishVolatile,
                                /*AllowRelocation=*/true);
}

/// ASan checks a volatile access like any other.
MAIROptimizationConfig MAIROptimizationConfig::forAddressSanitizer() {
  return MAIROptimizationConfig(/*ReadLevel=*/1, /*WriteLevel=*/1,
                                /*ReadWriteLevel=*/1,
                                /*IgnoreAtomic=*/true,
                                /*DistinguishVolatile=*/false,
                                /*AllowRelocation=*/true);
}

/// TSan reports volatile accesses separately only under
/// -ts-distinguish-volatile.
MAIROptimizationConfig
MAIROptimizationConfig::forThreadSanitizer(bool DistinguishVolatile) {
  return MAIROptimizationConfig(/*ReadLevel=*/1, /*WriteLevel=*/2,
                                /*ReadWriteLevel=*/3,
                                /*IgnoreAtomic=*/false, DistinguishVolatile,
                                /*AllowRelocation=*/true);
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
  // TODO: CallLike observations, currently modeled memory intrinsics, should
  // become movable and mergeable. They remain pinned until that is proven.
  const bool CanMerge = !KeepVolatile && !Obs.isCallLike() &&
                        IsComparable &&
                        (IgnoreAtomic || !Obs.isAtomic());
  // A volatile access stays where it is, but its observation may move even
  // when volatile is distinguished.
  const bool CanMove = AllowRelocation && !Obs.isCallLike() && !Obs.isAtomic();
  const bool CanDelete =
      !KeepVolatile && !Obs.isCallLike() && (IgnoreAtomic || !Obs.isAtomic());
  Obs.setOptimizationProperties(CanMerge, CanMove, CanDelete,
                                getLevel(Obs.getKind()));
}

void Observation::refreshOptimizationProperties() {
  if (ProgramPoint *PP = getParent())
    if (MAIRGraph *Graph = PP->getParent()) {
      Graph->getOptimizationConfig().initializeObservation(*this);
      return;
    }
  MAIROptimizationConfig::generic().initializeObservation(*this);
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

/// Whether the graph holding \p Obs keeps volatile observations apart.
bool distinguishesVolatile(const Observation &Obs) {
  if (const ProgramPoint *PP = Obs.getParent())
    if (const MAIRGraph *Graph = PP->getParent())
      return Graph->getOptimizationConfig().distinguishesVolatile();
  return MAIROptimizationConfig::generic().distinguishesVolatile();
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

unsigned Observation::getBarrierProfile() const {
  return getParent()
      ->getParent()
      ->getOptimizationConfig()
      .getBarrierPolicy()
      .select(getMemoryObject(), getRegion());
}

const Value *Observation::getBoundedAllocationRoot() const {
  const MemoryObject &Object = getMemoryObject();
  return Object.containsRegion(getRegion()) ? Object.getAllocationRoot()
                                            : nullptr;
}

bool Observation::canCross(const BarrierSummary &Barrier) const {
  return Barrier == BarrierKind::None ||
         (Barrier != BarrierKind::Always &&
          !barrierBlocksProfile(Barrier.Profiles, getBarrierProfile()) &&
          (Barrier.LifetimeSlots.empty() ||
           !Barrier.blocksLifetime(getBoundedAllocationRoot())));
}

bool ProgramPointEdge::isOpenTo(const Observation &Obs) const {
  return Obs.canCross(Barrier) && (!Iterated || Obs.isInvariantIn(*Iterated));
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
  if (isVolatile() != Other.isVolatile() && distinguishesVolatile(*this))
    return {Coverage::None};

  if (const auto *ThisAccess = getContiguousRegion()) {
    if (const auto *OtherAccess = Other.getContiguousRegion()) {
      if (ThisAccess->contains(*OtherAccess, SE))
        return {Coverage::Full};
      if (hasConcreteRange() && Other.hasConcreteRange()) {
        uint64_t Start = ThisAccess->getOffset().getConstant();
        uint64_t OtherStart = OtherAccess->getOffset().getConstant();
        auto End =
            checkedAddUnsigned(Start, ThisAccess->getSize().getConstant());
        auto OtherEnd = checkedAddUnsigned(
            OtherStart, OtherAccess->getSize().getConstant());
        if (End && OtherEnd &&
            std::max(Start, OtherStart) < std::min(*End, *OtherEnd))
          return {Coverage::Partial, std::max(Start, OtherStart),
                  std::min(*End, *OtherEnd)};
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

void Observation::retainAsCoverageWitness() {
  if (Role == CoverageRole::Ordinary) {
    Role = CoverageRole::Witness;
    getParent()->invalidateSort();
  }
}

void Observation::retainResidual(Observation &Witness,
                                 AbstractAccess Residual) {
  assert(isDeletable() && !Witness.isPartiallyCovered() &&
         Residual.getBase() == getBase());
  Region = Residual;
  Role = CoverageRole::Residual;
  Witness.retainAsCoverageWitness();
  getParent()->invalidateSort();
}

bool Observation::mergeWith(const Observation &Other, ScalarEvolution *SE) {
  if (getBase() != Other.getBase())
    return false;
  if (!isMergeable() || !Other.isMergeable())
    return false;
  if (getLevel() != Other.getLevel())
    return false;

  bool PrependOther = false;
  const Instruction *Provenance = getInstruction();
  const DataLayout *DL =
      Provenance ? &Provenance->getModule()->getDataLayout() : nullptr;
  MAIRGraph *ExprGraph = nullptr;
  if (ProgramPoint *PP = getParent())
    ExprGraph = PP->getParent();
  if (const auto *ThisAccess = getContiguousRegion()) {
    const auto *OtherAccess = Other.getContiguousRegion();
    if (!OtherAccess)
      return false;
    std::optional<AbstractAccess> Merged =
        AbstractAccess::merge(*ThisAccess, *OtherAccess, DL, SE, ExprGraph);
    if (!Merged)
      return false;
    const bool ThisContainsOther = *Merged == *ThisAccess;
    const bool OtherContainsThis = *Merged == *OtherAccess;
    PrependOther = OtherContainsThis && !ThisContainsOther;
    Region = *Merged;
  } else if (const auto *ThisMasked = getMaskedRegion()) {
    const auto *OtherMasked = Other.getMaskedRegion();
    if (!OtherMasked)
      return false;
    const bool ThisContainsOther = ThisMasked->contains(*OtherMasked);
    const bool OtherContainsThis = OtherMasked->contains(*ThisMasked);
    std::optional<MaskedRegion> Merged =
        MaskedRegion::merge(*ThisMasked, *OtherMasked);
    if (!Merged)
      return false;
    PrependOther = OtherContainsThis && !ThisContainsOther;
    Region = std::move(*Merged);
  } else {
    const auto *ThisPeriodic = getPeriodicRegion();
    const auto *OtherPeriodic = Other.getPeriodicRegion();
    if (!ThisPeriodic || !OtherPeriodic)
      return false;
    std::optional<PeriodicRegion> Merged =
        PeriodicRegion::merge(*ThisPeriodic, *OtherPeriodic, DL, ExprGraph);
    if (!Merged)
      return false;
    PrependOther = *Merged == *OtherPeriodic && *Merged != *ThisPeriodic;
    Region = std::move(*Merged);
  }

  if (PrependOther)
    Insts.insert(Insts.begin(), Other.Insts.begin(), Other.Insts.end());
  else
    Insts.append(Other.Insts);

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
    if (Other->getBase() != getBase() || !Other->isMergeable() ||
        Other->getLevel() != getLevel() || !Other->getPeriodicRegion())
      return false;
    Slices.push_back(Other->getPeriodicRegion());
  }
  std::optional<PeriodicRegion> Merged = PeriodicRegion::mergeInterleaved(
      Slices, &Provenance->getModule()->getDataLayout(), PP->getParent());
  if (!Merged)
    return false;

  // No slice contains another, so the sources are appended in order.
  Region = std::move(*Merged);
  for (const Observation *Other : Others) {
    Insts.append(Other->Insts);
    Properties |= Other->Properties;
    mergeKind(Other->Kind);
  }
  return true;
}

DebugLoc Observation::getStableDebugLoc() const {
  for (const Instruction *I : Insts)
    if (const DebugLoc &Loc = I->getStableDebugLoc())
      return Loc;
  return DebugLoc();
}

std::string Observation::toString() const { return printToString(*this); }

Observation Observation::fromInstruction(const Instruction &I,
                                         const DataLayout &DL) {
  const Value *Ptr = nullptr;
  AbstractValue Size = AbstractValue::unknown();
  AccessKind Kind = AccessKind::Read;
  // The alignment the instruction declares for its pointer.
  Align Alignment;
  if (isa<LoadInst, StoreInst, AtomicRMWInst, AtomicCmpXchgInst>(I)) {
    // LLVM knows the pointer, the store size and the alignment of these
    // accesses.
    MemoryLocation Location = MemoryLocation::get(&I);
    Ptr = Location.Ptr;
    if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I))
      Alignment = RMW->getAlign();
    else if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I))
      Alignment = CmpXchg->getAlign();
    else
      Alignment = getLoadStoreAlignment(&I);
    if (Location.Size.hasValue() && !Location.Size.isScalable())
      Size = AbstractValue::constant(Location.Size.getValue().getFixedValue());
    if (isa<LoadInst>(I))
      Kind = AccessKind::Read;
    else if (isa<StoreInst>(I))
      Kind = AccessKind::Write;
    else
      Kind = AccessKind::ReadWrite;
  } else if (isa<AnyMemTransferInst>(I)) {
    report_fatal_error(
        "Observation::fromInstruction cannot represent a memory transfer");
  } else if (const auto *MI = dyn_cast<AnyMemSetInst>(&I)) {
    Ptr = MI->getRawDest();
    Size = getAccessSize(*MI->getLength());
    Alignment = MI->getDestAlign().valueOrOne();
    Kind = AccessKind::Write;
  } else if (const auto *II = dyn_cast<IntrinsicInst>(&I);
             II && isMaskedMemoryIntrinsic(I)) {
    bool IsWrite = II->getIntrinsicID() == Intrinsic::masked_store;
    unsigned PtrOperand = IsWrite ? 1 : 0;
    unsigned MaskOperand = IsWrite ? 2 : 1;
    Type *AccessType =
        IsWrite ? II->getArgOperand(0)->getType() : II->getType();
    Ptr = II->getArgOperand(PtrOperand);
    Size = getStoreSize(*AccessType, DL);
    Kind = IsWrite ? AccessKind::Write : AccessKind::Read;
    auto *VectorAccessType = cast<VectorType>(AccessType);
    TypeSize ElementStoreSize =
        DL.getTypeStoreSize(VectorAccessType->getElementType());
    if (ElementStoreSize.isScalable())
      report_fatal_error("masked access has scalable element size");
    AbstractAccess Bounds = AbstractAccess::fromPointerAndSize(
        *Ptr, Size, DL, II->getParamAlign(PtrOperand).valueOrOne());
    const Value &Mask = *II->getArgOperand(MaskOperand);
    std::optional<SmallBitVector> ConstantMask = getConstantMask(Mask);
    MaskedRegion Region =
        ConstantMask
            ? MaskedRegion(Bounds, std::move(*ConstantMask),
                           ElementStoreSize.getFixedValue())
            : MaskedRegion(Bounds, Mask, ElementStoreSize.getFixedValue(),
                           /*Comparable=*/!isa<Constant>(Mask));
    Instruction *Inst = const_cast<Instruction *>(&I);
    return Observation(Inst, MemoryRegion(std::move(Region)), Kind,
                       getInstructionProperties(I));
  } else if (I.mayReadFromMemory() && I.mayWriteToMemory()) {
    Kind = AccessKind::ReadWrite;
  } else if (I.mayWriteToMemory()) {
    Kind = AccessKind::Write;
  } else if (!I.mayReadFromMemory()) {
    report_fatal_error(
        "Observation::fromInstruction expects a memory access instruction");
  }

  if (!Ptr)
    report_fatal_error("memory access instruction has no modeled pointer");
  return makeObservation(I, *Ptr, std::move(Size), Kind, DL, Alignment);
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
