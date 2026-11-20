#pragma once

#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SparseBitVector.h"
#include "llvm/ADT/TinyPtrVector.h"

#include <map>
#include <utility>
#include <vector>

namespace mair {

/// Which program points can witness the observations of which others.
///
/// A source program point reaches a target when a path of one or more typed
/// edges leads from it to the target. This is a may-union over paths, not a
/// CFG intersection. A PostDom edge that iterates a cycle is open only to
/// observations that are invariant in that cycle, so there is one relation
/// for each queried combination of closed cycles and barrier profiles. An
/// unknown allocation bound closes all lifetime edges in a shared profile.
/// A named lifetime slot is checked on the candidate path.
/// Program points in one strongly connected component are reached by the
/// same sources, so the sets are stored per component.
class RedundantObservationInfo {
  struct Reachability {
    std::vector<unsigned> ComponentOf;
    std::vector<llvm::SparseBitVector<>> ReachingSources;
    /// Per component, the number of observations in its reaching sources.
    std::vector<unsigned> NumReachingObservations;

    const llvm::SparseBitVector<> &sourcesFor(unsigned Target) const {
      return ReachingSources[ComponentOf[Target]];
    }
  };

  struct EnabledEdge {
    unsigned From;
    unsigned BlockedProfiles;
    uint64_t ClosedCycle;
    llvm::TinyPtrVector<const llvm::Value *> LifetimeSlots;

    bool isOpen(uint64_t Closed, unsigned Profiles) const {
      return !(ClosedCycle & Closed) && !(BlockedProfiles & Profiles);
    }
  };

  struct Restrictions {
    unsigned Profiles;
    const llvm::Value *MarkedSlot;
  };

  llvm::DenseMap<const ProgramPoint *, unsigned> PointIndex;
  std::vector<const ProgramPoint *> Points;
  /// The cycles iterated along the edges of the graph. Bit I of a mask closes
  /// the edges that iterate IteratedCycles[I].
  llvm::SmallVector<const llvm::Cycle *, 4> IteratedCycles;
  std::vector<llvm::SmallVector<EnabledEdge, 2>> Predecessors;
  llvm::BitVector IsSource;
  unsigned RestrictedProfiles = 0;
  unsigned MotionRestrictedProfiles = 0;
  llvm::DenseSet<const llvm::Value *> MarkedSlots;
  mutable std::map<std::pair<uint64_t, unsigned>, Reachability> Cache;

  uint64_t closedCycles(const Observation &Obs) const;
  Restrictions restrictions(const Observation &Obs) const;
  const Reachability &getReachability(uint64_t Closed, unsigned Profiles) const;
  bool hasSlotPath(unsigned Source, unsigned Target, uint64_t Closed,
                   unsigned Profiles, const llvm::Value *Slot,
                   const Reachability &Reach) const;

public:
  static constexpr unsigned LifetimeRestriction = 1u << 8;
  size_t getNumReachabilityTables() const { return Cache.size(); }
  unsigned getMotionRestrictedProfiles() const {
    return MotionRestrictedProfiles;
  }

  /// Find a covering observation outside \p ExcludedSources whose program
  /// point reaches that of \p Obs, or return nullptr if none exists.
  /// \p SE is passed on to Observation::covers. A witness must also be
  /// invariant in every iterated cycle that \p Obs is invariant in, so that
  /// an edge open to \p Obs is open to the witness too. The same path must
  /// admit both observations' barrier profiles.
  const Observation *
  findWitness(const Observation &Obs,
              const llvm::DenseSet<const Observation *> &ExcludedSources,
              llvm::ScalarEvolution *SE = nullptr) const;
  bool isCovered(const Observation &Obs,
                 const llvm::DenseSet<const Observation *> &ExcludedSources,
                 llvm::ScalarEvolution *SE = nullptr) const {
    return findWitness(Obs, ExcludedSources, SE) != nullptr;
  }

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
