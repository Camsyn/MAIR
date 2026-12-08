#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitmaskEnum.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/GraphTraits.h"
#include "llvm/ADT/PointerIntPair.h"
#include "llvm/ADT/PointerUnion.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/ADT/ilist_node.h"
#include "llvm/ADT/iterator.h"
#include "llvm/ADT/iterator_range.h"
#include "llvm/ADT/simple_ilist.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/CycleInfo.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include "MAIR/MAIRBarrierAnalysis.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace mair {
class ProgramPoint;
} // namespace mair

namespace llvm {
class SCEV;

template <> struct PointerLikeTypeTraits<mair::ProgramPoint *> {
  static inline void *getAsVoidPointer(mair::ProgramPoint *P) { return P; }
  static inline mair::ProgramPoint *getFromVoidPointer(void *P) {
    return static_cast<mair::ProgramPoint *>(P);
  }
  static constexpr int NumLowBitsAvailable = 3;
};
} // namespace llvm

namespace mair {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::BasicBlock;
using llvm::cast;
using llvm::DataLayout;
using llvm::DenseMap;
using llvm::DominatorTree;
using llvm::DominatorTreeAnalysis;
using llvm::Error;
using llvm::Expected;
using llvm::Function;
using llvm::FunctionAnalysisManager;
using llvm::ilist_node_with_parent;
using llvm::ilist_parent;
using llvm::Instruction;
using llvm::iterator_range;
using llvm::LoopInfo;
using llvm::make_range;
using llvm::mapped_iterator;
using llvm::PassManager;
using llvm::PostDominatorTree;
using llvm::PostDominatorTreeAnalysis;
using llvm::raw_ostream;
using llvm::raw_string_ostream;
using llvm::simple_ilist;
using llvm::SmallBitVector;
using llvm::SmallPtrSet;
using llvm::SmallVector;
using llvm::SpecificBumpPtrAllocator;
using llvm::StringRef;
using llvm::Type;
using llvm::Value;

class MAIRGraph;
class MAIRVerifier;
class MAIRObservationBackend;
class SimplifyGraphPass;
class Observation;
class MemoryObject;
class MemoryUse;
class ProgramPoint;
class LoopProgramPoint;
class MAIRScalarExpr;
struct MAIRScalarExprNode;
struct MAIRScalarExprOwner;
struct MAIRGraphResources;
struct MAIRInstantiationResult;

enum class AccessKind : uint8_t { Read = 1, Write = 2, ReadWrite = 3 };
/// Orthogonal source semantics. CallLike denotes an access that requires
/// independent call-specific handling, currently a modeled memory intrinsic;
/// it does not classify every access whose LLVM instruction is a CallBase.
enum class AccessProperty : uint8_t {
  None = 0,
  Volatile = 1 << 0,
  Atomic = 1 << 1,
  CallLike = 1 << 2,
  LLVM_MARK_AS_BITMASK_ENUM(CallLike)
};
LLVM_ENABLE_BITMASK_ENUMS_IN_NAMESPACE();

/// Sanitizer-specific legality rules shared by every MAIR optimization pass.
/// Region geometry remains a property of Observation; this configuration
/// controls which semantic distinctions an observer must preserve.
///
/// A volatile access still happens as written; only its observation is subject
/// to optimization. By default a volatile observation is an ordinary one, as
/// in ASan and TSan. With DistinguishVolatile, for a sanitizer that reports
/// volatile accesses separately, a volatile observation is never merged or
/// deleted, and plain and volatile observations never cover each other.
class MAIROptimizationConfig {
  uint8_t ReadLevel = 1;
  uint8_t WriteLevel = 2;
  uint8_t ReadWriteLevel = 3;
  bool IgnoreAtomic = false;
  bool DistinguishVolatile = false;
  bool AllowMultiExitPeriodic = true;
  MAIRBarrierPolicy BarrierPolicy;

  explicit MAIROptimizationConfig(uint8_t ReadLevel, uint8_t WriteLevel,
                                  uint8_t ReadWriteLevel, bool IgnoreAtomic,
                                  bool DistinguishVolatile,
                                  bool AllowMultiExitPeriodic = true)
      : ReadLevel(ReadLevel), WriteLevel(WriteLevel),
        ReadWriteLevel(ReadWriteLevel), IgnoreAtomic(IgnoreAtomic),
        DistinguishVolatile(DistinguishVolatile),
        AllowMultiExitPeriodic(AllowMultiExitPeriodic) {}

public:
  MAIROptimizationConfig() = default;

  static MAIROptimizationConfig generic(bool DistinguishVolatile = false);
  static MAIROptimizationConfig forAddressSanitizer();
  static MAIROptimizationConfig
  forThreadSanitizer(bool DistinguishVolatile = false);

  bool distinguishesVolatile() const { return DistinguishVolatile; }
  bool allowsMultiExitPeriodicSummary() const { return AllowMultiExitPeriodic; }
  void setAllowMultiExitPeriodicSummary(bool Allow) {
    AllowMultiExitPeriodic = Allow;
  }
  void setBarrierPolicy(MAIRBarrierPolicy Policy) { BarrierPolicy = Policy; }
  const MAIRBarrierPolicy &getBarrierPolicy() const { return BarrierPolicy; }
  void setObjectsMayBeCaptured(bool Assume) {
    BarrierPolicy.AssumeCaptured = Assume;
  }
  uint8_t getLevel(AccessKind Kind) const;
  void initializeObservation(Observation &Obs) const;

  /// The number of bytes N from \p Base, the start of an object, that the
  /// sanitizer guarantees never to report an access to, or nothing.
  /// ObjectBoundsEliminationPass deletes an observation whose region provably
  /// lies within [Base, Base + N). Unset, as for every sanitizer by default,
  /// no object is trusted and that pass changes nothing.
  using TrustedObjectSizeFn =
      std::function<std::optional<uint64_t>(const Value &Base)>;
  void setTrustedObjectSize(TrustedObjectSizeFn Fn) {
    TrustedObjectSize = std::move(Fn);
  }
  bool trustsObjects() const { return static_cast<bool>(TrustedObjectSize); }
  std::optional<uint64_t> getTrustedObjectSize(const Value &Base) const {
    if (!TrustedObjectSize)
      return std::nullopt;
    return TrustedObjectSize(Base);
  }

private:
  TrustedObjectSizeFn TrustedObjectSize;
};

/// Dom: the parent runs before the child whenever the child runs.
/// PostDom: the parent runs after the child on every path to a return.
///
/// MAIR assumes that cycles terminate, so that a post-dominator is in fact
/// reached. Without the assumption the witness below would not do:
///
///   header:
///     %early = load i32, ptr %p
///     br i1 %repeat, label %header, label %witness
///   witness:
///     %late = load i32, ptr %p         ; post-dominates header
///     br i1 %finish, label %exit, label %header
///
/// The observation of %late covers the one of %early. If %repeat stays true,
/// control never leaves header and %early goes unobserved. Coverage along
/// PostDom edges and sinking to a loop exit both rest on this assumption, for
/// every sanitizer. A single instruction that may not return, such as a call
/// that may exit or throw, is not assumed away: barrier traits handle it.
enum class PPEdgeKind : uint8_t { Dom, PostDom };

/// The spelling of an edge kind in dumps and diagnostics.
StringRef getEdgeKindName(PPEdgeKind Kind);

class AbstractValue {
public:
  enum class Kind : uint8_t { Unknown, Symbol, Constant };

private:
  using StorageT = std::variant<std::monostate, const Value *, uint64_t>;
  StorageT Storage;

public:
  AbstractValue() = default;
  AbstractValue(uint64_t C) : Storage(C) {}

  static AbstractValue unknown() { return AbstractValue(); }
  static AbstractValue symbol(const Value &V);
  static AbstractValue constant(uint64_t C) { return AbstractValue(C); }

  Kind getKind() const;
  bool isUnknown() const {
    return std::holds_alternative<std::monostate>(Storage);
  }
  bool isSymbol() const {
    return std::holds_alternative<const Value *>(Storage);
  }
  bool isConstant() const { return std::holds_alternative<uint64_t>(Storage); }
  const Value *getSymbol() const {
    assert(isSymbol() && "abstract value is not symbolic");
    return std::get<const Value *>(Storage);
  }
  uint64_t getConstant() const {
    assert(isConstant() && "abstract value is not constant");
    return std::get<uint64_t>(Storage);
  }

  friend bool operator==(const AbstractValue &LHS, const AbstractValue &RHS) {
    return LHS.Storage == RHS.Storage;
  }
  friend bool operator!=(const AbstractValue &LHS, const AbstractValue &RHS) {
    return !(LHS == RHS);
  }
};

/// An immutable handle into a MAIRGraph-owned typed expression arena.
/// Expressions store materializable semantics, never Loop or SCEV objects.
class MAIRScalarExpr {
public:
  enum class Kind : uint8_t {
    Constant,
    LLVMValue,
    Add,
    Mul,
    UDiv,
    Truncate,
    ZeroExtend,
    SignExtend,
    /// The bits of a pointer as an integer of the pointer's width, so that
    /// two pointers can be subtracted.
    PtrToInt,
    /// How often the backedges of the loop headed by a block were taken in
    /// its most recent run, as an unsigned integer. Only meaningful where the
    /// header dominates the use, such as the loop's exit. Materialization
    /// inserts a counter into the header for it (LPOC's count of a loop no
    /// induction variable counts).
    BackedgeCount,
    SMin,
    UMin,
    SMax,
    UMax,
  };

private:
  const MAIRScalarExprNode *Node = nullptr;

  explicit MAIRScalarExpr(const MAIRScalarExprNode &N) : Node(&N) {}

public:
  MAIRScalarExpr() = default;

  bool isValid() const { return Node != nullptr; }
  Kind getKind() const;
  Type *getType() const;
  const APInt &getConstant() const;
  const Value *getLLVMValue() const;
  /// The loop header a BackedgeCount counts the backedges of.
  const BasicBlock *getLoopHeader() const;
  ArrayRef<MAIRScalarExpr> operands() const;
  /// The identity of the expression node, for use as a map key.
  const void *getOpaqueNode() const { return Node; }

  bool operator==(const MAIRScalarExpr &Other) const;
  bool operator!=(const MAIRScalarExpr &Other) const {
    return !(*this == Other);
  }

  /// Conservative unsigned/modular ConstantRange of an integer scalar
  /// expression, memoized per DAG node and refined with local LLVM
  /// ValueTracking bounds when \p DL is provided.
  llvm::ConstantRange computeConstantRange(
      const llvm::DataLayout *DL = nullptr,
      llvm::SmallDenseMap<const void *, llvm::ConstantRange, 8> *Memo =
          nullptr) const;

  void print(raw_ostream &OS, bool Signed = false) const;

private:
  friend class MAIRGraph;
  friend class MAIRVerifier;
  friend struct PeriodicRegion;

  const MAIRScalarExprOwner *getOwner() const;
};

class AbstractAccess {
  const Value *Base = nullptr;
  AbstractValue Offset;
  AbstractValue Size;
  // Valid when the access length is an expression owned by the graph. Size is
  // then unknown.
  MAIRScalarExpr SizeExpr;
  // The alignment known for the first accessed byte, Base + Offset. A fact
  // about the address, not part of which bytes are accessed: operator==
  // ignores it.
  Align Alignment;

public:
  AbstractAccess() = default;
  AbstractAccess(const Value *B, AbstractValue O, AbstractValue S,
                 Align A = Align())
      : Base(B), Offset(O), Size(S), Alignment(A) {}

  const Value *getBase() const { return Base; }
  const AbstractValue &getOffset() const { return Offset; }
  const AbstractValue &getSize() const { return Size; }
  Align getAlign() const { return Alignment; }
  void setAlign(Align A) { Alignment = A; }
  bool hasSizeExpr() const { return SizeExpr.isValid(); }
  bool hasKnownSize() const { return !Size.isUnknown() || hasSizeExpr(); }
  MAIRScalarExpr getSizeExpr() const {
    assert(hasSizeExpr() && "the access length is not an expression");
    return SizeExpr;
  }
  void setSizeExpr(MAIRScalarExpr Expr) {
    SizeExpr = Expr;
    Size = AbstractValue();
  }

  bool hasSameExpressionBounds(const AbstractAccess &Other) const {
    return hasSizeExpr() && Other.hasSizeExpr() && Base == Other.Base &&
           Offset == Other.Offset && SizeExpr == Other.SizeExpr;
  }

  /// Whether every byte of \p Other is a byte of this access. Symbols are
  /// compared as the values they denote at both accesses, as coverage does
  /// (SPEC: the dynamic instances paired by coverage). Two constant-sized
  /// accesses whose offsets are not both constant are compared through the
  /// distance from this start to Other's start: zero for the same offset
  /// symbol, otherwise what \p SE proves constant for their address SCEVs.
  bool contains(const AbstractAccess &Other,
                llvm::ScalarEvolution *SE = nullptr) const;

  /// How getAddressSCEV expresses the base of an access at offset zero. With
  /// any other offset the base is always opaque.
  enum class ZeroOffsetBase : uint8_t {
    /// The base as an opaque SCEVUnknown, so that two accesses to one base
    /// differ by exactly their offsets.
    Opaque,
    /// ScalarEvolution's own expression for the base, which exposes a
    /// recurrence when the base advances in a loop.
    Analyzed,
  };
  /// The SCEV of the first accessed byte, or null if the base or the offset
  /// has no such expression.
  const llvm::SCEV *getAddressSCEV(llvm::ScalarEvolution &SE,
                                   ZeroOffsetBase ZeroOffset) const;

  /// The access of \p Size bytes at \p Ptr, which is known to be aligned to
  /// \p Alignment.
  static AbstractAccess fromPointerAndSize(const Value &Ptr, AbstractValue Size,
                                           const DataLayout &DL,
                                           Align Alignment = Align());
  /// The gap-free union of \p A and \p B if it is one access. Its start is
  /// where the leftmost of them starts, and its alignment the strongest that
  /// either proves for that start: an access D bytes past the start proves
  /// the alignment common to its own and D.
  static std::optional<AbstractAccess>
  merge(const AbstractAccess &A, const AbstractAccess &B,
        const DataLayout *DL = nullptr, llvm::ScalarEvolution *SE = nullptr,
        MAIRGraph *ExprGraph = nullptr);

  bool operator==(const AbstractAccess &Other) const {
    // Size expressions are compared by identity: equal accesses share the
    // node, structurally equal expressions built separately do not.
    return Base == Other.Base && Offset == Other.Offset && Size == Other.Size &&
           SizeExpr.getOpaqueNode() == Other.SizeExpr.getOpaqueNode();
  }
  bool operator!=(const AbstractAccess &Other) const {
    return !(*this == Other);
  }

  void print(raw_ostream &OS) const;
};

/// The index of \p Ptr if it is a GEP with one index that steps \p Base by
/// single bytes, so that the index is the byte offset from \p Base. Null
/// otherwise.
const Value *getByteOffsetIndex(const Value &Ptr, const Value &Base,
                                const DataLayout &DL);

/// Whether an instruction inserted before \p At can use \p V.
bool isValueAvailableAt(const Value &V, const Instruction &At,
                        const DominatorTree &DT);
/// A constant is available everywhere, a symbol where its value is, and an
/// unknown value nowhere.
bool isValueAvailableAt(const AbstractValue &V, const Instruction &At,
                        const DominatorTree &DT);
bool isValueAvailableAt(const MAIRScalarExpr &Expr, const Instruction &At,
                        const DominatorTree &DT, const LoopInfo &LI);

/// A physical placement for one program point. Edge sites remain virtual
/// until instantiate() creates a dedicated CFG block in a later stage.
class ProgramPointSite {
public:
  enum class Kind : uint8_t {
    MemoryInst,
    BasicBlockEntry,
    BasicBlockExit,
    Edge
  };

private:
  Kind SiteKind = Kind::MemoryInst;
  const Instruction *Anchor = nullptr;
  const BasicBlock *From = nullptr;
  const BasicBlock *To = nullptr;

  ProgramPointSite() = default;

public:
  static ProgramPointSite anchored(const Instruction &Anchor, Kind K);
  static ProgramPointSite edge(const BasicBlock &From, const BasicBlock &To);

  Kind getKind() const { return SiteKind; }
  bool isAnchored() const { return SiteKind != Kind::Edge; }
  bool isEdge() const { return SiteKind == Kind::Edge; }
  /// Edge sites are anchored at the source terminator, so this returns the
  /// source block rather than the block created later by materialization.
  const BasicBlock *getBasicBlock() const { return getAnchor().getParent(); }
  const Instruction &getAnchor() const {
    assert(Anchor && "program point site has no anchor");
    return *Anchor;
  }
  const BasicBlock *getEdgeFrom() const { return isEdge() ? From : nullptr; }
  const BasicBlock *getEdgeTo() const { return isEdge() ? To : nullptr; }

  bool operator==(const ProgramPointSite &Other) const {
    return SiteKind == Other.SiteKind && Anchor == Other.Anchor &&
           From == Other.From && To == Other.To;
  }
  bool operator!=(const ProgramPointSite &Other) const {
    return !(*this == Other);
  }

  /// The spelling of a site kind in dumps.
  static StringRef getKindName(Kind K);
  void print(raw_ostream &OS) const;
};

/// Execute the program point observations whenever control reaches its site.
struct AlwaysGuard {
  bool operator==(const AlwaysGuard &) const { return true; }
  bool operator!=(const AlwaysGuard &) const { return false; }
};

/// Execute only if at least one represented source instruction ran. The
/// instruction list has set semantics; storage order is retained for dumps.
class AnyProvenanceExecutedGuard {
  SmallVector<Instruction *, 2> Provenance;
  const BasicBlock *ResetBlock = nullptr;

public:
  AnyProvenanceExecutedGuard() = default;
  explicit AnyProvenanceExecutedGuard(ArrayRef<Instruction *> Instructions)
      : Provenance(Instructions) {}
  AnyProvenanceExecutedGuard(ArrayRef<Instruction *> Instructions,
                             const BasicBlock *Reset)
      : Provenance(Instructions), ResetBlock(Reset) {}

  ArrayRef<Instruction *> getProvenance() const { return Provenance; }
  const BasicBlock *getResetBlock() const { return ResetBlock; }
  bool operator==(const AnyProvenanceExecutedGuard &Other) const;
  bool operator!=(const AnyProvenanceExecutedGuard &Other) const {
    return !(*this == Other);
  }
  /// Print the provenance list as `any(%a, %b)`.
  void print(raw_ostream &OS) const;
};

using ProgramPointGuard = std::variant<AlwaysGuard, AnyProvenanceExecutedGuard>;

/// The bytes touched by Start + i * Stride for 0 <= i < TripCount.
/// Base is only the canonical MemoryObject identity; Start is the complete
/// address of iteration zero. A zero TripCount denotes the empty region.
struct PeriodicRegion {
  const Value *Base = nullptr;
  MAIRScalarExpr Start;
  MAIRScalarExpr Stride;
  MAIRScalarExpr AccessSize;
  MAIRScalarExpr TripCount;
  // The alignment known for the start of every trip, Start + i * Stride. A
  // fact about the addresses, ignored by operator==.
  Align Alignment;

  PeriodicRegion() = default;
  PeriodicRegion(const Value *B, MAIRScalarExpr S, MAIRScalarExpr Step,
                 MAIRScalarExpr Size, MAIRScalarExpr Trips, Align A = Align())
      : Base(B), Start(S), Stride(Step), AccessSize(Size), TripCount(Trips),
        Alignment(A) {}

  const Value *getBase() const { return Base; }
  Align getAlign() const { return Alignment; }
  const MAIRScalarExpr &getStart() const { return Start; }
  const MAIRScalarExpr &getStride() const { return Stride; }
  const MAIRScalarExpr &getAccessSize() const { return AccessSize; }
  const MAIRScalarExpr &getTripCount() const { return TripCount; }

  /// The union of \p A and \p B if it is itself one periodic region: the
  /// same base, stride and trip count, constant access sizes, and starts a
  /// constant distance apart that leaves no gap between the two footprints of
  /// a trip. The union of each trip is then one interval, so the result keeps
  /// the lower start, stride and trip count and widens the access size. A new
  /// size expression is created in \p ExprGraph, which must own both regions.
  /// Each trip starts where the lower region's trip starts, so it keeps the
  /// lower region's alignment, strengthened by what the higher one proves a
  /// constant distance past it.
  static std::optional<PeriodicRegion> merge(const PeriodicRegion &A,
                                             const PeriodicRegion &B,
                                             const DataLayout *DL,
                                             MAIRGraph *ExprGraph);

  /// B.Start - A.Start in bytes if \p B may be another slice of a region
  /// that \p A interleaves into (mergeInterleaved): the same base, access
  /// size, trip count and constant stride S, a constant access size, and
  /// starts a constant distance d with 0 < |d| < |S| apart.
  static std::optional<int64_t> getInterleaveDistance(const PeriodicRegion &A,
                                                      const PeriodicRegion &B,
                                                      const DataLayout &DL);

  /// The union of \p Slices if they are the m >= 2 interleaved slices of one
  /// periodic region: every slice is getInterleaveDistance() from the first,
  /// and the starts are equally spaced by |S| / m. With s0 the lowest start
  /// for a positive stride and the highest one for a negative stride, and
  /// d = S / m, the starts are s0 + k * d for 0 <= k < m. Trip i of slice k
  /// touches s0 + k * d + i * S = s0 + (i * m + k) * d, so the union is the
  /// region starting at s0 with stride d, the same access size and m times
  /// the trips. The trip count is widened so that the product cannot wrap.
  /// New expressions are created in \p ExprGraph, which must own every slice.
  /// A trip of the union is a trip of some slice, so the union knows the
  /// weakest alignment of the slices.
  static std::optional<PeriodicRegion>
  mergeInterleaved(ArrayRef<const PeriodicRegion *> Slices,
                   const DataLayout *DL, MAIRGraph *ExprGraph);

  bool operator==(const PeriodicRegion &Other) const {
    return Base == Other.Base && Start == Other.Start &&
           Stride == Other.Stride && AccessSize == Other.AccessSize &&
           TripCount == Other.TripCount;
  }
  bool operator!=(const PeriodicRegion &Other) const {
    return !(*this == Other);
  }

  void print(raw_ostream &OS) const;
};

/// A fixed-width vector footprint whose active lanes are selected by a mask.
/// Constant masks are normalized into bits; dynamic masks retain their SSA
/// value and are comparable only when that identity is shared.
class MaskedRegion {
  AbstractAccess Bounds;
  const Value *DynamicMask = nullptr;
  SmallBitVector ConstantMask;
  uint64_t ElementSize = 0;
  bool IsConstant = false;
  bool IsComparable = true;

public:
  MaskedRegion() = default;
  MaskedRegion(AbstractAccess B, const Value &Mask, uint64_t ElementBytes,
               bool Comparable = true);
  MaskedRegion(AbstractAccess B, SmallBitVector Mask, uint64_t ElementBytes);

  const Value *getBase() const { return Bounds.getBase(); }
  const AbstractAccess &getBounds() const { return Bounds; }
  const Value *getDynamicMask() const { return DynamicMask; }
  const SmallBitVector &getConstantMask() const { return ConstantMask; }
  uint64_t getElementSize() const { return ElementSize; }
  unsigned getNumLanes() const;
  bool isConstantMask() const { return IsConstant; }
  bool isComparable() const { return IsComparable && Bounds.hasKnownSize(); }

  bool contains(const MaskedRegion &Other) const;
  static std::optional<MaskedRegion> merge(const MaskedRegion &A,
                                           const MaskedRegion &B);

  bool operator==(const MaskedRegion &Other) const;
  bool operator!=(const MaskedRegion &Other) const { return !(*this == Other); }
  void print(raw_ostream &OS) const;
};

/// A contiguous, masked, or explicitly periodic memory-access region.
using MemoryRegion = std::variant<AbstractAccess, MaskedRegion, PeriodicRegion>;

class ProgramPointEdge {
  friend class MAIRGraph;

  // ProgramPoint and llvm::Cycle are at least 8-byte aligned (3 low bits).
  // Pack the 3-bit BarrierCause mask with Node and (PPEdgeKind | Fact) with
  // Iterated so every edge fits in two pointer words (16 bytes on 64-bit).
  llvm::PointerIntPair<ProgramPoint *, 3, uint8_t> NodeAndCauses;
  llvm::PointerIntPair<const llvm::Cycle *, 2, uint8_t> IteratedAndFlags;

  static constexpr uint8_t KindBit = 1 << 0;
  static constexpr uint8_t FactBit = 1 << 1;

  static uint8_t encodeCauses(BarrierCause Causes) {
    return static_cast<uint8_t>(Causes) & 0x7u;
  }
  static uint8_t encodeFlags(PPEdgeKind Kind, bool Fact) {
    return (Kind == PPEdgeKind::PostDom ? KindBit : 0u) | (Fact ? FactBit : 0u);
  }

  void setBarrier(const BarrierSummary &Barrier) {
    NodeAndCauses.setInt(encodeCauses(Barrier.getCauses()));
    IteratedAndFlags.setInt(encodeFlags(getKind(), Barrier.hasFact()));
  }
  void setIteratedCycle(const llvm::Cycle *IteratedCycle) {
    IteratedAndFlags.setPointer(IteratedCycle);
  }

public:
  ProgramPointEdge() = default;
  ProgramPointEdge(ProgramPoint &N, PPEdgeKind K,
                   const llvm::Cycle *IteratedCycle = nullptr,
                   const BarrierSummary &Barrier = {})
      : NodeAndCauses(&N, encodeCauses(Barrier.getCauses())),
        IteratedAndFlags(IteratedCycle, encodeFlags(K, Barrier.hasFact())) {}

  ProgramPoint &getNode() const {
    ProgramPoint *Node = NodeAndCauses.getPointer();
    assert(Node && "MAIR program point edge has no endpoint");
    return *Node;
  }
  PPEdgeKind getKind() const {
    return (IteratedAndFlags.getInt() & KindBit) ? PPEdgeKind::PostDom
                                                 : PPEdgeKind::Dom;
  }
  BarrierSummary getBarrier() const {
    return BarrierSummary(static_cast<BarrierCause>(NodeAndCauses.getInt()),
                          (IteratedAndFlags.getInt() & FactBit) != 0);
  }
  bool isDom() const { return getKind() == PPEdgeKind::Dom; }
  bool isPostDom() const { return getKind() == PPEdgeKind::PostDom; }
  /// The outermost cycle of which another iteration may start between the
  /// post-dominated program point and its post-dominator; null if there is
  /// none, and always null on a Dom edge. A value defined in that cycle may
  /// differ at the two ends, so only observations that are invariant in the
  /// cycle may be related along the edge. See iteratedCycleBetween() in
  /// MAIRGraphBuilder.cpp for the example and the reasoning.
  const llvm::Cycle *getIteratedCycle() const {
    return IteratedAndFlags.getPointer();
  }
  /// Whether the cycle and barrier on this edge allow relating \p Obs.
  bool isOpenTo(const Observation &Obs) const;
};
static_assert(sizeof(ProgramPointEdge) == 2 * sizeof(void *),
              "ProgramPointEdge should fit in two pointer words");

/// The operand edge from an Observation user to a MemoryObject, analogous to
/// llvm::Use. It maintains the object's intrusive use-list.
class MemoryUse {
  friend class Observation;
  friend class MAIRGraph;

  MemoryObject *Object = nullptr;
  MemoryUse *Next = nullptr;
  MemoryUse **Prev = nullptr;
  Observation *Parent = nullptr;

public:
  MemoryUse() = default;
  explicit MemoryUse(Observation &P) : Parent(&P) {}
  ~MemoryUse() { set(nullptr); }

  MemoryUse(const MemoryUse &) = delete;
  MemoryUse &operator=(const MemoryUse &) = delete;
  MemoryUse(MemoryUse &&) = delete;
  MemoryUse &operator=(MemoryUse &&) = delete;

  MemoryObject *get() const { return Object; }
  Observation *getUser() const { return Parent; }
  MemoryUse *getNext() const { return Next; }

private:
  void set(MemoryObject *NewObject);
  void addToList(MemoryUse **List);
  void removeFromList();
};

template <class UseT> class MemoryUseIterator {
  UseT *Use = nullptr;

public:
  using iterator_category = std::forward_iterator_tag;
  using value_type = std::remove_const_t<UseT>;
  using difference_type = std::ptrdiff_t;
  using pointer = UseT *;
  using reference = UseT &;

  MemoryUseIterator() = default;
  explicit MemoryUseIterator(UseT *U) : Use(U) {}

  reference operator*() const { return *Use; }
  pointer operator->() const { return Use; }
  MemoryUseIterator &operator++() {
    Use = Use->getNext();
    return *this;
  }
  MemoryUseIterator operator++(int) {
    MemoryUseIterator Tmp = *this;
    ++*this;
    return Tmp;
  }
  bool operator==(const MemoryUseIterator &Other) const {
    return Use == Other.Use;
  }
  bool operator!=(const MemoryUseIterator &Other) const {
    return !(*this == Other);
  }
};

struct MemoryUseToUser {
  Observation &operator()(MemoryUse &Use) const { return *Use.getUser(); }
  const Observation &operator()(const MemoryUse &Use) const {
    return *Use.getUser();
  }
};

/// A graph-owned wrapper for one LLVM base pointer, analogous to llvm::Value.
/// Memory observations referring to the base are reachable through its
/// use-list.
class MemoryObject {
  friend class MemoryUse;

  const Value *Base = nullptr;
  const Value *AllocationRoot = nullptr;
  const llvm::TargetLibraryInfo *TLI = nullptr;
  unsigned ID = 0;
  unsigned NumUses = 0;
  mutable std::optional<bool> MayBeCaptured;
  mutable std::optional<BarrierRestriction> Restriction;
  MemoryUse *UseList = nullptr;

public:
  using use_iterator = MemoryUseIterator<MemoryUse>;
  using const_use_iterator = MemoryUseIterator<const MemoryUse>;
  using user_iterator = mapped_iterator<use_iterator, MemoryUseToUser>;
  using const_user_iterator =
      mapped_iterator<const_use_iterator, MemoryUseToUser>;

  /// Where the object lives, by its allocation root: the single alloca,
  /// global variable or allocation call that the base is based on.
  enum class Kind { Stack, Heap, Global, Unknown };
  MemoryObject(const Value &B, unsigned ID, bool AssumeCaptured,
               const llvm::TargetLibraryInfo *TLI = nullptr);
  ~MemoryObject() {
    assert(use_empty() && "destroying a MAIR memory object with uses");
  }

  MemoryObject(const MemoryObject &) = delete;
  MemoryObject &operator=(const MemoryObject &) = delete;
  MemoryObject(MemoryObject &&) = delete;
  MemoryObject &operator=(MemoryObject &&) = delete;

  const Value *getBase() const { return Base; }
  /// Creation order within the graph. Passes that need an order over memory
  /// objects use this rather than addresses, which vary between runs.
  unsigned getID() const { return ID; }
  Kind getKind() const;
  /// The allocation root, or null if the kind is Unknown.
  const Value *getAllocationRoot() const { return AllocationRoot; }
  bool mayBeCaptured() const;
  /// The barriers this object cannot cross under \p Policy. It ignores Sync
  /// if no other thread can reach it, Free if it is not on the heap, and the
  /// causes the sanitizer adds; a lifetime marker restricts it only if it
  /// may lie in the marked slot. All objects of a graph share one policy, so
  /// the answer is computed once.
  const BarrierRestriction &
  getBarrierRestriction(const MAIRBarrierPolicy &Policy) const;
  /// Whether \p Barrier leaves what a sanitizer observes about this object
  /// unchanged.
  bool canCross(const BarrierSummary &Barrier,
                const MAIRBarrierPolicy &Policy) const {
    return getBarrierRestriction(Policy).admits(Barrier);
  }
  bool use_empty() const { return UseList == nullptr; }
  unsigned getNumUses() const { return NumUses; }

  use_iterator use_begin() { return use_iterator(UseList); }
  use_iterator use_end() { return use_iterator(); }
  const_use_iterator use_begin() const { return const_use_iterator(UseList); }
  const_use_iterator use_end() const { return const_use_iterator(); }
  auto uses() { return make_range(use_begin(), use_end()); }
  auto uses() const { return make_range(use_begin(), use_end()); }

  user_iterator user_begin() {
    return user_iterator(use_begin(), MemoryUseToUser());
  }
  user_iterator user_end() {
    return user_iterator(use_end(), MemoryUseToUser());
  }
  const_user_iterator user_begin() const {
    return const_user_iterator(use_begin(), MemoryUseToUser());
  }
  const_user_iterator user_end() const {
    return const_user_iterator(use_end(), MemoryUseToUser());
  }
  auto users() { return make_range(user_begin(), user_end()); }
  auto users() const { return make_range(user_begin(), user_end()); }
};

template <class NodeT> class ProgramPointEdgeIterator {
  ArrayRef<ProgramPointEdge>::iterator It = nullptr;

public:
  using iterator_category = std::forward_iterator_tag;
  using value_type = NodeT *;
  using difference_type = std::ptrdiff_t;
  using pointer = NodeT **;
  using reference = NodeT *;

  ProgramPointEdgeIterator() = default;
  explicit ProgramPointEdgeIterator(ArrayRef<ProgramPointEdge>::iterator I)
      : It(I) {}

  reference operator*() const { return &It->getNode(); }
  ProgramPointEdgeIterator &operator++() {
    ++It;
    return *this;
  }
  ProgramPointEdgeIterator operator++(int) {
    ProgramPointEdgeIterator Tmp = *this;
    ++*this;
    return Tmp;
  }
  bool operator==(const ProgramPointEdgeIterator &Other) const {
    return It == Other.It;
  }
  bool operator!=(const ProgramPointEdgeIterator &Other) const {
    return !(*this == Other);
  }

  PPEdgeKind getKind() const { return It->getKind(); }
};

/// Partial carries the intersection in half-open byte offsets from the base.
struct ObservationCoverage {
  enum Kind { None, Full, Partial } State;
  uint64_t Begin = 0, End = 0;

  bool isFull() const { return State == Full; }
};

/// An identity-bearing memory observation (o), owned by one ProgramPoint.
class Observation final
    : public ilist_node_with_parent<Observation, ProgramPoint,
                                    ilist_parent<ProgramPoint>> {
  /// Compact provenance storage: stores the common single non-null Instruction*
  /// inline in one pointer word and spills multi-source or null-element lists.
  class ProvenanceList {
    using VecTy = SmallVector<Instruction *, 4>;
    llvm::PointerUnion<Instruction *, VecTy *> Val;

  public:
    ProvenanceList() = default;
    explicit ProvenanceList(ArrayRef<Instruction *> Elts) {
      if (Elts.empty())
        return;
      if (Elts.size() == 1 && Elts[0] != nullptr) {
        Val = Elts[0];
        return;
      }
      Val = new VecTy(Elts.begin(), Elts.end());
    }
    ~ProvenanceList() {
      if (auto *V = llvm::dyn_cast_if_present<VecTy *>(Val))
        delete V;
    }
    ProvenanceList(const ProvenanceList &) = delete;
    ProvenanceList &operator=(const ProvenanceList &) = delete;

    ArrayRef<Instruction *> slice() const {
      if (Val.isNull())
        return {};
      if (llvm::isa<Instruction *>(Val))
        return ArrayRef<Instruction *>(Val.getAddrOfPtr1(), 1);
      return *llvm::cast<VecTy *>(Val);
    }
    const Instruction *front() const {
      ArrayRef<Instruction *> S = slice();
      return S.empty() ? nullptr : S.front();
    }
    void append(ArrayRef<Instruction *> More) {
      if (More.empty())
        return;
      if (Val.isNull()) {
        if (More.size() == 1 && More[0] != nullptr)
          Val = More[0];
        else
          Val = new VecTy(More.begin(), More.end());
        return;
      }
      if (llvm::isa<Instruction *>(Val)) {
        auto *V = new VecTy();
        V->reserve(1 + More.size());
        V->push_back(llvm::cast<Instruction *>(Val));
        V->append(More.begin(), More.end());
        Val = V;
        return;
      }
      auto *V = llvm::cast<VecTy *>(Val);
      if (More.data() >= V->begin() && More.data() < V->end()) {
        VecTy Copy(More.begin(), More.end());
        V->append(Copy.begin(), Copy.end());
        return;
      }
      V->append(More.begin(), More.end());
    }
    void prepend(ArrayRef<Instruction *> More) {
      if (More.empty())
        return;
      if (Val.isNull()) {
        append(More);
        return;
      }
      if (llvm::isa<Instruction *>(Val)) {
        auto *V = new VecTy();
        V->reserve(More.size() + 1);
        V->append(More.begin(), More.end());
        V->push_back(llvm::cast<Instruction *>(Val));
        Val = V;
        return;
      }
      auto *V = llvm::cast<VecTy *>(Val);
      if (More.data() >= V->begin() && More.data() < V->end()) {
        VecTy Copy(More.begin(), More.end());
        V->insert(V->begin(), Copy.begin(), Copy.end());
        return;
      }
      V->insert(V->begin(), More.begin(), More.end());
    }
  };

  ProvenanceList Insts;
  MemoryRegion Region;
  AccessKind Kind = AccessKind::Read;
  AccessProperty Properties = AccessProperty::None;
  bool Mergeable = true;
  bool Movable = true;
  bool Deletable = true;
  enum class CoverageRole : uint8_t { Ordinary, Witness, Residual };
  CoverageRole Role = CoverageRole::Ordinary;
  uint8_t Level = 1;
  bool ArenaAllocated = false;
  /// Fixed base operand, analogous to a single llvm::User operand.
  MemoryUse BaseUse;

  struct UninitializedTag {};
  Observation(UninitializedTag, ArrayRef<Instruction *> I, MemoryRegion &&R,
              AccessKind K, AccessProperty P, CoverageRole CR, bool InArena)
      : Insts(I), Region(std::move(R)), Kind(K), Properties(P), Role(CR),
        ArenaAllocated(InArena), BaseUse(*this) {}

public:
  Observation() = default;
  Observation(ArrayRef<Instruction *> I, AbstractAccess A, AccessKind K,
              AccessProperty P = AccessProperty::None)
      : Observation(I, MemoryRegion(std::move(A)), K, P) {}
  Observation(ArrayRef<Instruction *> I, MemoryRegion R, AccessKind K,
              AccessProperty P = AccessProperty::None)
      : Insts(I), Region(std::move(R)), Kind(K), Properties(P), BaseUse(*this) {
    MAIROptimizationConfig::generic().initializeObservation(*this);
  }

  Observation(const Observation &) = delete;
  Observation &operator=(const Observation &) = delete;
  Observation(Observation &&) = delete;
  Observation &operator=(Observation &&) = delete;

  ArrayRef<Instruction *> getInstructions() const { return Insts.slice(); }
  const Instruction *getInstruction() const { return Insts.front(); }
  /// First non-empty stable debug location among the original accesses, in
  /// `Insts` order. Empty when none of them has one.
  llvm::DebugLoc getStableDebugLoc() const;
  const MemoryRegion &getRegion() const { return Region; }
  const AbstractAccess *getContiguousRegion() const {
    return std::get_if<AbstractAccess>(&Region);
  }
  void setContiguousAlignment(Align Alignment) {
    std::get<AbstractAccess>(Region).setAlign(Alignment);
  }
  const PeriodicRegion *getPeriodicRegion() const {
    return std::get_if<PeriodicRegion>(&Region);
  }
  const MaskedRegion *getMaskedRegion() const {
    return std::get_if<MaskedRegion>(&Region);
  }
  bool isContiguous() const {
    return std::holds_alternative<AbstractAccess>(Region);
  }
  bool isPeriodic() const {
    return std::holds_alternative<PeriodicRegion>(Region);
  }
  MemoryObject &getMemoryObject() {
    assert(BaseUse.get() && "MAIR observation has no memory object");
    return *BaseUse.get();
  }
  const MemoryObject &getMemoryObject() const {
    assert(BaseUse.get() && "MAIR observation has no memory object");
    return *BaseUse.get();
  }
  const MemoryUse &getBaseUse() const { return BaseUse; }
  /// The barriers the memory object of this observation cannot cross under
  /// the policy of its graph.
  const BarrierRestriction &getBarrierRestriction() const;
  bool canCross(const BarrierSummary &Barrier) const {
    return getBarrierRestriction().admits(Barrier);
  }
  const Value *getBase() const;
  AccessKind getKind() const { return Kind; }
  bool isRead() const { return Kind == AccessKind::Read; }
  bool isWrite() const { return Kind == AccessKind::Write; }
  bool isReadWrite() const { return Kind == AccessKind::ReadWrite; }
  AccessProperty getProperties() const { return Properties; }
  bool hasProperty(AccessProperty Property) const {
    return any(Properties & Property);
  }
  bool isVolatile() const { return hasProperty(AccessProperty::Volatile); }
  bool isAtomic() const { return hasProperty(AccessProperty::Atomic); }
  bool isCallLike() const { return hasProperty(AccessProperty::CallLike); }
  bool isMasked() const { return getMaskedRegion() != nullptr; }

  bool isMergeable() const {
    return Mergeable && Role == CoverageRole::Ordinary;
  }
  bool isMovable() const { return Movable && Role == CoverageRole::Ordinary; }
  bool isDeletable() const {
    return Deletable && Role == CoverageRole::Ordinary;
  }
  bool isPartiallyCovered() const { return Role == CoverageRole::Residual; }
  uint8_t getLevel() const { return Level; }

  /// Capabilities and level are fixed by the graph configuration when the
  /// observation is registered. Coverage requires LHS level >= RHS level, while
  /// merging requires equal levels. \p SE, if given, lets contiguous regions
  /// cover at a constant distance (AbstractAccess::contains).
  ObservationCoverage covers(const Observation &Other,
                             llvm::ScalarEvolution *SE = nullptr) const;
  void retainResidual(Observation &Witness, AbstractAccess Residual);
  bool mergeWith(const Observation &Other, llvm::ScalarEvolution *SE = nullptr);
  bool mergeContiguous(const Observation &Other, AbstractAccess Merged);
  /// Merge \p Others into this periodic observation if together they are the
  /// interleaved slices of one periodic region
  /// (PeriodicRegion::mergeInterleaved). Their sources are appended in order.
  bool mergeInterleaved(ArrayRef<const Observation *> Others);
  void mergeKind(AccessKind Other);
  void eraseFromParent();

  bool hasConcreteRange() const;
  /// Whether no value the region refers to is defined in \p C, so that the
  /// region denotes the same bytes in every iteration of \p C.
  bool isInvariantIn(const llvm::Cycle &C) const;
  static Observation fromInstruction(const Instruction &I,
                                     const DataLayout &DL);

  std::string toString() const;
  void print(raw_ostream &OS) const;

private:
  friend class MAIRGraph;
  friend class MAIROptimizationConfig;
  friend class ProgramPoint;

  void setOptimizationProperties(bool CanMerge, bool CanMove, bool CanDelete,
                                 uint8_t AccessLevel) {
    Mergeable = CanMerge;
    Movable = CanMove;
    Deletable = CanDelete;
    Level = AccessLevel;
  }
  void refreshOptimizationProperties();
  void setMemoryObject(MemoryObject *Object) { BaseUse.set(Object); }
  void clearMemoryObject() { BaseUse.set(nullptr); }
};

/// A program point (PP) owns a site, a guard, and a list of observations.
/// Like a BasicBlock containing Instructions, this models containment only.
class ProgramPoint : public ilist_node_with_parent<ProgramPoint, MAIRGraph,
                                                   ilist_parent<MAIRGraph>> {
public:
  enum class Kind : uint8_t { Ordinary, Loop };
  using SiteKind = ProgramPointSite::Kind;
  using ObservationListType =
      simple_ilist<Observation, ilist_parent<ProgramPoint>>;
  using iterator = ObservationListType::iterator;
  using const_iterator = ObservationListType::const_iterator;
  using ObservationComparator = bool (*)(const Observation &,
                                         const Observation &);
  using EdgeListType = SmallVector<ProgramPointEdge, 2>;

private:
  friend class Observation;

  mutable std::string Name;
  unsigned DefaultNameID = ~0u;
  Kind PointKind = Kind::Ordinary;
  ProgramPointSite Site;
  ProgramPointGuard Guard = AlwaysGuard{};
  /// Observations are heap-allocated and owned by the list they are in.
  ObservationListType Observations;
  EdgeListType Children;
  EdgeListType Parents;
  SmallPtrSet<const BasicBlock *, 2> RepresentedBlocks;
  unsigned NumObservations = 0;
  bool Sorted = true;
  ObservationComparator SortedWith = nullptr;

  void invalidateSort() { Sorted = false; }

public:
  ProgramPoint(StringRef N, const Instruction &Anchor,
               SiteKind K = SiteKind::MemoryInst);
  ProgramPoint(StringRef N, ProgramPointSite S, ProgramPointGuard G);
  ~ProgramPoint();

  ProgramPoint(const ProgramPoint &) = delete;
  ProgramPoint &operator=(const ProgramPoint &) = delete;
  ProgramPoint(ProgramPoint &&) = delete;
  ProgramPoint &operator=(ProgramPoint &&) = delete;

  StringRef getName() const;
  Kind getKind() const { return PointKind; }
  bool isLoopProgramPoint() const { return PointKind == Kind::Loop; }
  const ProgramPointSite &getSite() const { return Site; }
  const ProgramPointGuard &getGuard() const { return Guard; }
  const BasicBlock *getBasicBlock() const { return Site.getBasicBlock(); }
  const Instruction &getAnchor() const { return Site.getAnchor(); }
  const BasicBlock *getEdgeFrom() const { return Site.getEdgeFrom(); }
  const BasicBlock *getEdgeTo() const { return Site.getEdgeTo(); }
  SiteKind getSiteKind() const { return Site.getKind(); }

  bool isMemoryInstSite() const {
    return getSiteKind() == SiteKind::MemoryInst;
  }
  bool isBasicBlockEntrySite() const {
    return getSiteKind() == SiteKind::BasicBlockEntry;
  }
  bool isBasicBlockExitSite() const {
    return getSiteKind() == SiteKind::BasicBlockExit;
  }
  bool isEdgeSite() const { return Site.isEdge(); }
  bool hasAlwaysGuard() const {
    return std::holds_alternative<AlwaysGuard>(Guard);
  }
  bool hasExecutionGuard() const {
    return std::holds_alternative<AnyProvenanceExecutedGuard>(Guard);
  }
  bool representsBlock(const BasicBlock &Block) const {
    return RepresentedBlocks.contains(&Block);
  }

  const ObservationListType &observations() const { return Observations; }
  ArrayRef<ProgramPointEdge> children() const { return Children; }
  ArrayRef<ProgramPointEdge> parents() const { return Parents; }
  iterator begin() { return Observations.begin(); }
  iterator end() { return Observations.end(); }
  const_iterator begin() const { return Observations.begin(); }
  const_iterator end() const { return Observations.end(); }
  bool empty() const { return NumObservations == 0; }
  unsigned size() const { return NumObservations; }
  /// The edge of \p Kind to child or parent \p PP; null if there is none.
  const ProgramPointEdge *findChild(const ProgramPoint &PP,
                                    PPEdgeKind Kind) const;
  const ProgramPointEdge *findParent(const ProgramPoint &PP,
                                     PPEdgeKind Kind) const;
  bool hasChild(const ProgramPoint &PP, PPEdgeKind Kind) const {
    return findChild(PP, Kind) != nullptr;
  }
  bool hasParent(const ProgramPoint &PP, PPEdgeKind Kind) const {
    return findParent(PP, Kind) != nullptr;
  }
  /// Merging preserves execution semantics only for equal guards and equal
  /// anchored kinds, or for program points on the exact same CFG edge.
  bool hasCompatibleMergeSemantics(const ProgramPoint &Other) const;

  Observation &addObservation(const Observation &A);
  /// Normalize observation order. MAIR analyses must not depend on list order.
  void sort(ObservationComparator Compare);
  iterator erase(iterator It);
  iterator erase(Observation &Obs);
  void mergeObservationsFrom(const ProgramPoint &Other);

  std::string toString() const;
  void print(raw_ostream &OS) const;

private:
  friend class MAIRGraph;
  friend class MAIRVerifier;
  friend class LoopProgramPoint;
  friend void emplaceInstructionObservations(ProgramPoint &PP,
                                             const Instruction &Anchor,
                                             const DataLayout &DL);

  struct ObservationDisposer {
    void operator()(Observation *Obs) const;
  };
  Observation &emplaceObservation(
      ArrayRef<Instruction *> Insts, MemoryRegion &&R, AccessKind K,
      AccessProperty P,
      Observation::CoverageRole Role = Observation::CoverageRole::Ordinary);

  ProgramPoint(unsigned DefaultID, const Instruction &Anchor,
               SiteKind K = SiteKind::MemoryInst);
  ProgramPoint(unsigned DefaultID, ProgramPointSite S, ProgramPointGuard G);

  static ObservationListType ProgramPoint::*getSublistAccess(Observation *) {
    return &ProgramPoint::Observations;
  }
  /// Move every observation of \p Other, which belongs to the same graph, to
  /// the front of this list. The observations keep their identity and order.
  void takeObservationsFrom(ProgramPoint &Other);
};
static_assert(alignof(ProgramPoint) >= 8,
              "ProgramPoint pointer tagging requires 8-byte alignment");

class LoopProgramPoint final : public ProgramPoint {
public:
  enum class BoundaryKind : uint8_t { LoopPreheader, LoopExit };

private:
  BoundaryKind Boundary;
  MAIRGraph *Body = nullptr;

public:
  LoopProgramPoint(StringRef Name, ProgramPointSite Site, BoundaryKind Kind,
                   MAIRGraph &LoopGraph);
  LoopProgramPoint(unsigned DefaultID, ProgramPointSite Site, BoundaryKind Kind,
                   MAIRGraph &LoopGraph);
  BoundaryKind getBoundaryKind() const { return Boundary; }
  bool isLoopPreheader() const {
    return Boundary == BoundaryKind::LoopPreheader;
  }
  bool isLoopExit() const { return Boundary == BoundaryKind::LoopExit; }
  MAIRGraph &getLoopGraph() { return *Body; }
  const MAIRGraph &getLoopGraph() const { return *Body; }
  static bool classof(const ProgramPoint *PP) {
    return PP->isLoopProgramPoint();
  }
};

class MAIRGraph final {
  friend class MAIRVerifier;
  friend class ProgramPoint;
  friend class SimplifyGraphPass;

public:
  using ProgramPointListType =
      simple_ilist<ProgramPoint, ilist_parent<MAIRGraph>>;
  using iterator = ProgramPointListType::iterator;
  using const_iterator = ProgramPointListType::const_iterator;

private:
  enum class State : uint8_t { Live, ConsumedByInstantiation, MovedFrom };

  struct FunctionAnalysisState {
    std::unique_ptr<DominatorTree> OwnedDT;
    std::unique_ptr<PostDominatorTree> OwnedPDT;
    std::unique_ptr<LoopInfo> OwnedLI;
    // Always owned: edges point into it.
    std::unique_ptr<llvm::CycleInfo> Cycles;
    const DominatorTree *DT = nullptr;
    const PostDominatorTree *PDT = nullptr;
    const LoopInfo *LI = nullptr;

    void bind(const DominatorTree &NewDT, const PostDominatorTree &NewPDT,
              const LoopInfo &NewLI) {
      DT = &NewDT;
      PDT = &NewPDT;
      LI = &NewLI;
    }
    void takeOwnership(DominatorTree &&NewDT, PostDominatorTree &&NewPDT,
                       LoopInfo &&NewLI) {
      OwnedDT = std::make_unique<DominatorTree>(std::move(NewDT));
      OwnedPDT = std::make_unique<PostDominatorTree>(std::move(NewPDT));
      OwnedLI = std::make_unique<LoopInfo>(std::move(NewLI));
      bind(*OwnedDT, *OwnedPDT, *OwnedLI);
    }
    void clearReferences() {
      DT = nullptr;
      PDT = nullptr;
      LI = nullptr;
    }
  };

  const Function *F = nullptr;
  Function *MutableF = nullptr;
  State GraphState = State::Live;
  MAIROptimizationConfig OptimizationConfig;
  SpecificBumpPtrAllocator<ProgramPoint> GraphAllocator;
  SpecificBumpPtrAllocator<LoopProgramPoint> LoopPointAllocator;
  std::unique_ptr<MAIRGraphResources> OwnedResources;
  MAIRGraphResources *Resources = nullptr;
  FunctionAnalysisState Analyses;
  MAIRGraph *Parent = nullptr;
  const llvm::Loop *ScopeLoop = nullptr;
  SmallVector<std::unique_ptr<MAIRGraph>, 2> ChildGraphs;
  LoopProgramPoint *LoopPreheader = nullptr;
  SmallVector<LoopProgramPoint *, 2> LoopExits;
  BarrierSummary ForwardBarrier;
  BarrierSummary BackwardBarrier;
  DenseMap<const BasicBlock *, ProgramPoint *> BBEntryRepresentatives;
  DenseMap<const BasicBlock *, ProgramPoint *> BBExitRepresentatives;
  ProgramPointListType ProgramPoints;
  unsigned NumProgramPoints = 0;
  unsigned NumEdges = 0;

public:
  explicit MAIRGraph(
      MAIROptimizationConfig Config = MAIROptimizationConfig::generic());
  explicit MAIRGraph(
      const Function &Func,
      MAIROptimizationConfig Config = MAIROptimizationConfig::generic());
  explicit MAIRGraph(Function &Func, MAIROptimizationConfig Config =
                                         MAIROptimizationConfig::generic());
  MAIRGraph(const MAIRGraph &) = delete;
  MAIRGraph &operator=(const MAIRGraph &) = delete;
  MAIRGraph(MAIRGraph &&Other) noexcept;
  MAIRGraph &operator=(MAIRGraph &&Other) noexcept;
  ~MAIRGraph();

  const Function *getFunction() const { return F; }
  MAIRGraph *getParent() { return Parent; }
  const MAIRGraph *getParent() const { return Parent; }
  MAIRGraph &getRoot() { return Parent ? Parent->getRoot() : *this; }
  const MAIRGraph &getRoot() const {
    return Parent ? Parent->getRoot() : *this;
  }
  const llvm::Loop *getLoop() const { return ScopeLoop; }
  ArrayRef<std::unique_ptr<MAIRGraph>> children() const { return ChildGraphs; }
  /// Returns the subgraphs via DFS order.
  SmallVector<MAIRGraph *, 8> graphs();
  SmallVector<const MAIRGraph *, 8> graphs() const;
  SmallVector<ProgramPoint *, 16> allProgramPoints();
  SmallVector<const ProgramPoint *, 16> allProgramPoints() const;
  MAIRGraph *getLoopGraph(const llvm::Loop &Loop);
  const MAIRGraph *getLoopGraph(const llvm::Loop &Loop) const;
  LoopProgramPoint *getLoopPreheader() { return LoopPreheader; }
  const LoopProgramPoint *getLoopPreheader() const { return LoopPreheader; }
  ArrayRef<LoopProgramPoint *> getLoopExits() const { return LoopExits; }
  bool hasForwardBarrier() const { return !ForwardBarrier.isNone(); }
  bool hasBackwardBarrier() const { return !BackwardBarrier.isNone(); }
  bool blocksLoopMotion(const Observation &Obs) const {
    return !Obs.canCross(ForwardBarrier) || !Obs.canCross(BackwardBarrier);
  }
  bool containsBlock(const BasicBlock &BB) const;
  const MAIROptimizationConfig &getOptimizationConfig() const {
    return OptimizationConfig;
  }
  Function *getMutableFunction() { return MutableF; }
  const DominatorTree &getDominatorTree() const {
    assertLive("query dominance analysis");
    assert(getRoot().Analyses.DT &&
           "MAIRGraph was constructed without a dominator tree");
    return *getRoot().Analyses.DT;
  }
  const PostDominatorTree &getPostDominatorTree() const {
    assertLive("query post-dominance analysis");
    assert(getRoot().Analyses.PDT &&
           "MAIRGraph was constructed without a post-dominator tree");
    return *getRoot().Analyses.PDT;
  }
  bool hasLoopInfo() const { return getRoot().Analyses.LI != nullptr; }
  const LoopInfo &getLoopInfo() const {
    assertLive("query loop analysis");
    assert(getRoot().Analyses.LI &&
           "MAIRGraph was constructed without loop information");
    return *getRoot().Analyses.LI;
  }
  bool isLive() const { return GraphState == State::Live; }
  bool isConsumed() const {
    return GraphState == State::ConsumedByInstantiation;
  }
  bool empty() const {
    assertLive("query");
    return NumProgramPoints == 0;
  }
  size_t size() const {
    assertLive("query");
    return NumProgramPoints;
  }

  /// Build a MAIR graph for \p F using DT/PDT/LI results owned by \p FAM.
  ///
  /// The graph borrows the exact FAM results. They must remain valid, and the
  /// underlying LLVM IR must not change, throughout the graph's live lifetime.
  template <class BarrierTrait = DefaultBarrierTrait,
            class LocalBarrierTrait = BarrierTrait>
  static MAIRGraph
  build(Function &F, FunctionAnalysisManager &FAM,
        MAIROptimizationConfig Config = MAIROptimizationConfig::generic()) {
    auto &DT = FAM.getResult<DominatorTreeAnalysis>(F);
    auto &PDT = FAM.getResult<PostDominatorTreeAnalysis>(F);
    auto &LI = FAM.getResult<llvm::LoopAnalysis>(F);
    const llvm::TargetLibraryInfo *TLI =
        FAM.isPassRegistered<llvm::TargetLibraryAnalysis>()
            ? &FAM.getResult<llvm::TargetLibraryAnalysis>(F)
            : nullptr;
    return buildWithBarriers<BarrierTrait, LocalBarrierTrait>(F, DT, PDT, LI,
                                                              TLI, Config);
  }

  /// Build a MAIR graph that takes ownership of caller-provided analyses.
  ///
  /// Passing analyses by rvalue makes the graph lifetime explicit. Callers
  /// that retain analysis ownership should use the FAM overload above.
  template <class BarrierTrait = DefaultBarrierTrait,
            class LocalBarrierTrait = BarrierTrait>
  static MAIRGraph
  build(Function &F, DominatorTree &&DT, PostDominatorTree &&PDT, LoopInfo &&LI,
        MAIROptimizationConfig Config = MAIROptimizationConfig::generic()) {
    MAIRGraph Graph = buildWithBarriers<BarrierTrait, LocalBarrierTrait>(
        F, DT, PDT, LI, /*TLI=*/nullptr, Config);
    Graph.Analyses.takeOwnership(std::move(DT), std::move(PDT), std::move(LI));
    return Graph;
  }

  iterator begin() {
    assertLive("iterate");
    return ProgramPoints.begin();
  }
  iterator end() {
    assertLive("iterate");
    return ProgramPoints.end();
  }
  const_iterator begin() const {
    assertLive("iterate");
    return ProgramPoints.begin();
  }
  const_iterator end() const {
    assertLive("iterate");
    return ProgramPoints.end();
  }

  ProgramPoint &createBBProgramPoint(const BasicBlock &BB, bool IsEntry);
  ProgramPoint &createInstProgramPoint(const BasicBlock &BB,
                                       const Instruction &Anchor);
  /// Create an additional semantic event without changing boundary maps.
  ProgramPoint &createProgramPoint(ProgramPointSite Site,
                                   ProgramPointGuard Guard = AlwaysGuard{});
  ProgramPoint &createEdgeProgramPoint(const BasicBlock &From,
                                       const BasicBlock &To,
                                       ProgramPointGuard Guard = AlwaysGuard{});

  MAIRScalarExpr createConstantExpr(Type &Ty, const APInt &Value);
  MAIRScalarExpr createValueExpr(const Value &Value);
  MAIRScalarExpr createBackedgeCountExpr(const BasicBlock &Header,
                                         llvm::IntegerType &Ty);
  MAIRScalarExpr createUnaryExpr(MAIRScalarExpr::Kind Kind, Type &ResultType,
                                 MAIRScalarExpr Operand);
  MAIRScalarExpr createBinaryExpr(MAIRScalarExpr::Kind Kind, Type &ResultType,
                                  MAIRScalarExpr LHS, MAIRScalarExpr RHS);
  bool ownsScalarExpr(MAIRScalarExpr Expr) const;

  iterator erase(ProgramPoint &PP);
  void clear();

  ProgramPoint *find(StringRef Name);
  const ProgramPoint *find(StringRef Name) const;
  ProgramPoint &getBBEntryRepresentative(const BasicBlock &BB);
  const ProgramPoint &getBBEntryRepresentative(const BasicBlock &BB) const;
  ProgramPoint &getBBExitRepresentative(const BasicBlock &BB);
  const ProgramPoint &getBBExitRepresentative(const BasicBlock &BB) const;
  void replaceProgramPoint(ProgramPoint &From, ProgramPoint &Into);

  void addEdge(ProgramPoint &From, ProgramPoint &To, PPEdgeKind Kind,
               const llvm::Cycle *Iterated = nullptr,
               const BarrierSummary &Barrier = {});
  void removeEdge(ProgramPoint &From, ProgramPoint &To, PPEdgeKind Kind);
  bool hasEdge(const ProgramPoint &From, const ProgramPoint &To,
               PPEdgeKind Kind) const;
  /// Return whether \p Ancestor reaches \p Descendant through one or more
  /// program point edges of exactly \p Kind.
  bool isAncestor(const ProgramPoint &Ancestor, const ProgramPoint &Descendant,
                  PPEdgeKind Kind) const;
  MemoryObject *getMemoryObject(const Value &Base);
  const MemoryObject *getMemoryObject(const Value &Base) const;

  bool verify(raw_ostream *OS = nullptr) const;
  std::string toString() const;
  void print(raw_ostream &OS) const;
  void dump(raw_ostream &OS) const { print(OS); }

  llvm::Expected<MAIRInstantiationResult>
  instantiate(llvm::FunctionAnalysisManager &FAM,
              MAIRObservationBackend &Backend);

private:
  void assertLive(StringRef Operation) const;
  void markConsumed();
  void clearStorage();
  /// Replace the contents of this root graph with those of \p Other.
  void moveFrom(MAIRGraph &Other);
  /// Fold each scope's barriers into its ancestors. Descendants are visited
  /// first, so a barrier inside a nested loop reaches the function scope.
  void propagateBarrier();
  MAIRGraph(MAIRGraph &ParentGraph, const llvm::Loop &Loop);
  LoopProgramPoint &createLoopProgramPoint(ProgramPointSite Site,
                                           LoopProgramPoint::BoundaryKind Kind,
                                           MAIRGraph &LoopGraph);

  template <class T, class... Args> T &allocateNode(Args &&...ArgsPack);
  unsigned allocateProgramPointID();
  ProgramPoint &addProgramPoint(ProgramPoint &PP);
  MemoryObject &getOrCreateMemoryObject(const Value &Base);
  void registerObservation(Observation &Obs);
  MAIRScalarExpr createExpr(MAIRScalarExpr::Kind Kind, Type &Ty,
                            const APInt &Constant, const Value *LLVMValue,
                            ArrayRef<MAIRScalarExpr> Operands);
  void contractProgramPoint(ProgramPoint &Into, ProgramPoint &From);

  template <class BarrierTrait, class LocalBarrierTrait>
  static MAIRGraph buildWithBarriers(Function &F, const DominatorTree &DT,
                                     const PostDominatorTree &PDT,
                                     const LoopInfo &LI,
                                     const llvm::TargetLibraryInfo *TLI,
                                     MAIROptimizationConfig Config) {
    // The traits are a shorthand for a barrier policy; the default traits
    // keep the policy of Config.
    if constexpr (!std::is_same_v<BarrierTrait, DefaultBarrierTrait> ||
                  !std::is_same_v<LocalBarrierTrait, DefaultBarrierTrait>) {
      assert(!Config.getBarrierPolicy().Classify &&
             "barrier traits would replace the policy of the config");
      Config.setBarrierPolicy(
          MAIRBarrierPolicy::fromTraits<BarrierTrait, LocalBarrierTrait>(
              Config.getBarrierPolicy().AssumeCaptured));
    }
    return buildWithPolicy(F, DT, PDT, LI, TLI, std::move(Config));
  }

  /// Build with the barrier policy of \p Config. A null \p TLI makes the
  /// graph use the default library of the target triple.
  static MAIRGraph buildWithPolicy(Function &F, const DominatorTree &DT,
                                   const PostDominatorTree &PDT,
                                   const LoopInfo &LI,
                                   const llvm::TargetLibraryInfo *TLI,
                                   MAIROptimizationConfig Config);

  static ProgramPointListType MAIRGraph::*getSublistAccess(ProgramPoint *) {
    return &MAIRGraph::ProgramPoints;
  }
};

} // namespace mair

namespace llvm {

template <> struct GraphTraits<mair::Observation *> {
  using NodeRef = mair::Observation *;
  using ChildIteratorType = mair::Observation *const *;

  static NodeRef getEntryNode(NodeRef Obs) { return Obs; }
  static ChildIteratorType child_begin(NodeRef) { return nullptr; }
  static ChildIteratorType child_end(NodeRef) { return nullptr; }
};

template <> struct GraphTraits<const mair::Observation *> {
  using NodeRef = const mair::Observation *;
  using ChildIteratorType = const mair::Observation *const *;

  static NodeRef getEntryNode(NodeRef Obs) { return Obs; }
  static ChildIteratorType child_begin(NodeRef) { return nullptr; }
  static ChildIteratorType child_end(NodeRef) { return nullptr; }
};

template <> struct GraphTraits<mair::ProgramPoint *> {
  using NodeRef = mair::ProgramPoint *;
  using ChildIteratorType = mair::ProgramPointEdgeIterator<mair::ProgramPoint>;
  using EdgeRef = mair::ProgramPointEdge;
  using ChildEdgeIteratorType = ArrayRef<mair::ProgramPointEdge>::iterator;

  static NodeRef getEntryNode(NodeRef PP) { return PP; }
  static ChildIteratorType child_begin(NodeRef PP) {
    return ChildIteratorType(PP->children().begin());
  }
  static ChildIteratorType child_end(NodeRef PP) {
    return ChildIteratorType(PP->children().end());
  }
  static ChildEdgeIteratorType child_edge_begin(NodeRef PP) {
    return PP->children().begin();
  }
  static ChildEdgeIteratorType child_edge_end(NodeRef PP) {
    return PP->children().end();
  }
  static NodeRef edge_dest(EdgeRef Edge) { return &Edge.getNode(); }
};

template <> struct GraphTraits<const mair::ProgramPoint *> {
  using NodeRef = const mair::ProgramPoint *;
  using ChildIteratorType =
      mair::ProgramPointEdgeIterator<const mair::ProgramPoint>;
  using EdgeRef = mair::ProgramPointEdge;
  using ChildEdgeIteratorType = ArrayRef<mair::ProgramPointEdge>::iterator;

  static NodeRef getEntryNode(NodeRef PP) { return PP; }
  static ChildIteratorType child_begin(NodeRef PP) {
    return ChildIteratorType(PP->children().begin());
  }
  static ChildIteratorType child_end(NodeRef PP) {
    return ChildIteratorType(PP->children().end());
  }
  static ChildEdgeIteratorType child_edge_begin(NodeRef PP) {
    return PP->children().begin();
  }
  static ChildEdgeIteratorType child_edge_end(NodeRef PP) {
    return PP->children().end();
  }
  static NodeRef edge_dest(EdgeRef Edge) { return &Edge.getNode(); }
};

template <> struct GraphTraits<Inverse<mair::ProgramPoint *>> {
  using NodeRef = mair::ProgramPoint *;
  using ChildIteratorType = mair::ProgramPointEdgeIterator<mair::ProgramPoint>;

  static NodeRef getEntryNode(Inverse<mair::ProgramPoint *> G) {
    return G.Graph;
  }
  static ChildIteratorType child_begin(NodeRef PP) {
    return ChildIteratorType(PP->parents().begin());
  }
  static ChildIteratorType child_end(NodeRef PP) {
    return ChildIteratorType(PP->parents().end());
  }
};

template <> struct GraphTraits<Inverse<const mair::ProgramPoint *>> {
  using NodeRef = const mair::ProgramPoint *;
  using ChildIteratorType =
      mair::ProgramPointEdgeIterator<const mair::ProgramPoint>;

  static NodeRef getEntryNode(Inverse<const mair::ProgramPoint *> G) {
    return G.Graph;
  }
  static ChildIteratorType child_begin(NodeRef PP) {
    return ChildIteratorType(PP->parents().begin());
  }
  static ChildIteratorType child_end(NodeRef PP) {
    return ChildIteratorType(PP->parents().end());
  }
};

template <>
struct GraphTraits<mair::MAIRGraph *>
    : public GraphTraits<mair::ProgramPoint *> {
  using nodes_iterator = pointer_iterator<mair::MAIRGraph::iterator>;

  static NodeRef getEntryNode(mair::MAIRGraph *G) {
    return G && !G->empty() ? &*G->begin() : nullptr;
  }
  static nodes_iterator nodes_begin(mair::MAIRGraph *G) {
    return nodes_iterator(G->begin());
  }
  static nodes_iterator nodes_end(mair::MAIRGraph *G) {
    return nodes_iterator(G->end());
  }
  static size_t size(mair::MAIRGraph *G) { return G->size(); }
};

template <>
struct GraphTraits<const mair::MAIRGraph *>
    : public GraphTraits<const mair::ProgramPoint *> {
  using nodes_iterator = pointer_iterator<mair::MAIRGraph::const_iterator>;

  static NodeRef getEntryNode(const mair::MAIRGraph *G) {
    return G && !G->empty() ? &*G->begin() : nullptr;
  }
  static nodes_iterator nodes_begin(const mair::MAIRGraph *G) {
    return nodes_iterator(G->begin());
  }
  static nodes_iterator nodes_end(const mair::MAIRGraph *G) {
    return nodes_iterator(G->end());
  }
  static size_t size(const mair::MAIRGraph *G) { return G->size(); }
};

template <>
struct GraphTraits<Inverse<mair::MAIRGraph *>>
    : public GraphTraits<Inverse<mair::ProgramPoint *>> {
  using nodes_iterator = pointer_iterator<mair::MAIRGraph::iterator>;

  static NodeRef getEntryNode(Inverse<mair::MAIRGraph *> G) {
    return G.Graph && !G.Graph->empty() ? &*G.Graph->begin() : nullptr;
  }
  static nodes_iterator nodes_begin(Inverse<mair::MAIRGraph *> G) {
    return nodes_iterator(G.Graph->begin());
  }
  static nodes_iterator nodes_end(Inverse<mair::MAIRGraph *> G) {
    return nodes_iterator(G.Graph->end());
  }
};

template <>
struct GraphTraits<Inverse<const mair::MAIRGraph *>>
    : public GraphTraits<Inverse<const mair::ProgramPoint *>> {
  using nodes_iterator = pointer_iterator<mair::MAIRGraph::const_iterator>;

  static NodeRef getEntryNode(Inverse<const mair::MAIRGraph *> G) {
    return G.Graph && !G.Graph->empty() ? &*G.Graph->begin() : nullptr;
  }
  static nodes_iterator nodes_begin(Inverse<const mair::MAIRGraph *> G) {
    return nodes_iterator(G.Graph->begin());
  }
  static nodes_iterator nodes_end(Inverse<const mair::MAIRGraph *> G) {
    return nodes_iterator(G.Graph->end());
  }
};

} // namespace llvm
