#include "MAIR/MAIRPostOpt.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

#include <cstdlib>

using namespace llvm;

namespace mair {

// Off, the pass only removes MAIR's marks: tests that check what a sanitizer
// emits for an observation use it, and so can an A/B comparison.
static cl::opt<bool> ClPostOpt(
    "mair-post-opt", cl::Hidden, cl::init(true),
    cl::desc("Clean up the functions MAIR lowered observations into"));

// Build systems seldom pass -mllvm options through, so the file can also be
// named by MAIR_POST_OPT_CONFIG, as MAIR itself is turned on by MAIR.
static cl::opt<std::string> ClPostOptConfig(
    "mair-post-opt-config", cl::Hidden,
    cl::desc("File of cleanup pipelines replacing the default one "
             "(MAIRPostOptConfig); overrides MAIR_POST_OPT_CONFIG"));

static Error parsePipeline(FunctionPassManager &FPM, StringRef Text) {
  if (Text.empty())
    return Error::success();
  PassBuilder PB;
  return PB.parsePassPipeline(FPM, Text);
}

Expected<MAIRPostOptConfig> MAIRPostOptConfig::parse(StringRef Text) {
  MAIRPostOptConfig Config;
  SmallVector<StringRef, 16> Lines;
  Text.split(Lines, '\n');
  for (auto [Index, Line] : enumerate(Lines)) {
    auto Fail = [LineNo = Index + 1](const Twine &Message) {
      return createStringError("line " + Twine(LineNo) + ": " + Message);
    };
    Line = Line.split('#').first.trim();
    if (Line.empty())
      continue;
    auto [Key, Rest] = Line.split('=');
    if (Key.size() == Line.size())
      return Fail("expected 'KEY = PIPELINE'");
    Key = Key.trim();
    // Pipeline text has no whitespace of its own: allow it around commas.
    std::string Pipeline;
    for (char C : Rest)
      if (!isSpace(C))
        Pipeline += C;
    std::optional<std::string> *Slot =
        StringSwitch<std::optional<std::string> *>(Key)
            .Case("O1", &Config.Pipelines[0])
            .Case("O2", &Config.Pipelines[1])
            .Case("O3", &Config.Pipelines[2])
            .Case("default", &Config.Default)
            .Default(nullptr);
    if (!Slot)
      return Fail("unknown level '" + Key +
                  "', expected O1, O2, O3 or default");
    if (*Slot)
      return Fail(Key + " given twice");
    FunctionPassManager FPM;
    if (Error Err = parsePipeline(FPM, Pipeline))
      return Fail(toString(std::move(Err)));
    *Slot = std::move(Pipeline);
  }
  return Config;
}

std::optional<StringRef>
MAIRPostOptConfig::getPipeline(OptimizationLevel Level) const {
  unsigned Speedup = Level.getSpeedupLevel();
  assert(Speedup >= 1 && Speedup <= 3 && "no cleanup pipeline at O0");
  if (const std::optional<std::string> &Pipeline = Pipelines[Speedup - 1])
    return StringRef(*Pipeline);
  if (Default)
    return StringRef(*Default);
  return std::nullopt;
}

/// The configuration in the file named on the command line or in the
/// environment, if any. A file that cannot be read or parsed is a fatal
/// error: a test that asked for a pipeline must not silently run another.
static std::optional<MAIRPostOptConfig> loadConfig() {
  std::string Path = ClPostOptConfig;
  if (Path.empty())
    if (const char *Env = std::getenv("MAIR_POST_OPT_CONFIG"))
      Path = Env;
  if (Path.empty())
    return std::nullopt;
  ErrorOr<std::unique_ptr<MemoryBuffer>> Buffer = MemoryBuffer::getFile(Path);
  if (!Buffer)
    report_fatal_error(Twine("mair-post-opt-config: cannot read ") + Path +
                       ": " + Buffer.getError().message());
  Expected<MAIRPostOptConfig> Config =
      MAIRPostOptConfig::parse((*Buffer)->getBuffer());
  if (!Config)
    report_fatal_error(Twine("mair-post-opt-config: ") + Path + ": " +
                       toString(Config.takeError()));
  return std::move(*Config);
}

/// The default cleanup after mem2reg, the same at O1, O2 and O3. The choice
/// and the measurements behind it are in docs/mair-post-opt.md:
/// - InstCombine folds the wide integers and the expression chains the
///   lowering emits.
/// - SimplifyCFG folds guard phis and empty blocks: 2-5% of the blocks.
/// No CSE: only code generation follows, and EarlyCSE or GVN here merge the
/// addresses MAIR rebuilds into values computed further away. The IR shrinks,
/// but the longer live ranges add spills and register allocation time.
/// MachineCSE, which weighs register pressure, still runs in codegen.
static FunctionPassManager buildDefaultPipeline() {
  FunctionPassManager FPM;
  FPM.addPass(InstCombinePass());
  FPM.addPass(SimplifyCFGPass());
  return FPM;
}

PreservedAnalyses MAIRPostOptPass::run(Module &M, ModuleAnalysisManager &AM) {
  bool Clean = Level != OptimizationLevel::O0 && ClPostOpt;
  FunctionPassManager ConfiguredCleanup;
  FunctionPassManager FullCleanup;
  FunctionPassManager ICOnly;
  FunctionPassManager CFGOnly;
  FunctionPassManager Mem2Reg;
  bool HasExplicitPipeline = false;
  if (Clean) {
    if (!Config)
      Config = loadConfig();
    std::optional<StringRef> Pipeline;
    if (Config)
      Pipeline = Config->getPipeline(Level);
    if (Pipeline) {
      HasExplicitPipeline = true;
      // MAIRPostOptConfig::parse has parsed it once already.
      cantFail(parsePipeline(ConfiguredCleanup, *Pipeline));
    } else {
      FullCleanup = buildDefaultPipeline();
      ICOnly.addPass(InstCombinePass());
      CFGOnly.addPass(SimplifyCFGPass());
    }
    Mem2Reg.addPass(PromotePass());
  }
  FunctionAnalysisManager &FAM =
      AM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();
  bool Changed = false;
  for (Function &F : M) {
    Attribute Mark = F.getFnAttribute(MAIRPostOptAttr);
    if (!Mark.isValid())
      continue;
    StringRef Mode = Mark.getValueAsString();
    F.removeFnAttr(MAIRPostOptAttr);
    Changed = true;
    if (!Clean)
      continue;
    if (Mode == MAIRPostOptMem2Reg)
      FAM.invalidate(F, Mem2Reg.run(F, FAM));
    if (HasExplicitPipeline) {
      FAM.invalidate(F, ConfiguredCleanup.run(F, FAM));
      continue;
    }
    if (Mode == MAIRPostOptNone)
      continue;
    if (Mode == MAIRPostOptInstCombine)
      FAM.invalidate(F, ICOnly.run(F, FAM));
    else if (Mode == MAIRPostOptCFG)
      FAM.invalidate(F, CFGOnly.run(F, FAM));
    else
      FAM.invalidate(F, FullCleanup.run(F, FAM));
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace mair
