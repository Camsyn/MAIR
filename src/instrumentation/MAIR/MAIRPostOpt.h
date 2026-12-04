#pragma once

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/Support/Error.h"

#include <optional>
#include <string>

namespace mair {

/// MAIRGraph::instantiate leaves this attribute on a function it lowered
/// observations into, asking MAIRPostOptPass to clean the function up.
inline constexpr llvm::StringLiteral MAIRPostOptAttr = "mair-post-opt";
/// The attribute's value when the lowering also left promotable stack slots
/// in the entry block: the cleanup then starts with mem2reg.
inline constexpr llvm::StringLiteral MAIRPostOptMem2Reg = "mem2reg";
/// Lowering emitted scalar expressions without changing the CFG: default
/// cleanup runs only InstCombine.
inline constexpr llvm::StringLiteral MAIRPostOptInstCombine = "instcombine";
/// Lowering split edges or inserted guards without scalar expressions: default
/// cleanup runs only SimplifyCFG.
inline constexpr llvm::StringLiteral MAIRPostOptCFG = "cfg";
/// Lowering emitted neither scalar expressions, CFG splits, nor stack slots:
/// default cleanup only removes the mark, while an explicit config still runs.
inline constexpr llvm::StringLiteral MAIRPostOptNone = "none";

/// Cleanup pipelines that replace the default one, for tuning and testing.
/// The text has one `KEY = PIPELINE` per line; `#` starts a comment. KEY is
/// O1, O2 or O3, or `default` for the levels not listed. PIPELINE is a
/// function pipeline in `opt -passes` syntax, whitespace aside, and may be
/// empty. Os and Oz run
/// at speedup level 2 and take O2's pipeline. A level without a pipeline
/// runs the default one. mem2reg still runs first where MAIR asks for it.
class MAIRPostOptConfig {
  std::optional<std::string> Pipelines[3];
  std::optional<std::string> Default;

public:
  /// Each pipeline is parsed here, so that errors point at their line.
  static llvm::Expected<MAIRPostOptConfig> parse(llvm::StringRef Text);
  std::optional<llvm::StringRef>
  getPipeline(llvm::OptimizationLevel Level) const;
};

/// Clean up the IR MAIR lowered. A sanitizer instantiates MAIR at Clang's
/// sanitizer position, after the optimization pipeline, and only code
/// generation follows. The lowering emits each expression as it is in the
/// graph: subexpressions repeat, integers are as wide as the expression
/// needs, guards are SSA phis of constants. The pass runs only on the
/// functions MAIRGraph::instantiate marked, and removes the mark. At O0, or
/// with -mair-post-opt=false, it only removes the mark. Without \p Config,
/// the configuration is read from the file -mair-post-opt-config names, or
/// else MAIR_POST_OPT_CONFIG; without either the default pipeline runs.
class MAIRPostOptPass : public llvm::PassInfoMixin<MAIRPostOptPass> {
  llvm::OptimizationLevel Level;
  std::optional<MAIRPostOptConfig> Config;

public:
  explicit MAIRPostOptPass(llvm::OptimizationLevel Level) : Level(Level) {}
  MAIRPostOptPass(llvm::OptimizationLevel Level, MAIRPostOptConfig Config)
      : Level(Level), Config(std::move(Config)) {}
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace mair
