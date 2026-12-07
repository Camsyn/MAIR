#pragma once

#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

namespace mair {

class SymbolicRangeOracle;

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
    unsigned WordsPerComponent = 0;
    std::vector<unsigned> ComponentOf;
    /// Contiguous bitset storage: component C owns
    /// ReachingBits[C * WordsPerComponent .. (C + 1) * WordsPerComponent).
    std::vector<uint64_t> ReachingBits;
    /// Per component, the number of observations in its reaching sources.
    std::vector<unsigned> NumReachingObservations;

    const uint64_t *componentBits(unsigned Component) const {
      return ReachingBits.data() +
             static_cast<size_t>(Component) * WordsPerComponent;
    }
    bool reaches(unsigned Component, unsigned SourceIndex) const {
      return (componentBits(Component)[SourceIndex >> 6] >>
              (SourceIndex & 63)) &
             1ULL;
    }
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
  /// objects alike in this graph share a relation.
  using RelationKey = std::tuple<uint64_t, uint8_t, bool>;

  llvm::DenseMap<const ProgramPoint *, unsigned> PointIndex;
  std::vector<const ProgramPoint *> Points;
  /// The cycles iterated along the edges of the graph. Bit I of a mask closes
  /// the edges that iterate IteratedCycles[I].
  llvm::SmallVector<const llvm::Cycle *, 4> IteratedCycles;
  std::vector<llvm::SmallVector<EnabledEdge, 2>> Predecessors;
  llvm::BitVector IsSource;
  /// The barrier causes and facts on the enabled edges.
  BarrierCause EdgeCauses = BarrierCause::None;
  bool EdgeHasFacts = false;
  llvm::SmallVector<std::pair<RelationKey, Reachability>, 2> Relations;

  const Reachability *findRelation(const RelationKey &Key) const;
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
  bool
  isCovered(const Observation &Obs,
            const llvm::SmallPtrSetImpl<const Observation *> &ExcludedSources,
            llvm::ScalarEvolution *SE = nullptr,
            SymbolicRangeOracle *Oracle = nullptr) const;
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
