#pragma once

#include "MAIR/MAIR.h"
#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseMapInfo.h"
#include "llvm/ADT/PointerIntPair.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>
#include <optional>
#include <utility>

namespace llvm {
class AssumptionCache;
class BasicBlock;
class DataLayout;
class DominatorTree;
class Instruction;
class LazyValueInfo;
class Loop;
class ScalarEvolution;
class SCEV;
} // namespace llvm

namespace mair {

/// Canonical base-relative symbolic origin stripped of constant byte offsets.
/// Fits in a single 8-byte pointer word.
class SymbolicAnchor {
public:
  enum class Kind : uint8_t {
    Zero = 0,     ///< Pure signed constant byte offset from Base.
    IRValue = 1,  ///< Single unscaled LLVM Value* byte offset.
    Interned = 2, ///< Interned linear/SCEV expression owned by the oracle.
    Opaque = 3,   ///< Unanalyzable; Payload is a unique Observation/Value tag.
  };

private:
  llvm::PointerIntPair<const void *, 2, Kind> Repr;

public:
  SymbolicAnchor() = default;
  SymbolicAnchor(Kind K, const void *Ptr) : Repr(Ptr, K) {}

  static SymbolicAnchor zero() { return {Kind::Zero, nullptr}; }
  static SymbolicAnchor irValue(const llvm::Value &V) {
    return {Kind::IRValue, &V};
  }
  static SymbolicAnchor interned(uintptr_t Id) {
    // Shift left by 3 so the low 2 bits remain zero for PointerIntPair.
    return {Kind::Interned, reinterpret_cast<const void *>(Id << 3)};
  }
  static SymbolicAnchor opaque(const void *UniqueTag) {
    return {Kind::Opaque, UniqueTag};
  }

  Kind getKind() const { return Repr.getInt(); }
  bool isZero() const { return getKind() == Kind::Zero; }
  bool isOpaque() const { return getKind() == Kind::Opaque; }
  const void *getPayload() const { return Repr.getPointer(); }
  uintptr_t getInternedId() const {
    assert(getKind() == Kind::Interned && "anchor is not interned");
    return reinterpret_cast<uintptr_t>(Repr.getPointer()) >> 3;
  }
  const void *getOpaqueValue() const { return Repr.getOpaqueValue(); }

  friend bool operator==(SymbolicAnchor LHS, SymbolicAnchor RHS) {
    return LHS.Repr == RHS.Repr;
  }
  friend bool operator!=(SymbolicAnchor LHS, SymbolicAnchor RHS) {
    return !(LHS == RHS);
  }
};

/// Base-relative affine endpoints [StartAnchor + StartDelta, EndAnchor +
/// EndDelta) cached lazily inside SymbolicRangeOracle for non-concrete
/// observations.
struct SymbolicRange {
  const llvm::Value *Base = nullptr;
  SymbolicAnchor StartAnchor;
  int64_t StartDelta = 0;
  SymbolicAnchor EndAnchor;
  int64_t EndDelta = 0;
  int64_t OuterLo = 0;
  int64_t OuterHi = 0;
  const llvm::SCEV *OffsetSCEV = nullptr;
  const llvm::SCEV *SizeSCEV = nullptr;
  bool HasConstSize = false;
  bool HasKnownSize = false;
  bool Tier2Populated = false;
  bool OuterBoundsChecked = false;
  bool HasOuterBounds = false;

  uint64_t getConstSize() const {
    assert(HasConstSize && "range does not have a constant byte size");
    return static_cast<uint64_t>(EndDelta) - static_cast<uint64_t>(StartDelta);
  }
};

/// Whether Tier-2 ScalarEvolution and Tier-3 ConstraintSystem symbolic range
/// solving is enabled (-mair-symbolic-solver, default: false).
bool isSymbolicSolverEnabled();
void setSymbolicSolverEnabled(bool Enable);

enum class RangeRelation : uint8_t {
  Unknown = 0,
  Disjoint,
  LeftAbutsRight,     ///< A.End == B.Begin
  RightAbutsLeft,     ///< B.End == A.Begin
  Equal,              ///< A.Begin == B.Begin && A.End == B.End
  AContainsB,         ///< B is a subset of A
  BContainsA,         ///< A is a subset of B
  OverlapsContiguous, ///< Overlapping without containment; union is gap-free
};

struct SymbolicQueryBudget {
  unsigned MaxCandidatesPerTarget = 32;
  unsigned MaxLVIQueries = 32;
  unsigned MaxSCEVNormalizations = 2048;
  unsigned MaxPredicateQueries = 256;

  unsigned LVIQueriesUsed = 0;
  unsigned NormalizationsUsed = 0;
  unsigned PredicateQueriesUsed = 0;

  bool canQueryLVI() const { return LVIQueriesUsed < MaxLVIQueries; }
  bool canNormalizeSCEV() const {
    return NormalizationsUsed < MaxSCEVNormalizations;
  }
  bool canQueryPredicate() const {
    return PredicateQueriesUsed < MaxPredicateQueries;
  }
};

/// On-demand, pass-scoped symbolic range normalizer and two-range solver.
/// Keeps Observation (168B) and AbstractAccess (56B) completely untouched so
/// concrete-range fast paths pay zero memory or branch overhead.
class SymbolicRangeOracle {
public:
  struct LinearTerm {
    const llvm::Value *Val = nullptr;
    int64_t Scale = 0;
    bool ZeroExtended = false;

    bool operator==(const LinearTerm &Other) const {
      return Val == Other.Val && Scale == Other.Scale &&
             ZeroExtended == Other.ZeroExtended;
    }
  };

private:
  MAIRGraph *GraphPtr = nullptr;
  const llvm::DataLayout *DL = nullptr;
  llvm::ScalarEvolution *SE = nullptr;
  llvm::AssumptionCache *AC = nullptr;
  llvm::LazyValueInfo *LVI = nullptr;
  SymbolicQueryBudget Budget;
  bool SolverEnabled = false;

  llvm::SmallDenseMap<const Observation *, SymbolicRange, 32> RangeCache;
  llvm::SmallDenseMap<std::pair<const Observation *, const llvm::Instruction *>,
                      std::pair<int64_t, int64_t>, 16>
      LVIBoundsCache;
  llvm::SmallVector<llvm::SmallVector<LinearTerm, 2>, 16> InternedLinearAnchors;
  llvm::SmallDenseMap<std::pair<const llvm::Value *, uint64_t>, uintptr_t, 32>
      SingleTermAnchorIndex;
  llvm::DenseMap<uint64_t, llvm::SmallVector<uintptr_t, 1>>
      MultiTermAnchorIndex;
  llvm::DenseMap<const llvm::SCEV *, uintptr_t> InternedSCEVAnchors;
  uintptr_t NextInternId = 1;

  struct DomConstraintCacheEntry;
  std::unique_ptr<DomConstraintCacheEntry> DomCache;
  using RelationMemoKey =
      std::pair<std::pair<const Observation *, const Observation *>,
                const llvm::Instruction *>;
  llvm::DenseMap<RelationMemoKey, RangeRelation> RelationMemo;

  struct SinglePositiveTerm {
    const llvm::Value *Val = nullptr;
    int64_t Scale = 1;
    bool ZeroExtended = false;
  };

  std::optional<SinglePositiveTerm>
  extractSinglePositiveTerm(const SymbolicRange &R) const;
  uintptr_t internLinearTerms(llvm::ArrayRef<LinearTerm> Terms);
  uintptr_t internSCEVAnchor(const llvm::SCEV *S);
  void populateTier2(const Observation &Obs, SymbolicRange &R);

public:
  explicit SymbolicRangeOracle(MAIRGraph &G,
                               llvm::ScalarEvolution *SE = nullptr,
                               llvm::AssumptionCache *AC = nullptr,
                               llvm::LazyValueInfo *LVI = nullptr,
                               SymbolicQueryBudget B = {});
  ~SymbolicRangeOracle();

  SymbolicRangeOracle(const SymbolicRangeOracle &) = delete;
  SymbolicRangeOracle &operator=(const SymbolicRangeOracle &) = delete;
  SymbolicRangeOracle(SymbolicRangeOracle &&) noexcept;
  SymbolicRangeOracle &operator=(SymbolicRangeOracle &&) noexcept;

  /// AnalysisManager invalidation hook: drops Observation*-keyed caches when a
  /// pass mutates MAIRGraph while retaining immutable IR-level DomConstraint,
  /// LoopGuards, and interned anchor tables across ROE#1 / LocationMerge /
  /// ROE#2.
  bool invalidate(MAIRGraph &G, const llvm::PreservedAnalyses &PA,
                  MAIRGraphAnalysisManager::Invalidator &Inv);

  size_t getNumInternedLinearAnchors() const {
    return InternedLinearAnchors.size();
  }

  SymbolicQueryBudget &getBudget() { return Budget; }
  llvm::ScalarEvolution *getSE() const { return SE; }
  bool isSolverEnabled() const { return SolverEnabled; }

  /// Invalidate cached entry when an Observation is mutated in-place or erased.
  void invalidate(const Observation &Obs);

  /// Fast O(1) update when a constant-sized anchored observation absorbs an
  /// abutting/overlapping neighbor to a wider EndDelta without changing its
  /// StartAnchor or StartDelta.
  void updateMergedConstEnd(const Observation &Obs, int64_t NewEndDelta);

  /// Lazy decomposition of a contiguous or masked-bounds observation.
  const SymbolicRange &getRange(const Observation &Obs);

  /// Fast outer constant bounds [Lo, Hi) of Obs's byte offset footprint
  /// relative to Base, using Tier-1 KnownBits or Tier-2 SCEV ConstantRange +
  /// loop guards.
  std::optional<std::pair<int64_t, int64_t>>
  getFastOuterBounds(const Observation &Obs,
                     const llvm::Loop *ContextLoop = nullptr);

  /// On-demand path-sensitive outer bounds [Lo, Hi) at Ctx via FAM-cached
  /// LazyValueInfo (branches, PHI merges, switches, and !range metadata).
  std::optional<std::pair<int64_t, int64_t>>
  getLVIOuterBounds(const Observation &Obs, const llvm::Instruction *Ctx);

  /// Whether Obs's byte footprint provably lies within concrete [Begin, End)
  /// relative to Base when execution reaches Ctx.
  bool isContainedInConcrete(const Observation &Obs, uint64_t Begin,
                             uint64_t End,
                             const llvm::Instruction *Ctx = nullptr);

  /// General two-range relation at Ctx (assumes both share a Base).
  RangeRelation relate(const Observation &A, const Observation &B,
                       const llvm::Instruction *Ctx = nullptr);

  /// Whether Witness covers Target at Ctx (checking observation metadata +
  /// symbolic range containment).
  bool covers(const Observation &Witness, const Observation &Target,
              const llvm::Instruction *Ctx = nullptr);

  /// Attempt gap-free merge of two contiguous observations A and B (including
  /// negative constant offsets and symbolic-length endpoint abutment such as
  /// [0, len) + [len, len + c)), returning the merged AbstractAccess if valid.
  std::optional<AbstractAccess>
  tryMergeContiguous(const Observation &A, const Observation &B,
                     const llvm::Instruction *Ctx = nullptr);
};

class SymbolicRangeAnalysis
    : public llvm::AnalysisInfoMixin<SymbolicRangeAnalysis> {
  friend llvm::AnalysisInfoMixin<SymbolicRangeAnalysis>;
  static llvm::AnalysisKey Key;

public:
  using Result = SymbolicRangeOracle;
  Result run(MAIRGraph &G, MAIRGraphAnalysisManager &AM);
};

} // namespace mair

namespace llvm {
template <> struct DenseMapInfo<mair::SymbolicAnchor> {
  static mair::SymbolicAnchor getEmptyKey() {
    return mair::SymbolicAnchor(mair::SymbolicAnchor::Kind::Opaque,
                                DenseMapInfo<const void *>::getEmptyKey());
  }
  static mair::SymbolicAnchor getTombstoneKey() {
    return mair::SymbolicAnchor(mair::SymbolicAnchor::Kind::Opaque,
                                DenseMapInfo<const void *>::getTombstoneKey());
  }
  static unsigned getHashValue(const mair::SymbolicAnchor &Val) {
    return DenseMapInfo<const void *>::getHashValue(Val.getOpaqueValue());
  }
  static bool isEqual(const mair::SymbolicAnchor &LHS,
                      const mair::SymbolicAnchor &RHS) {
    return LHS == RHS;
  }
};
} // namespace llvm
