#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitmaskEnum.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Instruction.h"

#include <algorithm>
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

/// What one instruction contributes under a policy: its causes in one
/// direction, and its paired events. The core only cancels a pair: an open
/// that a later close matches leaves nothing behind, and what remains is an
/// unmatched open or close. ASan records the lifetime markers of a stack
/// slot this way. Clang emits such markers nested, so the markers of a
/// function pair without interleaving and counting them suffices.
struct BarrierEffect {
  BarrierCause Causes = BarrierCause::None;
  /// Events that a close may match.
  unsigned Opens = 0;
  /// Events that match an earlier open.
  unsigned Closes = 0;
  /// An open that no close can match, such as one from llvm.stackrestore,
  /// which unpoisons whatever dynamic allocas are still live.
  bool PersistentOpen = false;
};

/// The unmatched events of a contiguous range, in program order.
struct UnmatchedEvents {
  unsigned Opens = 0;
  unsigned Closes = 0;
  bool PersistentOpen = false;

  /// Append \p Effect. A close matches an open that came before it.
  void append(const BarrierEffect &Effect) {
    unsigned Matched = std::min(Opens, Effect.Closes);
    Opens -= Matched;
    Closes += Effect.Closes - Matched;
    Opens += Effect.Opens;
    PersistentOpen |= Effect.PersistentOpen;
  }

  bool operator==(const UnmatchedEvents &Other) const {
    return Opens == Other.Opens && Closes == Other.Closes &&
           PersistentOpen == Other.PersistentOpen;
  }
};

/// The barriers between two program points: their causes, and whether the
/// policy recorded an event that an object may not cross. The core only
/// merges the flag and asks the policy which objects it restricts; only the
/// policy that records an event knows what it means.
class BarrierSummary {
  BarrierCause Causes = BarrierCause::None;
  bool Fact = false;

public:
  BarrierSummary() = default;
  BarrierSummary(BarrierCause Causes, bool Fact = false)
      : Causes(Causes), Fact(Fact) {}

  BarrierCause getCauses() const { return Causes; }
  /// Whether the range holds an unmatched event that the objects the policy
  /// names may not cross.
  bool hasFact() const { return Fact; }
  bool isNone() const { return Causes == BarrierCause::None && !Fact; }
  bool isAlways() const { return Causes == BarrierCause::Always; }

  /// Add barriers; return whether this summary changed. Always absorbs every
  /// other cause and fact.
  bool add(BarrierCause More);
  /// Combine the barriers of two paths to the same point.
  bool add(const BarrierSummary &Other) {
    bool Changed = add(Other.Causes);
    if (Other.Fact && !Fact) {
      Fact = true;
      Changed = true;
    }
    return Changed;
  }
  static BarrierSummary combine(BarrierSummary Left,
                                const BarrierSummary &Right) {
    Left.add(Right);
    return Left;
  }
  /// The part of \p Now that \p Before does not have, for propagating what
  /// a block newly contributes to its successors.
  static BarrierSummary growth(const BarrierSummary &Now,
                               const BarrierSummary &Before) {
    BarrierSummary Delta(Now.Causes & ~Before.Causes);
    if (Now.Fact && !Before.Fact)
      Delta.Fact = true;
    return Delta;
  }

  friend bool operator==(const BarrierSummary &Left,
                         const BarrierSummary &Right) {
    return Left.Causes == Right.Causes && Left.Fact == Right.Fact;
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
  /// Whether the policy's events restrict this object. The policy decides
  /// what an event means, so this is all the core knows about them.
  bool FactsRestrict = true;

  bool admits(const BarrierSummary &Barrier) const {
    if (any(Barrier.getCauses() & Blocked))
      return false;
    return !(FactsRestrict && Barrier.hasFact());
  }
};

/// How a sanitizer classifies barriers and which objects may ignore them.
/// Objects ignore causes by the generic rules on BarrierCause; \p AlsoIgnores
/// adds the causes that a sanitizer knows an object to ignore as well.
struct MAIRBarrierPolicy {
  using Classifier = BarrierEffect (*)(const llvm::Instruction &I,
                                       bool Forward);
  using ObjectRule = BarrierCause (*)(const MemoryObject &Object);
  using FactRule = bool (*)(const MemoryObject &Object);

  /// The barriers of an instruction in one direction: forward for an earlier
  /// witness, backward for a later one. Null means no barriers.
  Classifier Classify = nullptr;
  ObjectRule AlsoIgnores = nullptr;
  /// Which facts of a barrier restrict \p Object, for a policy that records
  /// facts. Null means every fact restricts every object.
  FactRule FactsRestrict = nullptr;
  /// Whether every object may be reachable from another thread.
  bool AssumeCaptured = false;

  BarrierEffect classify(const llvm::Instruction &I, bool Forward) const {
    return Classify ? Classify(I, Forward) : BarrierEffect{};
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
  static BarrierEffect classifyByTraits(const llvm::Instruction &I,
                                        bool Forward) {
    if (!isBarrierOf<Trait>(I, Forward)) {
      if constexpr (!std::is_same_v<Trait, LocalTrait>)
        return {isBarrierOf<LocalTrait>(I, Forward) ? BarrierCause::Always
                                                    : BarrierCause::None};
      return {BarrierCause::None};
    }
    if constexpr (!std::is_same_v<Trait, LocalTrait>)
      if (!isBarrierOf<LocalTrait>(I, Forward))
        return {BarrierCause::Sync};
    return {BarrierCause::Always};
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
    /// The events of the instruction, kept to reduce a range as a whole.
    BarrierEffect Effect;
    BarrierSummary Forward, Backward;
    const BarrierSummary &get(bool IsForward) const {
      return IsForward ? Forward : Backward;
    }
  };
  llvm::DenseMap<const llvm::Instruction *, Site> Sites;
  llvm::DenseMap<const llvm::BasicBlock *, Site> Blocks;

  static const BarrierSummary &none();
  /// Whether the unmatched events of a range stop coverage in one direction.
  /// Forward, an earlier witness cannot represent a later access once the
  /// range closes a lifetime that was open at the witness. Backward, a later
  /// witness cannot represent an earlier access once the range leaves a
  /// lifetime open, or unpoisons dynamic allocas with llvm.stackrestore.
  static bool blocks(const UnmatchedEvents &Events, bool Forward) {
    return Forward ? Events.Closes > 0
                   : Events.Opens > 0 || Events.PersistentOpen;
  }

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
