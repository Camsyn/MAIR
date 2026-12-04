#include "MAIR/MAIR.h"
#include "MAIR/MAIRDump.h"
#include "MAIR/MAIRPasses.h"

#include "llvm/ADT/iterator.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryBuiltins.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/IR/PassInstrumentation.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace mair;

static cl::OptionCategory MAIROptions("MAIR Options");

static cl::opt<std::string>
    InputFilename(cl::Positional, cl::desc("<input LLVM IR>"), cl::init("-"),
                  cl::value_desc("filename"), cl::cat(MAIROptions));
static cl::opt<std::string> OutputFilename("o",
                                           cl::desc("Write output to <file>"),
                                           cl::value_desc("filename"),
                                           cl::init("-"), cl::cat(MAIROptions));
static cl::opt<bool> EmitLLVM("emit-llvm",
                              cl::desc("Print LLVM IR annotated with MAIR"),
                              cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool> EmitDOT("emit-dot",
                             cl::desc("Print MAIR graph as Graphviz DOT"),
                             cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool> DisableOutput("disable-output",
                                   cl::desc("Do not emit MAIR or LLVM output"),
                                   cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool>
    Og("Og", cl::desc("Run the standard MAIR Og optimization pipeline"),
       cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool>
    O1("O1", cl::desc("Run the standard MAIR O1 optimization pipeline"),
       cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool>
    O3("O3", cl::desc("Run the standard MAIR O3 optimization pipeline"),
       cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool> DistinguishVolatile(
    "distinguish-volatile",
    cl::desc("Keep volatile observations apart from all others"),
    cl::init(false), cl::cat(MAIROptions));
static cl::opt<bool> TrustConstantGlobals(
    "trust-constant-globals",
    cl::desc("Let obe delete accesses within constant globals that no other "
             "definition can replace (as ASan with -mair-asan-obe)"),
    cl::init(false), cl::cat(MAIROptions));
static cl::opt<std::string> PassPipeline("passes",
                                         cl::desc("MAIRGraph pass pipeline"),
                                         cl::value_desc("pipeline"),
                                         cl::cat(MAIROptions));
static cl::extrahelp MAIRGraphPassHelp(R"(
MAIRGraph pass names for -passes:
  com                           - Common Observation Motion
  liom                          - Loop Invariant Observation Motion
  lpoc                          - Loop Periodic Observation Combine
  obe                           - Object Bounds Elimination
  locationmerge                 - Location Merge
  roe                           - Redundant Observation Elimination
  roe<partial>                  - ROE including partial coverage
  simplifygraph                 - Simplify Graph
  print<stat>                   - Print MAIR Statistics
)");

/// The size of \p Base if it is a constant global whose size is exact: its
/// initializer is the one the program runs with, as ObjectSizeOffsetVisitor
/// requires in its exact mode.
static std::optional<uint64_t> getConstantGlobalSize(const Value &Base) {
  const auto *G = dyn_cast<GlobalVariable>(&Base);
  if (!G || !G->isConstant())
    return std::nullopt;
  const DataLayout &DL = G->getDataLayout();
  ObjectSizeOffsetVisitor Visitor(DL, /*TLI=*/nullptr, G->getContext());
  SizeOffsetAPInt SizeOffset = Visitor.compute(const_cast<GlobalVariable *>(G));
  if (!SizeOffset.bothKnown() || !SizeOffset.Offset.isZero())
    return std::nullopt;
  return SizeOffset.Size.getZExtValue();
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  cl::HideUnrelatedOptions(MAIROptions);
  cl::ParseCommandLineOptions(argc, argv, "MAIR optimizer utility\n");
  if (EmitLLVM && EmitDOT) {
    errs() << "-emit-llvm and -emit-dot cannot be used together\n";
    return 1;
  }

  LLVMContext Ctx;
  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseIRFile(InputFilename, Err, Ctx);
  if (!M) {
    Err.print(argv[0], errs());
    return 1;
  }

  PassInstrumentationCallbacks PIC;
  FunctionAnalysisManager FAM;
  FAM.registerPass([&] { return PassInstrumentationAnalysis(&PIC); });
  FAM.registerPass([] { return TargetLibraryAnalysis(); });
  FAM.registerPass([] { return TargetIRAnalysis(); });
  FAM.registerPass([] { return AssumptionAnalysis(); });
  FAM.registerPass([] { return DominatorTreeAnalysis(); });
  FAM.registerPass([] { return PostDominatorTreeAnalysis(); });
  FAM.registerPass([] { return llvm::LoopAnalysis(); });
  FAM.registerPass([] { return ScalarEvolutionAnalysis(); });

  MAIRGraphAnalysisManager GAM;
  registerMAIRGraphAnalyses(GAM, &PIC, &FAM);
  MAIRGraphPassManager GPM;
  if (O3 && (Og || O1 || !PassPipeline.empty())) {
    errs() << "-O3 cannot be combined with -Og, -O1 or -passes\n";
    return 1;
  }
  if ((Og || O1) && !PassPipeline.empty()) {
    errs() << "-Og/-O1 cannot be combined with -passes\n";
    return 1;
  }
  if (Og && O1) {
    errs() << "-Og cannot be combined with -O1\n";
    return 1;
  }
  if (Og) {
    buildMAIRGraphOgPipeline(GPM);
  } else if (O1) {
    buildMAIRGraphO1Pipeline(GPM);
  } else if (O3) {
    buildMAIRGraphO3Pipeline(GPM);
  } else if (!PassPipeline.empty()) {
    if (Error Err = parseMAIRGraphPassPipeline(GPM, PassPipeline)) {
      errs() << toString(std::move(Err)) << "\n";
      return 1;
    }
  }

  if (EmitDOT) {
    unsigned NumDefinitions =
        count_if(*M, [](const Function &F) { return !F.isDeclaration(); });
    if (NumDefinitions != 1) {
      errs() << "-emit-dot expects exactly one function definition; found "
             << NumDefinitions << "\n";
      return 1;
    }
  }

  std::unique_ptr<ToolOutputFile> OutputFile;
  raw_ostream *OutputOS = &outs();
  if (!DisableOutput) {
    std::error_code EC;
    OutputFile =
        std::make_unique<ToolOutputFile>(OutputFilename, EC, sys::fs::OF_Text);
    if (EC) {
      errs() << "failed to open output file '" << OutputFilename
             << "': " << EC.message() << "\n";
      return 1;
    }
    OutputOS = &OutputFile->os();
  }

  SmallVector<MAIRGraph, 8> Graphs;
  // One tracker numbers the unnamed values of all dumped functions.
  ModuleSlotTracker MST(M.get(), /*ShouldInitializeAllMetadata=*/false);
  MAIROptimizationConfig Config =
      MAIROptimizationConfig::generic(DistinguishVolatile);
  if (TrustConstantGlobals)
    Config.setTrustedObjectSize(getConstantGlobalSize);
  const bool HasPipeline = Og || O1 || O3 || !PassPipeline.empty();
  for (Function &F : *M) {
    if (F.isDeclaration())
      continue;

    normalizeMAIRLoops(F, FAM);
    MAIRGraph Graph = MAIRGraph::build(F, FAM, Config);
    if (!Graph.verify(&errs())) {
      errs() << "invalid MAIRGraph for function " << F.getName() << "\n";
      Graph.print(errs());
      return 1;
    }

    if (HasPipeline) {
      GPM.run(Graph, GAM);
      if (!Graph.verify(&errs())) {
        errs() << "invalid MAIRGraph after pass pipeline for function "
               << F.getName() << "\n";
        Graph.print(errs());
        return 1;
      }
      for (MAIRGraph *Scope : Graph.graphs())
        GAM.clear(*Scope, F.getName());
    }

    if (DisableOutput)
      continue;
    if (EmitDOT)
      dumpDOT(Graph, *OutputOS);
    else if (EmitLLVM)
      Graphs.push_back(std::move(Graph));
    else
      dumpMAIR(Graph, *OutputOS, MST);
  }

  if (EmitLLVM && !DisableOutput) {
    if (Graphs.empty()) {
      M->print(*OutputOS, nullptr);
    } else {
      SmallVector<const MAIRGraph *, 8> GraphPtrs(make_pointer_range(Graphs));
      dumpLLVM(GraphPtrs, *OutputOS);
    }
  }

  if (OutputFile)
    OutputFile->keep();

  return 0;
}
