#include "MAIR/Transforms/RedundantObservationEliminationPass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/Analysis/RedundantObservationAnalysis.h"
#include "MAIR/Analysis/SymbolicRangeOracle.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Support/CheckedArithmetic.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <optional>

using namespace llvm;

#define DEBUG_TYPE "mair-redundant-observation-elimination"

STATISTIC(NumEliminatedObservations,
          "Number of redundant observations eliminated");
STATISTIC(NumEliminatedIntraObservations,
          "Number of intra-program-point redundant observations eliminated");
STATISTIC(NumEliminatedInterObservations,
          "Number of inter-program-point redundant observations eliminated");
STATISTIC(NumInputObservations,
          "Number of observations entering redundant observation elimination");
STATISTIC(NumNarrowedObservations,
          "Number of partially covered observations narrowed");

namespace mair {

namespace {

struct ConcreteRange {
  uint64_t Begin = 0;
  uint64_t End = 0;
};

struct ConcreteObservation {
  Observation *Obs = nullptr;
  uint64_t Begin = 0;
  uint64_t End = 0;
};

/// Per coverage level, the witness with the furthest end, if any.
using WitnessesByLevel = std::array<ConcreteObservation, 256>;
using WitnessesByAtomicity = std::array<WitnessesByLevel, 2>;

std::optional<ConcreteRange> getConcreteRange(const Observation &Obs) {
  if (!Obs.hasConcreteRange())
    return std::nullopt;
  const AbstractAccess &Region = *Obs.getContiguousRegion();
  uint64_t Begin = Region.getOffset().getConstant();
  std::optional<uint64_t> End =
      checkedAddUnsigned(Begin, Region.getSize().getConstant());
  if (!End)
    return std::nullopt;
  return ConcreteRange{Begin, *End};
}

bool compareForCoverage(const Observation &LHS, const Observation &RHS) {
  const MemoryObject &LObject = LHS.getMemoryObject();
  const MemoryObject &RObject = RHS.getMemoryObject();
  if (&LObject != &RObject)
    return LObject.getID() < RObject.getID();

  // A coverage sweep needs containing intervals before the intervals they may
  // eliminate: begin ascending, then end and coverage level descending.
  std::optional<ConcreteRange> LRange = getConcreteRange(LHS);
  std::optional<ConcreteRange> RRange = getConcreteRange(RHS);
  if (LRange.has_value() != RRange.has_value())
    return LRange.has_value();
  if (!LRange)
    return false;
  if (LRange->Begin != RRange->Begin)
    return LRange->Begin < RRange->Begin;
  if (LRange->End != RRange->End)
    return LRange->End > RRange->End;
  return LHS.getLevel() > RHS.getLevel();
}

bool hasCoveringWitness(const WitnessesByLevel &Witnesses,
                        const ConcreteObservation &Target) {
  // The sweep guarantees that every witness starts no later than Target.  The
  // furthest end at each covering level is therefore the only candidate needed.
  for (unsigned Level = Target.Obs->getLevel(); Level < Witnesses.size();
       ++Level) {
    const ConcreteObservation &Witness = Witnesses[Level];
    if (Witness.Obs && Witness.End >= Target.End &&
        Witness.Obs->covers(*Target.Obs).isFull())
      return true;
  }
  return false;
}

void updateWitness(WitnessesByLevel &Witnesses,
                   const ConcreteObservation &Candidate) {
  ConcreteObservation &Witness = Witnesses[Candidate.Obs->getLevel()];
  if (!Witness.Obs || Candidate.End > Witness.End)
    Witness = Candidate;
}

unsigned eraseObservations(SmallVectorImpl<Observation *> &Observations,
                           SymbolicRangeOracle *Oracle = nullptr) {
  for (Observation *Obs : Observations) {
    if (Oracle)
      Oracle->invalidate(*Obs);
    Obs->eraseFromParent();
  }
  return Observations.size();
}

/// Sweep a sorted ConcreteRun in O(C), appending covered observations to
/// Redundant and optionally collecting surviving concrete observations.
void sweepConcreteRun(ArrayRef<ConcreteObservation> ConcreteRun,
                      SmallVectorImpl<Observation *> &Redundant,
                      SmallVectorImpl<ConcreteObservation> *Survivors) {
  if (ConcreteRun.size() == 1) {
    if (Survivors && ConcreteRun.front().Obs->isDeletable())
      Survivors->push_back(ConcreteRun.front());
    return;
  }
  WitnessesByAtomicity AllWitnesses{};
  WitnessesByAtomicity MergeableWitnesses{};
  for (const ConcreteObservation &Candidate : ConcreteRun) {
    Observation &Obs = *Candidate.Obs;
    const unsigned Atomicity = Obs.isAtomic();
    bool Covered = Obs.isDeletable() &&
                   hasCoveringWitness(AllWitnesses[Atomicity], Candidate);
    if (!Covered && Obs.isDeletable() && Obs.isMergeable())
      Covered = hasCoveringWitness(MergeableWitnesses[!Atomicity], Candidate);

    if (Covered) {
      Redundant.push_back(&Obs);
      continue;
    }

    // An unmovable pinned observation (such as a CallLike memcpy/memset) only
    // absorbs *earlier* movable accesses into its ProgramPoint during
    // SimplifyGraph, so it must not cover co-located observations here; it
    // witnesses *later* program points in doInterROE.
    if (!Obs.isDeletable())
      continue;

    if (Survivors)
      Survivors->push_back(Candidate);

    updateWitness(AllWitnesses[Atomicity], Candidate);
    if (Obs.isMergeable())
      updateWitness(MergeableWitnesses[Atomicity], Candidate);
  }
}

/// Eliminate covered non-concrete observations of one memory object within PP.
/// Constant-sized affine observations sharing an anchor are swept in
/// O(S log S); remaining symbolic observations use bounded pairwise checks.
void eliminateNonConcreteRun(ProgramPoint::iterator Begin,
                             ProgramPoint::iterator End,
                             const Instruction *Context,
                             SmallVectorImpl<Observation *> &Redundant,
                             SmallVectorImpl<Observation *> &Survivors,
                             SmallPtrSetImpl<const Observation *> &Witnesses,
                             ScalarEvolution *SE, SymbolicRangeOracle *Oracle) {
  SmallPtrSet<const Observation *, 8> Deleted;
  auto CoversPair = [&](const Observation &W, const Observation &T) {
    return Oracle ? Oracle->covers(W, T, Context) : W.covers(T, SE).isFull();
  };

  // 1. O(S log S) affine-anchor sweep for constant-sized symbolic accesses when
  // the group is large enough to benefit over direct pairwise checks.
  SmallDenseMap<const Observation *, uint32_t, 16> SweptAnchorGroup;
  unsigned RunSize = std::distance(Begin, End);
  if (Oracle && RunSize > 4) {
    struct AnchoredItem {
      Observation *Obs;
      uint32_t GroupId;
      int64_t Start;
      int64_t End;
      unsigned Order;
    };
    SmallDenseMap<SymbolicAnchor, uint32_t, 8> AnchorGroups;
    SmallVector<AnchoredItem, 16> Anchored;
    unsigned Idx = 0;
    for (Observation &Obs : make_range(Begin, End)) {
      const SymbolicRange &R = Oracle->getRange(Obs);
      if (Obs.isContiguous() && R.HasConstSize && !R.StartAnchor.isOpaque()) {
        auto [It, Inserted] =
            AnchorGroups.try_emplace(R.StartAnchor, AnchorGroups.size());
        Anchored.push_back({&Obs, It->second, R.StartDelta, R.EndDelta, Idx});
      }
      ++Idx;
    }
    if (Anchored.size() > 1 && AnchorGroups.size() < Anchored.size()) {
      llvm::sort(Anchored, [](const AnchoredItem &A, const AnchoredItem &B) {
        if (A.GroupId != B.GroupId)
          return A.GroupId < B.GroupId;
        if (A.Start != B.Start)
          return A.Start < B.Start;
        if (A.End != B.End)
          return A.End > B.End;
        if (A.Obs->getLevel() != B.Obs->getLevel())
          return A.Obs->getLevel() > B.Obs->getLevel();
        return A.Order < B.Order;
      });
      for (size_t I = 0; I < Anchored.size();) {
        size_t J = I + 1;
        while (J < Anchored.size() &&
               Anchored[J].GroupId == Anchored[I].GroupId)
          ++J;
        if (J - I > 1) {
          for (size_t K = I; K < J; ++K)
            SweptAnchorGroup[Anchored[K].Obs] = Anchored[I].GroupId + 1;

          // Maintain furthest-End active witness per metadata class in O(1).
          SmallVector<size_t, 4> ActiveWitnesses;
          auto WitnessKey = [](const Observation &O) -> uint16_t {
            return (static_cast<uint16_t>(O.getLevel()) << 3) |
                   (static_cast<uint16_t>(O.isAtomic()) << 2) |
                   (static_cast<uint16_t>(O.isMergeable()) << 1) |
                   static_cast<uint16_t>(O.isVolatile());
          };
          for (size_t T = I; T < J; ++T) {
            Observation &Target = *Anchored[T].Obs;
            if (!Target.isDeletable())
              continue;
            bool Covered = false;
            for (size_t W : ActiveWitnesses) {
              if (Anchored[W].End >= Anchored[T].End &&
                  CoversPair(*Anchored[W].Obs, Target)) {
                Deleted.insert(&Target);
                Witnesses.insert(Anchored[W].Obs);
                Redundant.push_back(&Target);
                Covered = true;
                break;
              }
            }
            if (Covered)
              continue;
            const uint16_t TKey = WitnessKey(Target);
            bool Updated = false;
            for (size_t &W : ActiveWitnesses) {
              if (WitnessKey(*Anchored[W].Obs) == TKey) {
                if (Anchored[T].End > Anchored[W].End)
                  W = T;
                Updated = true;
                break;
              }
            }
            if (!Updated)
              ActiveWitnesses.push_back(T);
          }
        }
        I = J;
      }
    }
  }

  // 2. Pairwise coverage on remaining non-concrete observations (capped per
  // target so large symbolic runs stay strictly linear, skipping pairs in the
  // same already-swept constant-size anchor group).
  auto Run = make_range(Begin, End);
  const unsigned MaxProbes =
      Oracle ? Oracle->getBudget().MaxCandidatesPerTarget : 32;
  for (Observation &Target : reverse(Run)) {
    if (Deleted.contains(&Target) || Witnesses.contains(&Target) ||
        !Target.isDeletable())
      continue;
    const uint32_t TargetGroup = SweptAnchorGroup.lookup(&Target);
    unsigned Probes = 0;
    for (Observation &Witness : Run) {
      if (&Witness == &Target || Deleted.contains(&Witness) ||
          !Witness.isDeletable())
        continue;
      if (TargetGroup != 0 && TargetGroup == SweptAnchorGroup.lookup(&Witness))
        continue;
      if (++Probes > MaxProbes && Oracle)
        break;
      if (!CoversPair(Witness, Target))
        continue;
      Deleted.insert(&Target);
      Witnesses.insert(&Witness);
      Redundant.push_back(&Target);
      break;
    }
  }

  for (Observation &Obs : Run)
    if (!Deleted.contains(&Obs))
      Survivors.push_back(&Obs);
}

/// Bridge Concrete <-> Symbolic coverage within one ProgramPoint for a single
/// MemoryObject without affecting pure-concrete O(C) runs.
void eliminateCrossGroupIntra(
    ArrayRef<ConcreteObservation> SurvivingConcrete,
    ArrayRef<Observation *> SurvivingSymbolic,
    const SmallPtrSetImpl<const Observation *> &ProtectedSymbolic,
    const Instruction *Context, const Loop *ContextLoop,
    SymbolicRangeOracle &Oracle, SmallVectorImpl<Observation *> &Redundant) {
  if (SurvivingConcrete.empty() || SurvivingSymbolic.empty())
    return;

  const bool DistinguishVol = SurvivingConcrete.front()
                                  .Obs->getParent()
                                  ->getParent()
                                  ->getOptimizationConfig()
                                  .distinguishesVolatile();
  auto MetadataCompatible = [&](const Observation &W, const Observation &T) {
    if (!T.isDeletable() || W.getLevel() < T.getLevel())
      return false;
    if (W.isAtomic() != T.isAtomic() && (!W.isMergeable() || !T.isMergeable()))
      return false;
    if (DistinguishVol && W.isVolatile() != T.isVolatile())
      return false;
    return true;
  };

  SmallPtrSet<const Observation *, 8> DeletedSymbolic;
  SmallPtrSet<const Observation *, 8> ProtectedConcrete;

  // 1. Concrete covers Symbolic (preferred first so concrete checks survive
  // over symbolic ones when both cover each other).
  for (Observation *Target : SurvivingSymbolic) {
    if (ProtectedSymbolic.contains(Target) || !Target->isDeletable() ||
        (!Target->isContiguous() && !Target->isMasked()))
      continue;

    // Fast O(log C') check using outer constant bounds (KnownBits first, then
    // on-demand FAM-cached LVI path bounds).
    auto TryCoverWithOuterBounds =
        [&](std::optional<std::pair<int64_t, int64_t>> Outer) {
          if (!Outer || Outer->first < 0)
            return false;
          uint64_t SymLo = static_cast<uint64_t>(Outer->first);
          uint64_t SymHi = static_cast<uint64_t>(Outer->second);
          auto Upper =
              llvm::upper_bound(SurvivingConcrete, SymLo,
                                [](uint64_t Val, const ConcreteObservation &C) {
                                  return Val < C.Begin;
                                });
          for (auto It = SurvivingConcrete.begin(); It != Upper; ++It) {
            if (It->End >= SymHi && MetadataCompatible(*It->Obs, *Target)) {
              ProtectedConcrete.insert(It->Obs);
              DeletedSymbolic.insert(Target);
              Redundant.push_back(Target);
              return true;
            }
          }
          return false;
        };
    bool Covered =
        TryCoverWithOuterBounds(
            Oracle.getFastOuterBounds(*Target, ContextLoop)) ||
        TryCoverWithOuterBounds(Oracle.getLVIOuterBounds(*Target, Context));
    if (Covered || !Oracle.isSolverEnabled())
      continue;

    // Contextual fallback (bounded to <= 8 candidate concrete witnesses).
    unsigned Checked = 0;
    for (const ConcreteObservation &Cand : SurvivingConcrete) {
      if (!MetadataCompatible(*Cand.Obs, *Target))
        continue;
      if (++Checked > 8)
        break;
      if (Oracle.isContainedInConcrete(*Target, Cand.Begin, Cand.End,
                                       Context)) {
        ProtectedConcrete.insert(Cand.Obs);
        DeletedSymbolic.insert(Target);
        Redundant.push_back(Target);
        break;
      }
    }
  }

  // 2. Symbolic covers Concrete (for example LPOC [a, 4*n) covering a[0] at a
  // guarded loop exit, or negative-offset constant range covering [0, k)).
  SmallPtrSet<const Observation *, 8> DeletedConcrete;
  for (Observation *Witness : SurvivingSymbolic) {
    if (DeletedSymbolic.contains(Witness) || !Witness->isDeletable() ||
        !Witness->isContiguous())
      continue;
    if (!Oracle.isSolverEnabled()) {
      const SymbolicRange &RW = Oracle.getRange(*Witness);
      if (!RW.StartAnchor.isZero() || !RW.HasConstSize)
        continue;
    }
    unsigned Checked = 0;
    for (const ConcreteObservation &Cand : SurvivingConcrete) {
      Observation *Target = Cand.Obs;
      if (DeletedConcrete.contains(Target) ||
          ProtectedConcrete.contains(Target) ||
          !MetadataCompatible(*Witness, *Target))
        continue;
      if (++Checked > 16)
        break;
      if (Oracle.covers(*Witness, *Target, Context)) {
        DeletedConcrete.insert(Target);
        Redundant.push_back(Target);
      }
    }
  }
}

unsigned doIntraROE(MAIRGraph &G, ScalarEvolution *SE,
                    SymbolicRangeOracle *Oracle,
                    SymbolicRangeOracle *InvalidationOracle = nullptr) {
  SmallVector<Observation *, 16> Redundant;

  for (ProgramPoint &PP : G) {
    if (PP.size() <= 1)
      continue;
    // 1. Sort observations so containing concrete intervals precede covered
    // ones, followed by non-concrete observations of the same MemoryObject.
    PP.sort(compareForCoverage);

    const Instruction *Context = &PP.getAnchor();
    const Loop *ContextLoop =
        G.hasLoopInfo() ? G.getLoopInfo().getLoopFor(Context->getParent())
                        : nullptr;

    // 2. Process one MemoryObject run at a time.
    for (auto ObjBegin = PP.begin(); ObjBegin != PP.end();) {
      const MemoryObject &Object = ObjBegin->getMemoryObject();
      SmallVector<ConcreteObservation, 8> ConcreteRun;
      auto SymBegin = ObjBegin;
      for (; SymBegin != PP.end() && &SymBegin->getMemoryObject() == &Object;
           ++SymBegin) {
        std::optional<ConcreteRange> Range = getConcreteRange(*SymBegin);
        if (!Range)
          break;
        ConcreteRun.push_back({&*SymBegin, Range->Begin, Range->End});
      }
      auto ObjEnd = SymBegin;
      while (ObjEnd != PP.end() && &ObjEnd->getMemoryObject() == &Object)
        ++ObjEnd;

      const bool HasSymbolic = SymBegin != ObjEnd;
      if (!HasSymbolic) {
        // Pure concrete fast path: O(C) sweep with zero symbolic allocations.
        if (ConcreteRun.size() > 1)
          sweepConcreteRun(ConcreteRun, Redundant, /*Survivors=*/nullptr);
        ObjBegin = ObjEnd;
        continue;
      }

      SmallVector<ConcreteObservation, 8> SurvivingConcrete;
      if (!ConcreteRun.empty())
        sweepConcreteRun(ConcreteRun, Redundant, &SurvivingConcrete);

      SmallVector<Observation *, 8> SurvivingSymbolic;
      SmallPtrSet<const Observation *, 8> ProtectedSymbolic;
      eliminateNonConcreteRun(SymBegin, ObjEnd, Context, Redundant,
                              SurvivingSymbolic, ProtectedSymbolic, SE, Oracle);

      if (Oracle && !SurvivingConcrete.empty() && !SurvivingSymbolic.empty())
        eliminateCrossGroupIntra(SurvivingConcrete, SurvivingSymbolic,
                                 ProtectedSymbolic, Context, ContextLoop,
                                 *Oracle, Redundant);

      ObjBegin = ObjEnd;
    }
  }

  // 3. Erase all collected redundant observations in one batch before the
  // inter-program-point analysis.
  return eraseObservations(Redundant,
                           InvalidationOracle ? InvalidationOracle : Oracle);
}

/// The program points of \p G, each after every program point it reaches
/// along Dom edges: a postorder of the Dom edges, which are acyclic.
SmallVector<ProgramPoint *, 32> dominatedFirst(MAIRGraph &G) {
  SmallVector<ProgramPoint *, 32> Order;
  Order.reserve(G.size());
  SmallPtrSet<const ProgramPoint *, 32> Visited;
  SmallVector<std::pair<ProgramPoint *, unsigned>, 16> Stack;
  for (ProgramPoint &Root : G) {
    if (!Visited.insert(&Root).second)
      continue;
    Stack.push_back({&Root, 0});
    while (!Stack.empty()) {
      auto &[PP, Next] = Stack.back();
      ArrayRef<ProgramPointEdge> Children = PP->children();
      if (Next == Children.size()) {
        Order.push_back(PP);
        Stack.pop_back();
        continue;
      }
      const ProgramPointEdge &Edge = Children[Next++];
      if (Edge.isDom() && Visited.insert(&Edge.getNode()).second)
        Stack.push_back({&Edge.getNode(), 0});
    }
  }
  return Order;
}

unsigned doInterROE(MAIRGraph &G, const RedundantObservationInfo &Info,
                    ScalarEvolution *SE, SymbolicRangeOracle *Oracle,
                    SymbolicRangeOracle *InvalidationOracle = nullptr) {
  if (Info.getNumRelations() == 0)
    return 0;
  SmallPtrSet<const Observation *, 16> ExcludedSources;
  SmallVector<Observation *, 16> Redundant;

  for (ProgramPoint *PP : dominatedFirst(G)) {
    for (Observation &Obs : *PP) {
      if (!Info.isCovered(Obs, ExcludedSources, SE, Oracle))
        continue;
      ExcludedSources.insert(&Obs);
      Redundant.push_back(&Obs);
    }
  }

  return eraseObservations(Redundant,
                           InvalidationOracle ? InvalidationOracle : Oracle);
}

Observation *originalAlignedLoad(ProgramPoint &PP) {
  if (!PP.isMemoryInstSite() || !PP.hasAlwaysGuard() || PP.size() != 1)
    return nullptr;
  Observation &Obs = *PP.begin();
  const auto *Load = dyn_cast<LoadInst>(&PP.getAnchor());
  if (!Load || !Load->isSimple() || Load->getPointerAddressSpace() != 0 ||
      Load->getAlign() < Align(8) || !Obs.isRead() ||
      Obs.isPartiallyCovered() || Obs.getInstructions().size() != 1 ||
      Obs.getInstruction() != Load || !Obs.hasConcreteRange())
    return nullptr;
  const AbstractAccess &Access = *Obs.getContiguousRegion();
  uint64_t Width = Access.getSize().getConstant();
  if ((Width != 8 && Width != 16) || Access.getAlign() < Align(8))
    return nullptr;
  Observation Original =
      Observation::fromInstruction(*Load, Load->getDataLayout());
  return Access == *Original.getContiguousRegion() ? &Obs : nullptr;
}

unsigned narrowPartialOverlaps(MAIRGraph &G,
                               SymbolicRangeOracle *Oracle = nullptr) {
  if (!G.hasLoopInfo())
    return 0;
  const DominatorTree &DT = G.getDominatorTree();
  std::optional<SmallPtrSet<const Instruction *, 16>> SharedSources;
  auto HasSharedSource = [&](const Observation &Obs) {
    if (!SharedSources) {
      SharedSources.emplace();
      SmallPtrSet<const Instruction *, 32> Seen;
      for (const ProgramPoint *PP : G.getRoot().allProgramPoints())
        for (const Observation &Other : *PP)
          for (const Instruction *Source : Other.getInstructions())
            if (!Seen.insert(Source).second)
              SharedSources->insert(Source);
    }
    return SharedSources->contains(Obs.getInstruction());
  };

  unsigned Narrowed = 0;
  DenseMap<const ProgramPoint *, Observation *> Out;
  auto Order = dominatedFirst(G);
  for (ProgramPoint *PP : reverse(Order)) {
    Observation *Witness = nullptr;
    const ProgramPointEdge *Parent = nullptr;
    for (const ProgramPointEdge &Edge : PP->parents()) {
      if (!Edge.isDom())
        continue;
      if (Parent) {
        Parent = nullptr;
        break;
      }
      Parent = &Edge;
    }
    if (Parent) {
      Witness = Out.lookup(&Parent->getNode());
      if (Witness && !Parent->isOpenTo(*Witness))
        Witness = nullptr;
    }
    if (PP->empty() && !PP->isLoopProgramPoint()) {
      if (Witness)
        Out[PP] = Witness;
      continue;
    }
    Observation *Target = originalAlignedLoad(*PP);
    if (!Target)
      continue;
    Out[PP] = Target;
    const AbstractAccess &Access = *Target->getContiguousRegion();
    if (!Witness || !Target->isDeletable() ||
        Access.getSize().getConstant() != 16)
      continue;
    auto Covered = Witness->covers(*Target);
    if (Covered.State != ObservationCoverage::Partial ||
        Covered.End - Covered.Begin != 8)
      continue;
    uint64_t Start = Access.getOffset().getConstant();
    if (Covered.Begin != Start && Covered.Begin != Start + 8)
      continue;
    if (!DT.dominates(Witness->getInstruction(), Target->getInstruction()) ||
        HasSharedSource(*Witness) || HasSharedSource(*Target))
      continue;
    uint64_t Delta = Covered.Begin == Start ? 8 : 0;
    Target->retainResidual(*Witness,
                           {Access.getBase(), Start + Delta, 8,
                            commonAlignment(Access.getAlign(), Delta)});
    if (Oracle)
      Oracle->invalidate(*Target);
    Out.erase(PP);
    ++Narrowed;
  }
  return Narrowed;
}

} // namespace

PreservedAnalyses
RedundantObservationEliminationPass::run(MAIRGraph &G,
                                         MAIRGraphAnalysisManager &AM) {
  MAIRStatScope Scope("roe", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  // 1. Construct the symbolic range oracle on demand only when a multi-use
  // memory object has at least one non-concrete observation.
  const bool NeedsOracle = any_of(G, [](const ProgramPoint &PP) {
    return any_of(PP, [](const Observation &Obs) {
      return !Obs.hasConcreteRange() && Obs.getMemoryObject().getNumUses() >= 2;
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

  const unsigned NumEliminatedIntra =
      doIntraROE(G, SE, Oracle, InvalidationOracle);

  // 2. Recompute cross-block reachability on the post-intra graph and
  // eliminate inter-program-point redundancies.
  RedundantObservationInfo Info = RedundantObservationAnalysis().run(G, AM);
  const unsigned NumEliminatedInter =
      doInterROE(G, Info, SE, Oracle, InvalidationOracle);

  // 3. Optionally narrow partially covered aligned loads and record
  // statistics.
  const unsigned NumNarrowed =
      PartialCoverage ? narrowPartialOverlaps(G, InvalidationOracle) : 0;
  NumNarrowedObservations += NumNarrowed;

  const unsigned NumEliminated = NumEliminatedIntra + NumEliminatedInter;
  NumEliminatedObservations += NumEliminated;
  NumEliminatedIntraObservations += NumEliminatedIntra;
  NumEliminatedInterObservations += NumEliminatedInter;
  MAIRStatScope::add(MAIRStatField::Intra, NumEliminatedIntra);
  MAIRStatScope::add(MAIRStatField::Inter, NumEliminatedInter);
  MAIRStatScope::add(MAIRStatField::Eliminated, NumEliminated);
  MAIRStatScope::add(MAIRStatField::Narrowed, NumNarrowed);
  return NumEliminated == 0 && NumNarrowed == 0 ? PreservedAnalyses::all()
                                                : PreservedAnalyses::none();
}

} // namespace mair
