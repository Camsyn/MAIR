#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitmaskEnum.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/TinyPtrVector.h"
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

/// The barriers between two program points: their causes, and the facts a
/// policy attaches to them. The core only merges facts and asks the policy
/// whether an object may cross them; only the policy that records a fact
/// knows what it means. ASan, for example, records a fact for every stack
/// lifetime marker, which no stack or unknown object may cross.
class BarrierSummary {
  BarrierCause Causes = BarrierCause::None;
  bool UnnamedFact = false;
  llvm::TinyPtrVector<const llvm::Value *> Facts;

public:
  BarrierSummary() = default;
  BarrierSummary(BarrierCause Causes) { add(Causes); }

  BarrierCause getCauses() const { return Causes; }
  /// The facts as the policy named them, for dumps.
  llvm::ArrayRef<const llvm::Value *> getFacts() const { return Facts; }
  /// Whether the policy recorded a fact it could not name.
  bool hasUnnamedFact() const { return UnnamedFact; }
  bool hasFacts() const { return UnnamedFact || !Facts.empty(); }
  bool isNone() const { return Causes == BarrierCause::None && !hasFacts(); }
  bool isAlways() const { return Causes == BarrierCause::Always; }

  /// Add barriers; return whether this summary changed. Always absorbs every
  /// other cause and fact.
  bool add(BarrierCause More);
  /// Add a fact, or an unnamed one when \p Fact is null.
  bool addFact(const llvm::Value *Fact);
  bool add(const BarrierSummary &Other);
  static BarrierSummary combine(BarrierSummary Left,
                                const BarrierSummary &Right) {
    Left.add(Right);
    return Left;
  }
  /// The part of \p Now that \p Before does not have, for propagating what
  /// a block newly contributes to its successors.
  static BarrierSummary growth(const BarrierSummary &Now,
                               const BarrierSummary &Before);

  friend bool operator==(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return Left.Causes == Right.Causes &&
           Left.UnnamedFact == Right.UnnamedFact &&
           llvm::equal(Left.Facts, Right.Facts);
  }
  friend bool operator!=(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return !(Left == Right);
  }
};

/// The barriers that the observations of one memory object cannot cross.
struct BarrierRestriction {
  /// The causes that the object does not ignore. Always is among them.
  BarrierCause Blocked =
      BarrierCause::Sync | BarrierCause::Free | BarrierCause::Always;
  /// Whether any barrier fact restricts this object. The policy decides what
  /// a fact means, so this is all the core knows about them.
  bool FactsRestrict = true;

  bool admits(const BarrierSummary &Barrier) const {
    if (any(Barrier.getCauses() & Blocked))
      return false;
    return !(FactsRestrict && Barrier.hasFacts());
  }
};

/// How a sanitizer classifies barriers and which objects may ignore them.
/// Objects ignore causes by the generic rules on BarrierCause; \p AlsoIgnores
/// adds the causes that a sanitizer knows an object to ignore as well.
struct MAIRBarrierPolicy {
  using Classifier = BarrierSummary (*)(const llvm::Instruction &I,
                                        bool Forward);
  using ObjectRule = BarrierCause (*)(const MemoryObject &Object);
  using FactRule = bool (*)(const MemoryObject &Object);

  /// The barriers of an instruction in one direction: forward for an earlier
  /// witness, backward for a later one. Null means no barriers.
  Classifier Classify = nullptr;
  ObjectRule AlsoIgnores = nullptr;
  /// Whether the facts of a barrier restrict \p Object, for a policy that
  /// records facts. Null means they restrict every object.
  FactRule FactsRestrict = nullptr;
  /// Whether every object may be reachable from another thread.
  bool AssumeCaptured = false;

  BarrierSummary classify(const llvm::Instruction &I, bool Forward) const {
    return Classify ? Classify(I, Forward) : BarrierSummary();
  }
  bool factsRestrict(const MemoryObject &Object) const {
    return !FactsRestrict || FactsRestrict(Object);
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
