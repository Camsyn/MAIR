#include "MAIR/MAIRPostOpt.h"

#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/SourceMgr.h"
#include "gtest/gtest.h"

#include <optional>
#include <string>

using namespace llvm;
using namespace mair;

namespace {

// @lowered carries MAIR's mark, @user does not. Both hold the same
// foldable arithmetic and a promotable stack slot.
constexpr const char *ModuleText = R"IR(
define i64 @lowered(i32 %n) #0 {
entry:
  %slot = alloca i64, align 8
  %a = zext i32 %n to i64
  %b = zext i64 %a to i67
  %c = mul i67 %b, 4
  %d = trunc i67 %c to i64
  store i64 %d, ptr %slot, align 8
  br label %exit
exit:
  %e = load i64, ptr %slot, align 8
  ret i64 %e
}

define i64 @user(i32 %n) {
entry:
  %slot = alloca i64, align 8
  %a = zext i32 %n to i64
  %b = zext i64 %a to i67
  %c = mul i67 %b, 4
  %d = trunc i67 %c to i64
  store i64 %d, ptr %slot, align 8
  %e = load i64, ptr %slot, align 8
  ret i64 %e
}
)IR";

struct PostOptRun {
  LLVMContext Ctx;
  std::unique_ptr<Module> M;

  PostOptRun(OptimizationLevel Level, StringRef Mark,
             const MAIRPostOptConfig *Config = nullptr) {
    SMDiagnostic Err;
    std::string Text = ModuleText;
    Text += "attributes #0 = { \"mair-post-opt\"=\"" + Mark.str() + "\" }\n";
    M = parseAssemblyString(Text, Err, Ctx);
    if (!M)
      return;
    LoopAnalysisManager LAM;
    FunctionAnalysisManager FAM;
    CGSCCAnalysisManager CGAM;
    ModuleAnalysisManager MAM;
    PassBuilder PB;
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
    if (Config)
      MAIRPostOptPass(Level, *Config).run(*M, MAM);
    else
      MAIRPostOptPass(Level).run(*M, MAM);
  }

  Function &get(StringRef Name) { return *M->getFunction(Name); }
};

unsigned countOpcode(Function &F, unsigned Opcode) {
  unsigned N = 0;
  for (Instruction &I : instructions(F))
    N += I.getOpcode() == Opcode;
  return N;
}

TEST(MAIRPostOpt, CleansUpOnlyMarkedFunctions) {
  PostOptRun Run(OptimizationLevel::O2, "");
  ASSERT_TRUE(Run.M);
  Function &Lowered = Run.get("lowered");
  Function &User = Run.get("user");
  EXPECT_FALSE(Lowered.hasFnAttribute(MAIRPostOptAttr));
  // The i67 detour folds away.
  EXPECT_EQ(countOpcode(Lowered, Instruction::Trunc), 0u);
  EXPECT_EQ(countOpcode(User, Instruction::Trunc), 1u);
  EXPECT_EQ(countOpcode(User, Instruction::Alloca), 1u);
}

TEST(MAIRPostOpt, PromotesSlotsWhenAsked) {
  PostOptRun Run(OptimizationLevel::O2, MAIRPostOptMem2Reg);
  ASSERT_TRUE(Run.M);
  Function &Lowered = Run.get("lowered");
  EXPECT_FALSE(Lowered.hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(Lowered, Instruction::Alloca), 0u);
  EXPECT_EQ(countOpcode(Lowered, Instruction::Load), 0u);
  EXPECT_EQ(countOpcode(Run.get("user"), Instruction::Alloca), 1u);
}

TEST(MAIRPostOpt, OnlyDropsTheMarkAtO0) {
  PostOptRun Run(OptimizationLevel::O0, MAIRPostOptMem2Reg);
  ASSERT_TRUE(Run.M);
  Function &Lowered = Run.get("lowered");
  EXPECT_FALSE(Lowered.hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(Lowered, Instruction::Trunc), 1u);
  EXPECT_EQ(countOpcode(Lowered, Instruction::Alloca), 1u);
}

MAIRPostOptConfig parseConfig(StringRef Text) {
  Expected<MAIRPostOptConfig> Config = MAIRPostOptConfig::parse(Text);
  if (!Config) {
    ADD_FAILURE() << toString(Config.takeError());
    return MAIRPostOptConfig();
  }
  return std::move(*Config);
}

std::string parseError(StringRef Text) {
  Expected<MAIRPostOptConfig> Config = MAIRPostOptConfig::parse(Text);
  if (Config)
    return "";
  return toString(Config.takeError());
}

TEST(MAIRPostOptConfig, MapsLevelsToPipelines) {
  MAIRPostOptConfig Config = parseConfig(R"(
# Comments and blank lines are skipped.

O1 = instcombine
  O3=early-cse , instcombine   # trailing comment
default = simplifycfg
)");
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::O1), "instcombine");
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::O2), "simplifycfg");
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::O3), "early-cse,instcombine");
  // Os and Oz run at speedup level 2: they take O2's pipeline.
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::Os), "simplifycfg");
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::Oz), "simplifycfg");
}

TEST(MAIRPostOptConfig, LeavesUnlistedLevelsToTheDefaultPipeline) {
  MAIRPostOptConfig Config = parseConfig("O2 = instcombine\n");
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::O1), std::nullopt);
  EXPECT_EQ(Config.getPipeline(OptimizationLevel::O2), "instcombine");
  // An empty pipeline is a pipeline without passes, not the default.
  MAIRPostOptConfig Empty = parseConfig("O2 =\n");
  EXPECT_EQ(Empty.getPipeline(OptimizationLevel::O2), "");
}

TEST(MAIRPostOptConfig, RejectsMalformedLines) {
  EXPECT_NE(parseError("O2 instcombine\n").find("line 1: expected"),
            std::string::npos);
  EXPECT_NE(parseError("\nOs = instcombine\n").find("line 2: unknown level"),
            std::string::npos);
  EXPECT_NE(parseError("O1 = instcombine\nO1 = sccp\n")
                .find("line 2: O1 given twice"),
            std::string::npos);
  EXPECT_NE(parseError("O2 = not-a-pass\n").find("line 1:"), std::string::npos);
}

TEST(MAIRPostOpt, RunsTheConfiguredPipeline) {
  // InstSimplify alone does not fold the i67 detour, InstCombine does.
  MAIRPostOptConfig Simplify = parseConfig("O2 = instsimplify\n");
  PostOptRun Kept(OptimizationLevel::O2, "", &Simplify);
  ASSERT_TRUE(Kept.M);
  EXPECT_FALSE(Kept.get("lowered").hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(Kept.get("lowered"), Instruction::Trunc), 1u);

  // O1 is not configured: the default pipeline runs.
  PostOptRun Default(OptimizationLevel::O1, "", &Simplify);
  ASSERT_TRUE(Default.M);
  EXPECT_EQ(countOpcode(Default.get("lowered"), Instruction::Trunc), 0u);
}

TEST(MAIRPostOpt, SkipsDefaultPassesOnNoneMarkUnlessConfigured) {
  PostOptRun Default(OptimizationLevel::O2, MAIRPostOptNone);
  ASSERT_TRUE(Default.M);
  Function &Lowered = Default.get("lowered");
  EXPECT_FALSE(Lowered.hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(Lowered, Instruction::Trunc), 1u);
  EXPECT_EQ(Lowered.size(), 2u);

  // Explicit tuning configs still run on every lowered function.
  MAIRPostOptConfig Explicit = parseConfig("O2 = instcombine\n");
  PostOptRun Configured(OptimizationLevel::O2, MAIRPostOptNone, &Explicit);
  ASSERT_TRUE(Configured.M);
  EXPECT_FALSE(Configured.get("lowered").hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(Configured.get("lowered"), Instruction::Trunc), 0u);
}

TEST(MAIRPostOpt, RunsOnlyRequestedStageForTieredMarks) {
  PostOptRun OnlyIC(OptimizationLevel::O2, MAIRPostOptInstCombine);
  ASSERT_TRUE(OnlyIC.M);
  EXPECT_FALSE(OnlyIC.get("lowered").hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(OnlyIC.get("lowered"), Instruction::Trunc), 0u);
  EXPECT_EQ(OnlyIC.get("lowered").size(), 2u);

  PostOptRun OnlyCFG(OptimizationLevel::O2, MAIRPostOptCFG);
  ASSERT_TRUE(OnlyCFG.M);
  EXPECT_FALSE(OnlyCFG.get("lowered").hasFnAttribute(MAIRPostOptAttr));
  EXPECT_EQ(countOpcode(OnlyCFG.get("lowered"), Instruction::Trunc), 1u);
  EXPECT_EQ(OnlyCFG.get("lowered").size(), 1u);
}

} // namespace
