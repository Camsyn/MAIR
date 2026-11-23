#pragma once

#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SparseBitVector.h"

#include <map>
#include <tuple>
#include <vector>

namespace mair {

/// Which program points can witness the observations of which others.
///
/// A source program point reaches a target when a path of one or more typed
/// edges leads from it to the target. This is a may-union over paths, not a
/// CFG intersection. A PostDom edge that iterates a cycle is open only to
/// observations that are invariant in that cycle, and an edge with barriers
/// only to the memory objects that can cross them. So there is one relation
/// for each combination of closed cycles and barrier restriction that some
/// observation has. Program points in one strongly connected component are
/// reached by the same sources, so the sets are stored per component.
class RedundantObservationInfo {
  struct Reachability {
    std::vector<unsigned> ComponentOf;
    std::vector<llvm::SparseBitVector<>> ReachingSources;
    /// Per component, the number of observations in its reaching sources.
    std::vector<unsigned> NumReachingObservations;
  };

  /// An edge that may propagate coverage, reversed: it is stored at its
  /// target and names its source.
  struct EnabledEdge {
    unsigned From;
    uint64_t ClosedCycle;
    BarrierSummary Barrier;
  };

  /// The closed cycles and the barrier restriction of an observation, with
  /// the restriction reduced to the barriers on the enabled edges so that
  /// objects alike in this graph share a relation. Two objects that match
  /// different facts, such as the markers of two stack slots, differ in the
  /// slot of their key.
  using RelationKey =
      std::tuple<uint64_t, uint8_t, uint8_t, const llvm::Value *, bool>;

  llvm::DenseMap<const ProgramPoint *, unsigned> PointIndex;
  std::vector<const ProgramPoint *> Points;
  /// The cycles iterated along the edges of the graph. Bit I of a mask closes
  /// the edges that iterate IteratedCycles[I].
  llvm::SmallVector<const llvm::Cycle *, 4> IteratedCycles;
  std::vector<llvm::SmallVector<EnabledEdge, 2>> Predecessors;
  llvm::BitVector IsSource;
  /// The barrier causes and facts on the enabled edges.
  BarrierCause EdgeCauses = BarrierCause::None;
  /// The slots of the facts that block an object on some enabled edge, and
  /// whether an unnamed blocking fact is among them.
  llvm::SmallPtrSet<const llvm::Value *, 8> EdgeFactSlots;
  bool EdgeHasUnnamedFact = false;
  std::map<RelationKey, Reachability> Relations;

  uint64_t closedCycles(const Observation &Obs) const;
  BarrierRestriction restrictionOf(const Observation &Obs) const;
  RelationKey relationKey(const Observation &Obs) const;
  Reachability computeReachability(uint64_t Closed,
                                   const BarrierRestriction &Restriction) const;

public:
  /// Whether an observation that is not in \p ExcludedSources, and whose
  /// program point reaches the program point of \p Obs, covers \p Obs.
  /// \p SE is passed on to Observation::covers. A witness must also be
  /// invariant in every iterated cycle that \p Obs is invariant in, so that
  /// an edge open to \p Obs is open to the witness too. A witness observes
  /// the same memory object, so the barriers \p Obs can cross are those the
  /// witness can cross.
  bool isCovered(const Observation &Obs,
                 const llvm::DenseSet<const Observation *> &ExcludedSources,
                 llvm::ScalarEvolution *SE = nullptr) const;
  size_t getNumRelations() const { return Relations.size(); }

private:
  friend class RedundantObservationAnalysis;
};

class RedundantObservationAnalysis
    : public llvm::AnalysisInfoMixin<RedundantObservationAnalysis> {
  friend llvm::AnalysisInfoMixin<RedundantObservationAnalysis>;
  static llvm::AnalysisKey Key;

public:
  using Result = RedundantObservationInfo;
  Result run(MAIRGraph &G, MAIRGraphAnalysisManager &AM);
};

} // namespace mair
