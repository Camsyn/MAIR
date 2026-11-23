#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitmaskEnum.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Instruction.h"

#include <type_traits>

namespace llvm {
class CallBase;
class Function;
class Value;
} // namespace llvm

namespace mair {

class MemoryObject;

/// Why an instruction may change what a sanitizer observes about memory, so
/// that an observation on one side of it cannot stand in for one on the
/// other. See docs/mair-barriers.md.
enum class BarrierCause : uint8_t {
  None = 0,
  /// It may synchronize with another thread, which may then change the
  /// object. An object that no other thread can reach ignores it.
  Sync = 1 << 0,
  /// It may free heap memory. An object that is not on the heap ignores it.
  Free = 1 << 1,
  /// No object ignores it. No built-in classifier produces it; a policy that
  /// takes its barriers from traits uses it for a barrier of both.
  Always = 1 << 2,
  LLVM_MARK_AS_BITMASK_ENUM(Always)
};
LLVM_ENABLE_BITMASK_ENUMS_IN_NAMESPACE();

/// What the last fact a policy recorded for a slot says about the coverage
/// that runs from the earlier program point to the later one. A policy names
/// the slot a barrier can affect; the core keeps, for each slot, the last
/// such fact of a range, because an earlier fact for the same slot no longer
/// describes the state at the later point.
enum class FactState : uint8_t {
  /// The later point is no worse observed than the earlier one, whatever the
  /// earlier one reported.
  Clear = 0,
  /// The later point may be observed differently from the earlier one.
  Blocks = 1,
  /// Two paths reached the later point with different last facts, so either
  /// may hold.
  Unknown = 2
};

/// The state a policy records for one slot. A fact that names no slot, with a
/// null \p Slot, is one whose slot the policy could not identify; unlike a
/// named fact, no object can rule it out.
struct BarrierFact {
  const llvm::Value *Slot = nullptr;
  FactState State = FactState::Blocks;

  friend bool operator==(const BarrierFact &Left, const BarrierFact &Right) {
    return Left.Slot == Right.Slot && Left.State == Right.State;
  }
  friend bool operator!=(const BarrierFact &Left, const BarrierFact &Right) {
    return !(Left == Right);
  }
};

/// The barriers between two program points: their causes, and the facts a
/// policy attaches to them. The core merges facts and asks the policy which
/// of them restrict an object; only the policy that records a fact knows what
/// it means. ASan, for example, records the stack lifetime markers of a slot.
class BarrierSummary {
  BarrierCause Causes = BarrierCause::None;
  llvm::SmallVector<BarrierFact, 2> Facts;

  const BarrierFact *findFact(const llvm::Value *Slot) const;

public:
  BarrierSummary() = default;
  BarrierSummary(BarrierCause Causes) { add(Causes); }

  BarrierCause getCauses() const { return Causes; }
  /// The facts of the range, one per slot, in the order the slots first
  /// appeared.
  llvm::ArrayRef<BarrierFact> getFacts() const { return Facts; }
  bool hasFacts() const { return !Facts.empty(); }
  bool isNone() const { return Causes == BarrierCause::None && Facts.empty(); }
  bool isAlways() const { return Causes == BarrierCause::Always; }

  /// Add barriers; return whether this summary changed. Always absorbs every
  /// other cause and fact.
  bool add(BarrierCause More);
  /// Record a fact for \p Slot. Two facts of one instruction for the same
  /// slot combine, since either may be the one that decides.
  bool addFact(const llvm::Value *Slot, FactState State);
  /// Combine the barriers of two paths to the same point: a slot that one
  /// path leaves clear and the other blocks is unknown.
  bool add(const BarrierSummary &Other);
  /// Append the barriers of a later range: its fact for a slot replaces the
  /// earlier one, which the later point no longer sees.
  bool addSequential(const BarrierSummary &Later);
  static BarrierSummary combine(BarrierSummary Left,
                                const BarrierSummary &Right) {
    Left.add(Right);
    return Left;
  }
  static BarrierSummary sequence(BarrierSummary Before,
                                 const BarrierSummary &After) {
    Before.addSequential(After);
    return Before;
  }
  /// The part of \p Now that \p Before does not have, for propagating what
  /// a block newly contributes to its successors.
  static BarrierSummary growth(const BarrierSummary &Now,
                               const BarrierSummary &Before);

  friend bool operator==(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return Left.Causes == Right.Causes && llvm::equal(Left.Facts, Right.Facts);
  }
  friend bool operator!=(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return !(Left == Right);
  }
};

/// Which of an object's facts a policy's barriers can affect.
enum class FactScope : uint8_t {
  /// None of them. A heap or global object never lies in a stack slot.
  None = 0,
  /// The facts of the object's own slot, and the facts that name no slot.
  OwnSlot = 1,
  /// Every fact. An object of unknown root may lie in any slot.
  All = 2
};

/// What a policy answers about the facts of a barrier.
struct FactPolicy {
  FactScope Scope = FactScope::All;
  /// Whether a fact that names no slot restricts the object. A stackrestore,
  /// for example, reaches only the dynamic allocas, so it leaves a static
  /// stack object alone.
  bool Unnamed = true;
};

/// The barriers that the observations of one memory object cannot cross.
struct BarrierRestriction {
  /// The causes that the object does not ignore. Always is among them.
  BarrierCause Blocked =
      BarrierCause::Sync | BarrierCause::Free | BarrierCause::Always;
  /// Which facts restrict the object, and \p Slot, its own slot, for
  /// FactScope::OwnSlot.
  FactScope Facts = FactScope::All;
  const llvm::Value *Slot = nullptr;
  bool UnnamedFactsRestrict = true;

  bool admits(const BarrierSummary &Barrier) const {
    if (any(Barrier.getCauses() & Blocked))
      return false;
    if (Facts == FactScope::None)
      return true;
    for (const BarrierFact &Fact : Barrier.getFacts()) {
      // A fact that leaves the later point no worse observed never stops the
      // coverage.
      if (Fact.State == FactState::Clear)
        continue;
      bool Restricts = Facts == FactScope::All ||
                       (Fact.Slot ? Fact.Slot == Slot : UnnamedFactsRestrict);
      if (Restricts)
        return false;
    }
    return true;
  }
};

/// How a sanitizer classifies barriers and which objects may ignore them.
/// Objects ignore causes by the generic rules on BarrierCause; \p AlsoIgnores
/// adds the causes that a sanitizer knows an object to ignore as well.
struct MAIRBarrierPolicy {
  using Classifier = BarrierSummary (*)(const llvm::Instruction &I,
                                        bool Forward);
  using ObjectRule = BarrierCause (*)(const MemoryObject &Object);
  using FactRule = FactPolicy (*)(const MemoryObject &Object);

  /// The barriers of an instruction in one direction: forward for an earlier
  /// witness, backward for a later one. Null means no barriers.
  Classifier Classify = nullptr;
  ObjectRule AlsoIgnores = nullptr;
  /// Which facts of a barrier restrict \p Object, for a policy that records
  /// facts. Null means every fact restricts every object.
  FactRule FactsRestrict = nullptr;
  /// Whether every object may be reachable from another thread.
  bool AssumeCaptured = false;

  BarrierSummary classify(const llvm::Instruction &I, bool Forward) const {
    return Classify ? Classify(I, Forward) : BarrierSummary();
  }
  FactPolicy factsRestrict(const MemoryObject &Object) const {
    return FactsRestrict ? FactsRestrict(Object) : FactPolicy{};
  }

  /// A policy whose barriers are those of \p Trait. With a different
  /// \p LocalTrait, a barrier of \p LocalTrait alone applies to objects
  /// everywhere, and one of \p Trait alone is a synchronization, which
  /// objects that no other thread can reach ignore.
  template <class Trait, class LocalTrait = Trait>
  static MAIRBarrierPolicy fromTraits(bool AssumeCaptured = false) {
    return {classifyByTraits<Trait, LocalTrait>, nullptr, nullptr,
            AssumeCaptured};
  }

private:
  template <class Trait>
  static bool isBarrierOf(const llvm::Instruction &I, bool Forward) {
    return Forward ? Trait::isForwardBarrier(I) : Trait::isBackwardBarrier(I);
  }
  template <class Trait, class LocalTrait>
  static BarrierSummary classifyByTraits(const llvm::Instruction &I,
                                         bool Forward) {
    if (!isBarrierOf<Trait>(I, Forward)) {
      if constexpr (!std::is_same_v<Trait, LocalTrait>)
        return isBarrierOf<LocalTrait>(I, Forward) ? BarrierCause::Always
                                                   : BarrierCause::None;
      return BarrierCause::None;
    }
    if constexpr (!std::is_same_v<Trait, LocalTrait>)
      if (!isBarrierOf<LocalTrait>(I, Forward))
        return BarrierCause::Sync;
    return BarrierCause::Always;
  }
};

struct DefaultBarrierTrait {
  static bool isForwardBarrier(const llvm::Instruction &) { return false; }
  static bool isBackwardBarrier(const llvm::Instruction &) { return false; }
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

bool isAcquireSync(const llvm::Instruction &I);
bool isReleaseSync(const llvm::Instruction &I);

/// Which orderings of an atomic instruction synchronize. A call that is not
/// nosync synchronizes in both directions.
enum class SyncDirection { Acquire, Release, Both };

/// The causes of the generic barrier rules for \p I:
///   - Sync: an atomic of an ordering in \p Sync, or a call without nosync;
///   - Free: a call that may free memory, i.e. without nofree.
/// Memory intrinsics are observations of their own, and SanitizerCoverage
/// callbacks are no barriers.
///
/// TODO: A later witness covers an earlier access only if the check it
/// carries runs. An instruction that may not return before the later one
/// therefore closes the backward direction. It is not one today: measure how
/// often it matters, and add it as a cause when a case needs it.
BarrierCause classifyBarrier(const llvm::Instruction &I, SyncDirection Sync);

/// The barriers of one function under a policy. Every instruction is
/// classified once in each direction; queries combine the results.
class MAIRBarrierSites {
  struct Site {
    BarrierSummary Forward, Backward;
    const BarrierSummary &get(bool IsForward) const {
      return IsForward ? Forward : Backward;
    }
  };
  llvm::DenseMap<const llvm::Instruction *, Site> Sites;
  llvm::DenseMap<const llvm::BasicBlock *, Site> Blocks;

  static const BarrierSummary &none();

public:
  MAIRBarrierSites(const llvm::Function &F, const MAIRBarrierPolicy &Policy);

  /// The barriers of one instruction.
  const BarrierSummary &at(const llvm::Instruction &I, bool Forward) const;
  /// The barriers anywhere in \p BB.
  const BarrierSummary &inBlock(const llvm::BasicBlock &BB, bool Forward) const;
  /// The barriers of a range of instructions of one block.
  BarrierSummary
  in(llvm::iterator_range<llvm::BasicBlock::const_iterator> Range,
     bool Forward) const;
  /// The barriers that can run between the witness block and each of the
  /// \p Covered blocks, which it dominates (forward) or post-dominates
  /// (backward). The blocks' own boundaries are not included.
  llvm::SmallVector<BarrierSummary>
  paths(const llvm::BasicBlock &Witness,
        llvm::ArrayRef<const llvm::BasicBlock *> Covered, bool Forward) const;
};

} // namespace mair
