#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/TinyPtrVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Instruction.h"
#include "llvm/Support/ErrorHandling.h"

namespace llvm {
class CallBase;
class TargetLibraryInfo;
} // namespace llvm

#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <variant>

namespace mair {

class MemoryObject;
class AbstractAccess;
class MaskedRegion;
struct PeriodicRegion;
/// A contiguous, masked, or explicitly periodic memory-access region.
using MemoryRegion = std::variant<AbstractAccess, MaskedRegion, PeriodicRegion>;

enum class BarrierKind : uint8_t { None = 0, Profile0 = 1, Always = UINT8_MAX };

struct BarrierSummary {
  BarrierKind Profiles;
  llvm::TinyPtrVector<const llvm::Value *> LifetimeSlots;

  BarrierSummary(BarrierKind Profiles = BarrierKind::None)
      : Profiles(Profiles) {}
  friend bool operator==(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return Left.Profiles == Right.Profiles &&
           llvm::equal(Left.LifetimeSlots, Right.LifetimeSlots);
  }
  friend bool operator!=(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return !(Left == Right);
  }
  void addSlot(const llvm::Value *Slot) {
    if (Profiles != BarrierKind::Always &&
        !llvm::is_contained(LifetimeSlots, Slot))
      LifetimeSlots.push_back(Slot);
  }
  bool blocksLifetime(const llvm::Value *Root) const {
    return !LifetimeSlots.empty() &&
           (!Root || llvm::is_contained(LifetimeSlots, Root));
  }
};

inline bool barrierBlocksProfile(BarrierKind Barrier, unsigned Profile) {
  return (static_cast<uint8_t>(Barrier) & (1u << Profile)) != 0;
}

struct BarrierProfile {
  using Predicate = bool (*)(const llvm::Instruction &);
  Predicate isForwardBarrier;
  Predicate isBackwardBarrier;
};

class MAIRBarrierPolicy {
  using Selector = unsigned (*)(const MemoryObject &, const MemoryRegion &);
  llvm::SmallVector<BarrierProfile, 3> Profiles;
  Selector Select = nullptr;
  bool AssumeCaptured = false;
  bool TrackStackLifetimes = false;

public:
  MAIRBarrierPolicy() = default;
  MAIRBarrierPolicy(std::initializer_list<BarrierProfile> Rules,
                    Selector Select, bool AssumeCaptured,
                    bool TrackStackLifetimes = false)
      : Profiles(Rules), Select(Select), AssumeCaptured(AssumeCaptured),
        TrackStackLifetimes(TrackStackLifetimes) {
    if (Profiles.size() > 8 || (Profiles.size() > 1 && !Select))
      llvm::report_fatal_error("invalid MAIR barrier profile registration");
    for (auto Profile : Profiles)
      if (!Profile.isForwardBarrier || !Profile.isBackwardBarrier)
        llvm::report_fatal_error("missing MAIR barrier predicate");
  }
  llvm::ArrayRef<BarrierProfile> profiles() const { return Profiles; }
  bool assumesObjectsMayBeCaptured() const { return AssumeCaptured; }
  bool tracksStackLifetimes() const { return TrackStackLifetimes; }
  void setObjectsMayBeCaptured(bool Assume) { AssumeCaptured = Assume; }
  unsigned select(const MemoryObject &Object,
                  const MemoryRegion &Region) const {
    if (Profiles.size() <= 1)
      return 0;
    unsigned Profile = Select(Object, Region);
    if (Profile >= Profiles.size())
      llvm::report_fatal_error("unregistered MAIR barrier profile");
    return Profile;
  }
  BarrierKind summarize(uint8_t Mask) const {
    return Mask && Mask == (1u << Profiles.size()) - 1
               ? BarrierKind::Always
               : static_cast<BarrierKind>(Mask);
  }
  BarrierSummary combine(const BarrierSummary &Left,
                         const BarrierSummary &Right) const {
    BarrierSummary Result = summarize(static_cast<uint8_t>(Left.Profiles) |
                                      static_cast<uint8_t>(Right.Profiles));
    if (Result.Profiles != BarrierKind::Always) {
      Result.LifetimeSlots = Left.LifetimeSlots;
      for (const auto *Slot : Right.LifetimeSlots)
        Result.addSlot(Slot);
    }
    return Result;
  }
};

using llvm::any_of;
using llvm::ArrayRef;
using llvm::BasicBlock;
using llvm::BitVector;
using llvm::DenseMap;
using llvm::Instruction;
using llvm::make_range;

struct DefaultBarrierTrait {
  static bool isForwardBarrier(const Instruction &) { return false; }
  static bool isBackwardBarrier(const Instruction &) { return false; }
};

/// Whether \p CB calls one of the callbacks SanitizerCoverage puts at its
/// instrumentation sites: __sanitizer_cov_trace_*, __sanitizer_cov_load* and
/// __sanitizer_cov_store*. Their implementations (libFuzzer's
/// FuzzerTracePC.cpp, the weak defaults in sanitizer_common's
/// sanitizer_coverage_libcdep_new.cpp) only record coverage, are not
/// instrumented and do not synchronize, so they change neither ASan's shadow
/// nor TSan's state. The sanitizer barrier traits let them through in both
/// directions, as calls that return. See "Barrier" in docs/mair-loops.md.
bool isSanitizerCoverageCallback(const llvm::CallBase &CB);

bool isAcquireSync(const Instruction &I);
bool isReleaseSync(const Instruction &I);
enum class SyncDirection { Acquire, Release, Both };
bool maySynchronize(const Instruction &I, SyncDirection Direction);
bool mayFreeHeap(const llvm::CallBase &Call);

llvm::SmallVector<BarrierSummary> summarizeBarrierPaths(
    const BasicBlock &Witness, ArrayRef<const BasicBlock *> Covered,
    bool Forward, const MAIRBarrierPolicy &Policy,
    const DenseMap<const BasicBlock *, BarrierSummary> &BlockBarriers);

class MAIRBarrierAnalysisCore {
public:
  /// Query barriers in one basic block interval.
  ///
  /// Null \p From means the interval starts at the block begin; null \p To
  /// means the interval ends at the block end. When both are present, \p From
  /// must strictly precede \p To and the interval excludes both endpoints.
  bool hasFwdBarrierBetween(const BasicBlock &BB, const Instruction *From,
                            const Instruction *To) {
    return hasBarrierBetween(BB, From, To, /*Forward=*/true);
  }
  bool hasBwdBarrierBetween(const BasicBlock &BB, const Instruction *From,
                            const Instruction *To) {
    return hasBarrierBetween(BB, From, To, /*Forward=*/false);
  }
  bool hasFwdBarrierPath(const BasicBlock &From, const BasicBlock &To) {
    return hasBarrierPaths(From, {&To}, /*Forward=*/true)[0];
  }
  bool hasBwdBarrierPath(const BasicBlock &From, const BasicBlock &To) {
    return hasBarrierPaths(To, {&From}, /*Forward=*/false)[0];
  }
  /// Batch forms that share one search per witness block: bit I of the result
  /// is hasFwdBarrierPath(From, *To[I]), respectively
  /// hasBwdBarrierPath(*From[I], To).
  BitVector hasFwdBarrierPaths(const BasicBlock &From,
                               ArrayRef<const BasicBlock *> To) {
    return hasBarrierPaths(From, To, /*Forward=*/true);
  }
  BitVector hasBwdBarrierPaths(ArrayRef<const BasicBlock *> From,
                               const BasicBlock &To) {
    return hasBarrierPaths(To, From, /*Forward=*/false);
  }
  bool hasFwdBarrier(const BasicBlock &BB) {
    return isBarrierBlock(BB, /*Forward=*/true);
  }
  bool hasBwdBarrier(const BasicBlock &BB) {
    return isBarrierBlock(BB, /*Forward=*/false);
  }
  bool isFwdBarrier(const Instruction &I) const {
    return isBarrier(I, /*Forward=*/true);
  }
  bool isBwdBarrier(const Instruction &I) const {
    return isBarrier(I, /*Forward=*/false);
  }

protected:
  virtual bool hasAnyBarrier(const BasicBlock &BB, bool Forward) const = 0;
  virtual bool hasAnyBarrier(const BasicBlock &BB, const Instruction *From,
                             const Instruction *To, bool Forward) const = 0;
  virtual bool isBarrier(const Instruction &I, bool Forward) const = 0;

private:
  DenseMap<const BasicBlock *, bool> FwdBarrierBBMemo;
  DenseMap<const BasicBlock *, bool> BwdBarrierBBMemo;

  bool isBarrierBlock(const BasicBlock &BB, bool Forward);
  bool hasBarrierBetween(const BasicBlock &BB, const Instruction *From,
                         const Instruction *To, bool Forward);
  BitVector hasBarrierPaths(const BasicBlock &Witness,
                            ArrayRef<const BasicBlock *> Covered, bool Forward);
};

template <class BarrierTrait = DefaultBarrierTrait>
class MAIRBarrierAnalysis final : public MAIRBarrierAnalysisCore {
  BarrierTrait Trait;

public:
  explicit MAIRBarrierAnalysis(BarrierTrait Trait = {}) : Trait(Trait) {}

protected:
  bool isBarrier(const Instruction &I, bool Forward) const override {
    return Forward ? Trait.isForwardBarrier(I) : Trait.isBackwardBarrier(I);
  }

  bool hasAnyBarrier(const BasicBlock &BB, bool Forward) const override {
    return any_of(BB,
                  [&](const Instruction &I) { return isBarrier(I, Forward); });
  }

  bool hasAnyBarrier(const BasicBlock &BB, const Instruction *From,
                     const Instruction *To, bool Forward) const override {
    assert((!From || From->getParent() == &BB) &&
           "From must belong to the queried basic block");
    assert((!To || To->getParent() == &BB) &&
           "To must belong to the queried basic block");
    assert((!From || !To || (From != To && From->comesBefore(To))) &&
           "From must strictly precede To");

    auto Begin = From ? std::next(From->getIterator()) : BB.begin();
    auto End = To ? To->getIterator() : BB.end();
    return any_of(make_range(Begin, End),
                  [&](const Instruction &I) { return isBarrier(I, Forward); });
  }
};

} // namespace mair
