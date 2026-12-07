#pragma once

#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LazyValueInfo.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/PassManager.h"

namespace mair {

struct MAIRLoopExit {
  llvm::BasicBlock *Exiting = nullptr;
  llvm::BasicBlock *Exit = nullptr;
  bool IsDedicated = false;
};

class MAIRLoopInfo {
  MAIRGraph *Graph = nullptr;
  llvm::FunctionAnalysisManager *FAM = nullptr;
  llvm::Function *Func = nullptr;
  const llvm::LoopInfo *LI = nullptr;
  const llvm::DominatorTree *DT = nullptr;
  const llvm::PostDominatorTree *PDT = nullptr;
  mutable llvm::SmallDenseMap<const llvm::Loop *, bool, 4>
      LoopHasIrreducibleCFG;

public:
  static constexpr unsigned MaxMultiExitTargets = 4;

  MAIRLoopInfo() = default;
  MAIRLoopInfo(MAIRGraph &G, llvm::FunctionAnalysisManager &FAM);

  bool isAvailable() const { return Graph && FAM && Func && LI && DT && PDT; }
  const llvm::DominatorTree *getDominatorTree() const { return DT; }
  const llvm::BasicBlock *getMotionSourceBlock(const ProgramPoint &PP,
                                               const llvm::Loop &L) const {
    return getMotionSource(PP, L);
  }

  llvm::Loop *getLoopFor(const ProgramPoint &PP) const;
  bool isValueAvailableAt(const llvm::Value &V,
                          const ProgramPointSite &Site) const;
  bool isValueAvailableAt(const AbstractValue &V,
                          const ProgramPointSite &Site) const;
  bool isValueAvailableAt(const MAIRScalarExpr &Expr,
                          const ProgramPointSite &Site) const;
  bool executesOncePerRelevantIteration(const ProgramPoint &PP,
                                        const llvm::Loop &L) const;
  const llvm::SCEV *getExactExecutionCountSCEV(const ProgramPoint &PP,
                                               const llvm::Loop &L) const;
  /// How often \p PP runs in one run of \p L, for a loop that leaves on a
  /// data-dependent test and so has no backedge-taken count SCEV can compute.
  /// The count is only meaningful at \p Site, the unique exit. It is read off
  /// an induction variable that cannot have wrapped: there the variable holds
  /// Start + BTC * Step, and the result refers to that value as a
  /// SCEVUnknown. If no variable qualifies, the result is in terms of the
  /// canonical induction variable {0,+,1} of \p L, a counter
  /// materialization inserts, and \p CountsBackedges is set. Null if the
  /// loop or \p PP does not fit (docs/mair-loops.md, 数据相关的出口).
  const llvm::SCEV *
  getExitValueExecutionCountSCEV(const ProgramPoint &PP, const llvm::Loop &L,
                                 const ProgramPointSite &Site,
                                 bool *CountsBackedges = nullptr) const;
  const llvm::SCEV *
  getExecutionCountAtExitSCEV(const ProgramPoint &PP, const llvm::Loop &L,
                              const llvm::BasicBlock &ExitBB,
                              const ProgramPointSite &Site, bool &UsesExitTrip,
                              bool &UsesExitCounter,
                              bool AllowExactSCEV = true) const;
  bool isLoopInvariant(const Observation &Obs, const llvm::Loop &L) const;
  llvm::Loop *getTopInvariantLoop(const Observation &Obs,
                                  llvm::Loop &Start) const;
  bool canHoistToPreheader(const ProgramPoint &PP, const llvm::Loop &L) const;
  bool canSinkToExit(const ProgramPoint &PP, const llvm::Loop &L) const;
  bool getDedicatedExitBoundaries(
      const llvm::Loop &L,
      llvm::SmallVectorImpl<LoopProgramPoint *> &Exits) const;
  bool hasUnsupportedMultiExitCount(const llvm::Loop &L) const;
  bool canSinkToExits(const ProgramPoint &PP, const llvm::Loop &L,
                      llvm::SmallVectorImpl<LoopProgramPoint *> &Exits) const;
  MAIRGraph *findOwningScope(MAIRGraph &Start,
                             const llvm::BasicBlock &BB) const;
  ProgramPoint *
  findExitPointInScope(MAIRGraph &Scope, const ProgramPointSite &Site,
                       const ProgramPointGuard &Guard,
                       LoopProgramPoint *Boundary = nullptr) const;
  ProgramPoint *getPreheaderExit(const llvm::Loop &L) const;
  std::optional<MAIRLoopExit> describeUniqueExit(const llvm::Loop &L) const;
  ProgramPoint *getUniqueExitEntry(const llvm::Loop &L) const;
  /// Where an observation that leaves \p L through its unique exit is placed:
  /// the exit block entry if only \p L reaches that block, otherwise the exit
  /// edge. Empty if \p L has no unique exit.
  std::optional<ProgramPointSite> getExitSite(const llvm::Loop &L) const;
  /// The program point of the parent graph at \p Site, from getExitSite, with
  /// \p Guard: the exit boundary of \p L if it fits, otherwise the first match
  /// in list order. Null if there is none yet.
  ProgramPoint *findExitPoint(const llvm::Loop &L, const ProgramPointSite &Site,
                              const ProgramPointGuard &Guard) const;
  /// ScalarEvolution must come from the same FAM generation as the graph's
  /// borrowed LoopInfo; mixing snapshots would invalidate SCEV loop identity.
  llvm::ScalarEvolution &getSE() const;
  /// The assumption cache of the function, from the same FAM as getSE.
  llvm::AssumptionCache &getAssumptionCache() const;
  /// Shared FAM-cached LazyValueInfo for path-sensitive constant ranges.
  llvm::LazyValueInfo &getLVI() const;

private:
  /// The block of \p PP if an observation there may leave \p L, the loop of
  /// this graph, at all: \p PP runs unconditionally at an anchored site inside
  /// \p L. The caller checks the barrier policy for its observation.
  const llvm::BasicBlock *getMotionSource(const ProgramPoint &PP,
                                          const llvm::Loop &L) const;
  const llvm::SCEV *readExitValueExecutionCountSCEV(
      const llvm::Loop &L, const llvm::BasicBlock &ExitBB,
      const ProgramPointSite &Site, bool RunsInLastIteration,
      bool *CountsBackedges) const;
  bool isLoopInvariant(const llvm::Value *V, const llvm::Loop &L) const;
  bool isLoopInvariant(const AbstractValue &Value, const llvm::Loop &L) const;
};

class LoopAnalysis : public llvm::AnalysisInfoMixin<LoopAnalysis> {
  friend llvm::AnalysisInfoMixin<LoopAnalysis>;
  static llvm::AnalysisKey Key;

  llvm::FunctionAnalysisManager *FAM = nullptr;

public:
  using Result = MAIRLoopInfo;

  explicit LoopAnalysis(llvm::FunctionAnalysisManager *FAM = nullptr)
      : FAM(FAM) {}

  Result run(MAIRGraph &G, MAIRGraphAnalysisManager &AM);
};

/// The SCEV of \p Expr, or null if a leaf has none or the operand types do
/// not fit what ScalarEvolution builds.
const llvm::SCEV *getSCEVOf(const MAIRScalarExpr &Expr,
                            llvm::ScalarEvolution &SE);

inline llvm::ScalarEvolution *getOptionalSE(MAIRGraph &G,
                                            MAIRGraphAnalysisManager &AM) {
  if (!AM.isPassRegistered<LoopAnalysis>())
    return nullptr;
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  return Loops.isAvailable() ? &Loops.getSE() : nullptr;
}

inline llvm::AssumptionCache *getOptionalAC(MAIRGraph &G,
                                            MAIRGraphAnalysisManager &AM) {
  if (!AM.isPassRegistered<LoopAnalysis>())
    return nullptr;
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  return Loops.isAvailable() ? &Loops.getAssumptionCache() : nullptr;
}

inline llvm::LazyValueInfo *getOptionalLVI(MAIRGraph &G,
                                           MAIRGraphAnalysisManager &AM) {
  if (!AM.isPassRegistered<LoopAnalysis>())
    return nullptr;
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  return Loops.isAvailable() ? &Loops.getLVI() : nullptr;
}

} // namespace mair
