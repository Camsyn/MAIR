#include "MAIR/Transforms/LocationMergePass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/Analysis/SymbolicRangeOracle.h"
#include "MAIR/MAIR.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/Statistic.h"

#include <iterator>
#include <optional>

using namespace llvm;

#define DEBUG_TYPE "mair-locationmerge"

STATISTIC(NumMergedObservations,
          "Number of observations merged by location merging");
STATISTIC(NumInputObservations,
          "Number of observations entering location merging");

namespace mair {

namespace {

using ObservationIterator = ProgramPoint::iterator;

enum class MergeClass : uint8_t {
  Contiguous,
  Masked,
  Periodic,
};

MergeClass getMergeClass(const Observation &Obs) {
  if (Obs.isContiguous())
    return MergeClass::Contiguous;
  if (Obs.getMaskedRegion())
    return MergeClass::Masked;
  return MergeClass::Periodic;
}

const AbstractAccess *getLocationBounds(const Observation &Obs) {
  if (const AbstractAccess *Region = Obs.getContiguousRegion())
    return Region;
  if (const MaskedRegion *Region = Obs.getMaskedRegion())
    return &Region->getBounds();
  return nullptr;
}

// Constants in ascending order, then symbols, then unknown. Symbols have no
// run-independent order, so they compare equivalent and the stable sort keeps
// them in list order.
bool compareAbstractValue(const AbstractValue &LHS, const AbstractValue &RHS) {
  if (LHS.isConstant() != RHS.isConstant())
    return LHS.isConstant();
  if (LHS.isConstant())
    return LHS.getConstant() < RHS.getConstant();
  return LHS.isSymbol() && RHS.isUnknown();
}

bool compareForLocationMerge(const Observation &LHS, const Observation &RHS) {
  const MemoryObject &LObject = LHS.getMemoryObject();
  const MemoryObject &RObject = RHS.getMemoryObject();
  if (&LObject != &RObject)
    return LObject.getID() < RObject.getID();
  if (LHS.isMergeable() != RHS.isMergeable())
    return LHS.isMergeable();
  if (LHS.getLevel() != RHS.getLevel())
    return LHS.getLevel() < RHS.getLevel();

  MergeClass LClass = getMergeClass(LHS);
  MergeClass RClass = getMergeClass(RHS);
  if (LClass != RClass)
    return LClass < RClass;

  if (LClass == MergeClass::Contiguous &&
      LHS.hasConcreteRange() != RHS.hasConcreteRange())
    return LHS.hasConcreteRange();

  const AbstractAccess *LBounds = getLocationBounds(LHS);
  const AbstractAccess *RBounds = getLocationBounds(RHS);
  if (!LBounds || !RBounds)
    return false;
  // Only constant offsets order the sizes behind them. Ordering sizes behind
  // equivalent symbolic offsets would not be a strict weak ordering.
  if (!LBounds->getOffset().isConstant() ||
      !RBounds->getOffset().isConstant() ||
      LBounds->getOffset() != RBounds->getOffset())
    return compareAbstractValue(LBounds->getOffset(), RBounds->getOffset());
  if (LBounds->getSize() == RBounds->getSize())
    return false;
  if (LBounds->getSize().isConstant() && RBounds->getSize().isConstant())
    return LBounds->getSize().getConstant() > RBounds->getSize().getConstant();
  return compareAbstractValue(LBounds->getSize(), RBounds->getSize());
}

bool hasSameMergeClass(const Observation &LHS, const Observation &RHS) {
  return LHS.getBaseUse().get() == RHS.getBaseUse().get() &&
         LHS.isMergeable() && RHS.isMergeable() &&
         LHS.getLevel() == RHS.getLevel() &&
         getMergeClass(LHS) == getMergeClass(RHS);
}

ObservationIterator
eraseMergedObservation(ProgramPoint &PP, ObservationIterator Position,
                       SymbolicRangeOracle *Oracle = nullptr) {
  if (Oracle)
    Oracle->invalidate(*Position);
  ObservationIterator Next = PP.erase(Position);
  ++NumMergedObservations;
  MAIRStatScope::add(MAIRStatField::Merged);
  return Next;
}

bool mergeConcreteRange(ProgramPoint &PP, ObservationIterator Begin,
                        ObservationIterator End, ScalarEvolution *SE,
                        SymbolicRangeOracle *Oracle = nullptr) {
  if (Begin == End)
    return false;

  bool Changed = false;
  ObservationIterator Current = Begin;
  for (ObservationIterator Next = std::next(Begin); Next != End;) {
    if (!Current->mergeWith(*Next, SE)) {
      Current = Next++;
      continue;
    }
    if (Oracle)
      Oracle->invalidate(*Current);
    Next = eraseMergedObservation(PP, Next, Oracle);
    Changed = true;
  }
  return Changed;
}

bool mergeNonConcretePairwise(ProgramPoint &PP, ObservationIterator Begin,
                              ObservationIterator End, ScalarEvolution *SE,
                              SymbolicRangeOracle *Oracle,
                              const Instruction *Context) {
  bool Changed = false;

  for (ObservationIterator Current = Begin; Current != End; ++Current) {
    for (ObservationIterator Next = std::next(Current); Next != End;) {
      bool MergedOK = false;
      if (Oracle && Current->isContiguous() && Next->isContiguous()) {
        if (std::optional<AbstractAccess> Merged =
                Oracle->tryMergeContiguous(*Current, *Next, Context)) {
          MergedOK = Current->mergeContiguous(*Next, std::move(*Merged));
        }
      } else {
        MergedOK = Current->mergeWith(*Next, SE);
      }
      if (!MergedOK) {
        ++Next;
        continue;
      }
      if (Oracle)
        Oracle->invalidate(*Current);
      eraseMergedObservation(PP, Next, Oracle);
      Next = std::next(Current);
      Changed = true;
    }
  }
  return Changed;
}

/// Merge a Contiguous run [Begin, End) containing at least one non-concrete
/// observation:
/// 1. Sweep the concrete prefix in O(C).
/// 2. Sort constant-sized affine observations (including negative constant GEP
///    offsets under Anchor::Zero and struct fields under a shared anchor) in
///    O(K log K) and sweep in O(K).
/// 3. Run pairwise symbolic abutment/containment on any remaining variable-size
///    or opaque items (such as [0, len) + [len, len + 1)).
bool mergeMixedContiguousRun(ProgramPoint &PP, ObservationIterator Begin,
                             ObservationIterator SymBegin,
                             ObservationIterator End, ScalarEvolution *SE,
                             SymbolicRangeOracle *Oracle,
                             const Instruction *Context) {
  bool Changed = false;
  if (Begin != SymBegin && std::next(Begin) != SymBegin)
    Changed |= mergeConcreteRange(PP, Begin, SymBegin, SE, Oracle);

  if (!Oracle)
    return Changed |
           mergeNonConcretePairwise(PP, Begin, End, SE, nullptr, Context);

  struct AnchoredEntry {
    ObservationIterator It;
    uint32_t GroupId;
    int64_t Start;
    int64_t End;
    unsigned Order;
  };
  SmallDenseMap<SymbolicAnchor, uint32_t, 8> AnchorGroups;
  SmallVector<AnchoredEntry, 16> Anchored;
  bool HasVariableOrOpaque = false;
  unsigned Order = 0;
  for (ObservationIterator It = Begin; It != End; ++It, ++Order) {
    const SymbolicRange &R = Oracle->getRange(*It);
    if (R.HasConstSize && !R.StartAnchor.isOpaque()) {
      auto [GIt, Inserted] =
          AnchorGroups.try_emplace(R.StartAnchor, AnchorGroups.size());
      Anchored.push_back({It, GIt->second, R.StartDelta, R.EndDelta, Order});
    } else {
      HasVariableOrOpaque = true;
    }
  }

  if (Anchored.size() > 1) {
    llvm::sort(Anchored, [](const AnchoredEntry &A, const AnchoredEntry &B) {
      if (A.GroupId != B.GroupId)
        return A.GroupId < B.GroupId;
      if (A.Start != B.Start)
        return A.Start < B.Start;
      if (A.End != B.End)
        return A.End > B.End;
      return A.Order < B.Order;
    });

    for (size_t I = 0; I < Anchored.size();) {
      size_t J = I + 1;
      while (J < Anchored.size() && Anchored[J].GroupId == Anchored[I].GroupId)
        ++J;

      size_t CurIdx = I;
      for (size_t NextIdx = I + 1; NextIdx < J; ++NextIdx) {
        if (Anchored[NextIdx].Start > Anchored[CurIdx].End) {
          CurIdx = NextIdx;
          continue;
        }
        std::optional<AbstractAccess> Merged = Oracle->tryMergeContiguous(
            *Anchored[CurIdx].It, *Anchored[NextIdx].It, Context);
        if (!Merged || !Anchored[CurIdx].It->mergeContiguous(
                           *Anchored[NextIdx].It, std::move(*Merged))) {
          CurIdx = NextIdx;
          continue;
        }
        Anchored[CurIdx].End =
            std::max(Anchored[CurIdx].End, Anchored[NextIdx].End);
        Oracle->updateMergedConstEnd(*Anchored[CurIdx].It,
                                     Anchored[CurIdx].End);
        Oracle->invalidate(*Anchored[NextIdx].It);
        eraseMergedObservation(PP, Anchored[NextIdx].It);
        Changed = true;
      }
      I = J;
    }
  }

  if (HasVariableOrOpaque)
    Changed |= mergeNonConcretePairwise(PP, Begin, End, SE, Oracle, Context);
  return Changed;
}

/// The distances of the slices that, with \p Current at distance 0, interleave
/// into one periodic region of m = |Stride| / g slices for some gap g, with as
/// many slices as possible. \p Slices holds the distances of the candidates.
SmallVector<int64_t, 4> findInterleavedGroup(ArrayRef<int64_t> Slices,
                                             uint64_t AbsStride) {
  auto Has = [&](int64_t D) { return D == 0 || is_contained(Slices, D); };
  SmallVector<uint64_t, 4> Gaps;
  for (int64_t D : Slices)
    Gaps.push_back(D < 0 ? -static_cast<uint64_t>(D) : D);
  llvm::sort(Gaps);
  for (uint64_t Gap : Gaps) {
    const uint64_t M = AbsStride / Gap;
    if (AbsStride % Gap != 0 || M > Slices.size() + 1)
      continue;
    const int64_t G = Gap;
    for (int64_t Lowest = 1 - static_cast<int64_t>(M); Lowest <= 0; ++Lowest) {
      SmallVector<int64_t, 4> Group;
      for (int64_t K = Lowest; K < Lowest + static_cast<int64_t>(M); ++K)
        if (K != 0 && Has(K * G))
          Group.push_back(K * G);
      if (Group.size() + 1 == M)
        return Group;
    }
  }
  return {};
}

/// Merge each group of periodic observations that are the interleaved slices
/// of one periodic region (PeriodicRegion::mergeInterleaved).
bool mergeInterleavedRange(ProgramPoint &PP, ObservationIterator Begin,
                           ObservationIterator End,
                           SymbolicRangeOracle *Oracle = nullptr) {
  bool Changed = false;
  for (ObservationIterator Current = Begin; Current != End;) {
    const PeriodicRegion *Region = Current->getPeriodicRegion();
    const Instruction *Provenance = Current->getInstruction();
    if (!Region || !Provenance ||
        Region->getStride().getKind() != MAIRScalarExpr::Kind::Constant) {
      ++Current;
      continue;
    }
    const DataLayout &DL = Provenance->getDataLayout();
    SmallVector<int64_t, 4> Distances;
    SmallVector<ObservationIterator, 4> Candidates;
    for (ObservationIterator Next = std::next(Current); Next != End; ++Next)
      if (const PeriodicRegion *Other = Next->getPeriodicRegion())
        if (std::optional<int64_t> D =
                PeriodicRegion::getInterleaveDistance(*Region, *Other, DL);
            D && !is_contained(Distances, *D)) {
          Distances.push_back(*D);
          Candidates.push_back(Next);
        }
    if (Distances.empty()) {
      ++Current;
      continue;
    }
    SmallVector<int64_t, 4> Group = findInterleavedGroup(
        Distances, Region->getStride().getConstant().abs().getZExtValue());
    if (Group.empty()) {
      ++Current;
      continue;
    }
    SmallVector<ObservationIterator, 4> Members;
    SmallVector<const Observation *, 4> Others;
    for (auto [D, It] : zip(Distances, Candidates))
      if (is_contained(Group, D)) {
        Members.push_back(It);
        Others.push_back(&*It);
      }
    if (!Current->mergeInterleaved(Others)) {
      ++Current;
      continue;
    }
    if (Oracle)
      Oracle->invalidate(*Current);
    for (ObservationIterator It : Members)
      eraseMergedObservation(PP, It, Oracle);
    Changed = true;
  }
  return Changed;
}

bool mergeLocations(ProgramPoint &PP, ScalarEvolution *SE,
                    SymbolicRangeOracle *Oracle,
                    SymbolicRangeOracle *InvalidationOracle) {
  if (PP.size() <= 1)
    return false;
  // 1. Sort observations by memory object, capability, level, and offset.
  PP.sort(compareForLocationMerge);

  const Instruction *Context = &PP.getAnchor();

  // 2. Partition into compatible merge runs and merge concrete, affine, or
  // interleaved observations.
  bool Changed = false;
  for (ObservationIterator Begin = PP.begin(); Begin != PP.end();) {
    if (!Begin->isMergeable()) {
      ++Begin;
      continue;
    }

    ObservationIterator End = std::next(Begin);
    while (End != PP.end() && hasSameMergeClass(*Begin, *End))
      ++End;

    MergeClass Class = getMergeClass(*Begin);
    if (Class == MergeClass::Contiguous) {
      ObservationIterator SymBegin = Begin;
      while (SymBegin != End && SymBegin->hasConcreteRange())
        ++SymBegin;
      if (SymBegin == End) {
        // Pure concrete fast path: untouched O(C) linear sweep.
        Changed |= mergeConcreteRange(PP, Begin, End, SE, InvalidationOracle);
      } else {
        Changed |= mergeMixedContiguousRun(PP, Begin, SymBegin, End, SE, Oracle,
                                           Context);
      }
    } else {
      Changed |= mergeNonConcretePairwise(PP, Begin, End, SE,
                                          /*Oracle=*/nullptr, Context);
      if (Class == MergeClass::Periodic)
        Changed |= mergeInterleavedRange(PP, Begin, End, InvalidationOracle);
    }
    Begin = End;
  }
  return Changed;
}

} // namespace

PreservedAnalyses LocationMergePass::run(MAIRGraph &G,
                                         MAIRGraphAnalysisManager &AM) {
  MAIRStatScope Scope("locationmerge", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  const bool NeedsOracle = any_of(G, [](const ProgramPoint &PP) {
    return PP.size() > 1 && any_of(PP, [](const Observation &Obs) {
             return Obs.isMergeable() && !Obs.hasConcreteRange();
           });
  });
  ScalarEvolution *SE = NeedsOracle ? getOptionalSE(G, AM) : nullptr;
  SymbolicRangeOracle *Oracle = nullptr;
  SymbolicRangeOracle *InvalidationOracle =
      AM.isPassRegistered<SymbolicRangeAnalysis>()
          ? AM.getCachedResult<SymbolicRangeAnalysis>(G)
          : nullptr;
  std::optional<SymbolicRangeOracle> FallbackOracle;
  if (NeedsOracle) {
    if (AM.isPassRegistered<SymbolicRangeAnalysis>()) {
      Oracle = &AM.getResult<SymbolicRangeAnalysis>(G);
    } else {
      AssumptionCache *AC =
          isSymbolicSolverEnabled() ? getOptionalAC(G, AM) : nullptr;
      FallbackOracle.emplace(G, SE, AC, getOptionalLVI(G, AM));
      Oracle = &*FallbackOracle;
    }
    InvalidationOracle = Oracle;
  }

  bool Changed = false;
  for (ProgramPoint &PP : G)
    Changed |= mergeLocations(PP, SE, Oracle, InvalidationOracle);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
