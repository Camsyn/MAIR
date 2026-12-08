#include "MAIR/Transforms/ObjectBoundsEliminationPass.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/Analysis/MAIRStatAnalysis.h"
#include "MAIR/MAIRStatLog.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LazyValueInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"

#include <optional>

using namespace llvm;

#define DEBUG_TYPE "mair-object-bounds-elimination"

STATISTIC(NumInputObservations,
          "Number of observations entering object bounds elimination");
STATISTIC(NumEliminatedObservations,
          "Number of observations within a trusted object eliminated");

namespace mair {

namespace {

using LoopGuardsMap =
    SmallDenseMap<const Loop *, ScalarEvolution::LoopGuards, 4>;

/// Proves bounds of integer SCEVs where a program point runs. SCEV comes
/// first: its ranges, those under the guards of the loop around the point,
/// and the conditions that dominate the point. Shared FAM-cached LVI comes
/// second, for the values the SCEV is made of.
class BoundsProver {
  ScalarEvolution &SE;
  LazyValueInfo &LVI;
  AssumptionCache *AC;
  const DominatorTree *DT;
  const ProgramPointSite &Site;
  Instruction &Context;
  const Loop *ContextLoop;
  LoopGuardsMap &GuardsCache;
  SmallDenseMap<const SCEV *, ConstantRange, 16> ComposedSignedCache;
  SmallDenseMap<const SCEV *, ConstantRange, 16> ComposedUnsignedCache;
  bool UsedLVI = false;

  const SCEV *applyCachedLoopGuards(const SCEV *S) {
    if (!ContextLoop)
      return S;
    auto It = GuardsCache.find(ContextLoop);
    if (It == GuardsCache.end())
      It = GuardsCache
               .try_emplace(ContextLoop, ScalarEvolution::LoopGuards::collect(
                                             ContextLoop, SE))
               .first;
    return SE.applyLoopGuards(S, It->second);
  }

  bool canQueryLVI(const Value &V) const {
    if (!V.getType()->isIntegerTy() || !DT ||
        !DT->isReachableFromEntry(Context.getParent()))
      return false;
    const Function *F = Context.getFunction();
    if (!F)
      return false;
    if (const auto *Arg = dyn_cast<Argument>(&V))
      return Arg->getParent() == F;
    if (const auto *I = dyn_cast<Instruction>(&V))
      return I->getFunction() == F && DT->dominates(I, &Context);
    return false;
  }

  /// A range of the value of \p U where Context runs: LVI sees the
  /// instruction that defines it and the conditions that lead to Context.
  ConstantRange getLeafRange(const SCEVUnknown &U) {
    Value *V = U.getValue();
    if (!canQueryLVI(*V))
      return ConstantRange::getFull(SE.getTypeSizeInBits(U.getType()));
    if (Site.isEdge() && isGuaranteedNotToBeUndef(V, AC, &Context, DT)) {
      return LVI.getConstantRangeOnEdge(
          V, const_cast<BasicBlock *>(Site.getEdgeFrom()),
          const_cast<BasicBlock *>(Site.getEdgeTo()), &Context);
    }
    // Undef must not count as a value of LVI's choice: the program runs with
    // whatever value it has.
    return LVI.getConstantRange(V, &Context, /*UndefAllowed=*/false);
  }

  /// A range of \p S built from the ranges of its operands down to the values
  /// it is made of, so that LVI's facts about those values reach \p S.
  /// Memoized per SCEV DAG node so shared subexpressions are evaluated once.
  ConstantRange getComposedRange(const SCEV *S,
                                 ConstantRange::PreferredRangeType RangePref) {
    auto &Memo = RangePref == ConstantRange::Signed ? ComposedSignedCache
                                                    : ComposedUnsignedCache;
    if (auto It = Memo.find(S); It != Memo.end())
      return It->second;

    ConstantRange Own =
        SE.getUnsignedRange(S).intersectWith(SE.getSignedRange(S), RangePref);
    if (S->getType()->isPointerTy())
      return Memo.try_emplace(S, Own).first->second;
    unsigned Width = Own.getBitWidth();
    auto Fold = [&](auto Combine) {
      ArrayRef<const SCEV *> Operands = S->operands();
      ConstantRange Result = getComposedRange(Operands.front(), RangePref);
      for (const SCEV *Operand : Operands.drop_front())
        Result = Combine(Result, getComposedRange(Operand, RangePref));
      return Result;
    };
    ConstantRange Composed = ConstantRange::getFull(Width);
    switch (S->getSCEVType()) {
    case scConstant:
      return ConstantRange(cast<SCEVConstant>(S)->getAPInt());
    case scUnknown:
      Composed = getLeafRange(*cast<SCEVUnknown>(S));
      break;
    case scTruncate:
      Composed =
          getComposedRange(cast<SCEVCastExpr>(S)->getOperand(), RangePref)
              .truncate(Width);
      break;
    case scZeroExtend:
      Composed =
          getComposedRange(cast<SCEVCastExpr>(S)->getOperand(), RangePref)
              .zeroExtend(Width);
      break;
    case scSignExtend:
      Composed =
          getComposedRange(cast<SCEVCastExpr>(S)->getOperand(), RangePref)
              .signExtend(Width);
      break;
    case scAddExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.add(R);
      });
      break;
    case scMulExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.multiply(R);
      });
      break;
    case scUDivExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.udiv(R);
      });
      break;
    case scSMaxExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.smax(R);
      });
      break;
    case scUMaxExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.umax(R);
      });
      break;
    case scSMinExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.smin(R);
      });
      break;
    case scUMinExpr:
    case scSequentialUMinExpr:
      Composed = Fold([](const ConstantRange &L, const ConstantRange &R) {
        return L.umin(R);
      });
      break;
    default:
      break;
    }
    ConstantRange Final = Composed.intersectWith(Own, RangePref);
    Memo.try_emplace(S, Final);
    return Final;
  }

public:
  BoundsProver(ScalarEvolution &SE, LazyValueInfo &LVI, AssumptionCache *AC,
               const DominatorTree *DT, const ProgramPointSite &Site,
               Instruction &Context, const Loop *ContextLoop,
               LoopGuardsMap &GuardsCache)
      : SE(SE), LVI(LVI), AC(AC), DT(DT), Site(Site), Context(Context),
        ContextLoop(ContextLoop), GuardsCache(GuardsCache) {}

  void resetUsedLVI() { UsedLVI = false; }

  /// Whether some bound needed LVI.
  bool usedLVI() const { return UsedLVI; }

  /// Whether Lo <= S <= Hi, compared as signed or unsigned integers of the
  /// width of \p S.
  bool isWithin(const SCEV *S, const APInt &Lo, const APInt &Hi, bool Signed) {
    unsigned Width = SE.getTypeSizeInBits(S->getType());
    APInt L = Signed ? Lo.sextOrTrunc(Width) : Lo.zextOrTrunc(Width);
    APInt H = Signed ? Hi.sextOrTrunc(Width) : Hi.zextOrTrunc(Width);
    bool LowOK = false, HighOK = false;
    auto Fits = [&](const ConstantRange &R) {
      if (R.isEmptySet())
        return true;
      LowOK |= Signed ? R.getSignedMin().sge(L) : R.getUnsignedMin().uge(L);
      HighOK |= Signed ? R.getSignedMax().sle(H) : R.getUnsignedMax().ule(H);
      return LowOK && HighOK;
    };
    auto RangeOf = [&](const SCEV *X) {
      return Signed ? SE.getSignedRange(X) : SE.getUnsignedRange(X);
    };

    if (Fits(RangeOf(S)))
      return true;
    if (ContextLoop && Fits(RangeOf(applyCachedLoopGuards(S))))
      return true;
    auto Holds = [&](ICmpInst::Predicate P, const APInt &C) {
      return SE.isKnownPredicateAt(P, S, SE.getConstant(C), &Context);
    };
    LowOK = LowOK || Holds(Signed ? ICmpInst::ICMP_SGE : ICmpInst::ICMP_UGE, L);
    HighOK =
        HighOK || Holds(Signed ? ICmpInst::ICMP_SLE : ICmpInst::ICMP_ULE, H);
    if (LowOK && HighOK)
      return true;
    if (!Fits(getComposedRange(S, Signed ? ConstantRange::Signed
                                         : ConstantRange::Unsigned)))
      return false;
    UsedLVI = true;
    return true;
  }
};

/// The byte offset of \p Address from \p Base, or null.
const SCEV *getOffsetFrom(ScalarEvolution &SE, const SCEV *Address,
                          const Value &Base) {
  if (!Address || !Address->getType()->isPointerTy())
    return nullptr;
  const SCEV *Offset =
      SE.getMinusSCEV(Address, SE.getUnknown(const_cast<Value *>(&Base)));
  return isa<SCEVCouldNotCompute>(Offset) ? nullptr : Offset;
}

/// Extend each SCEV in \p Integers to one integer type of at least
/// \p MinWidth bits, signed ones by sign extension, the others by zero
/// extension, and return that type.
Type *extendToCommonType(ScalarEvolution &SE, LLVMContext &Ctx,
                         unsigned MinWidth,
                         ArrayRef<std::pair<const SCEV **, bool>> Integers) {
  unsigned Width = MinWidth;
  for (auto [S, IsSigned] : Integers)
    Width = std::max<unsigned>(Width, SE.getTypeSizeInBits((*S)->getType()));
  Type *Ty = IntegerType::get(Ctx, Width);
  for (auto [S, IsSigned] : Integers)
    *S = IsSigned ? SE.getNoopOrSignExtend(*S, Ty)
                  : SE.getNoopOrZeroExtend(*S, Ty);
  return Ty;
}

/// Whether the region of \p Obs lies within [Base, Base + ObjectSize) where
/// its program point runs.
bool isWithinObject(const Observation &Obs, uint64_t ObjectSize,
                    ScalarEvolution &SE, BoundsProver &Prover) {
  const Value &Base = *Obs.getBase();
  if (!Base.getType()->isPointerTy())
    return false;
  LLVMContext &Ctx = Base.getContext();
  unsigned IndexWidth =
      SE.getTypeSizeInBits(SE.getEffectiveSCEVType(Base.getType()));
  // Every value a check below accepts is below 2^63 in magnitude once the
  // object fits in 2^32 bytes, so ScalarEvolution's wrapping arithmetic is
  // exact on them.
  if (IndexWidth < 64 || ObjectSize > (uint64_t(1) << 32))
    return false;

  if (const AbstractAccess *Region = Obs.getContiguousRegion()) {
    const SCEV *Offset = getOffsetFrom(
        SE, Region->getAddressSCEV(SE, AbstractAccess::ZeroOffsetBase::Opaque),
        Base);
    if (!Offset)
      return false;
    const SCEV *Size = nullptr;
    if (Region->hasSizeExpr())
      Size = getSCEVOf(Region->getSizeExpr(), SE);
    else if (Region->getSize().isConstant())
      Size = SE.getConstant(Offset->getType(), Region->getSize().getConstant());
    else if (Region->getSize().isSymbol() &&
             Region->getSize().getSymbol()->getType()->isIntegerTy())
      Size = SE.getSCEV(const_cast<Value *>(Region->getSize().getSymbol()));
    if (!Size || !Size->getType()->isIntegerTy())
      return false;

    Type *Ty = extendToCommonType(SE, Ctx, IndexWidth,
                                  {{&Offset, true}, {&Size, false}});
    APInt Zero(Ty->getIntegerBitWidth(), 0);
    APInt End(Ty->getIntegerBitWidth(), ObjectSize);
    // 0 <= Offset <= N and Size <= N, so Offset + Size does not wrap.
    return Prover.isWithin(Offset, Zero, End, /*Signed=*/true) &&
           Prover.isWithin(Size, Zero, End, /*Signed=*/false) &&
           Prover.isWithin(SE.getAddExpr(Offset, Size), Zero, End,
                           /*Signed=*/true);
  }

  if (const PeriodicRegion *Region = Obs.getPeriodicRegion()) {
    const SCEV *Start =
        getOffsetFrom(SE, getSCEVOf(Region->getStart(), SE), Base);
    const SCEV *Stride = getSCEVOf(Region->getStride(), SE);
    const SCEV *Size = getSCEVOf(Region->getAccessSize(), SE);
    const SCEV *Trips = getSCEVOf(Region->getTripCount(), SE);
    if (!Start || !Stride || !Size || !Trips ||
        !Stride->getType()->isIntegerTy() || !Size->getType()->isIntegerTy() ||
        !Trips->getType()->isIntegerTy())
      return false;
    Type *Ty = extendToCommonType(
        SE, Ctx, IndexWidth,
        {{&Start, true}, {&Stride, true}, {&Size, false}, {&Trips, false}});
    unsigned Width = Ty->getIntegerBitWidth();
    APInt Zero(Width, 0), End(Width, ObjectSize);
    APInt Limit = APInt::getOneBitSet(Width, 31);
    // With at most 2^31 trips of a stride of at most 2^31 bytes, every trip
    // starts between the first and the last one without wrapping, so the
    // region is within [0, N) if both of those trips are. Zero trips touch
    // nothing; the checks then merely may fail to prove that.
    if (!Prover.isWithin(Trips, Zero, Limit, /*Signed=*/false) ||
        !Prover.isWithin(Stride, -Limit, Limit, /*Signed=*/true) ||
        !Prover.isWithin(Size, Zero, End, /*Signed=*/false))
      return false;
    const SCEV *Last = SE.getAddExpr(
        Start, SE.getMulExpr(SE.getMinusSCEV(Trips, SE.getOne(Ty)), Stride));
    for (const SCEV *Trip : {Start, Last})
      if (!Prover.isWithin(Trip, Zero, End, /*Signed=*/true) ||
          !Prover.isWithin(SE.getAddExpr(Trip, Size), Zero, End,
                           /*Signed=*/true))
        return false;
    return true;
  }
  return false;
}

} // namespace

PreservedAnalyses
ObjectBoundsEliminationPass::run(MAIRGraph &G, MAIRGraphAnalysisManager &AM) {
  const MAIROptimizationConfig &Config = G.getOptimizationConfig();
  if (!Config.trustsObjects() || !G.getMutableFunction())
    return PreservedAnalyses::all();
  MAIRLoopInfo &Loops = AM.getResult<LoopAnalysis>(G);
  if (!Loops.isAvailable())
    return PreservedAnalyses::all();

  MAIRStatScope Scope("obe", Ordinal, G, NumInputObservations, [&] {
    return MAIRStat::compute(G).getNumObservations();
  });
  ScalarEvolution &SE = Loops.getSE();
  LazyValueInfo &LVI = Loops.getLVI();
  AssumptionCache *AC = &Loops.getAssumptionCache();
  const DominatorTree *DT = Loops.getDominatorTree();
  LoopGuardsMap GuardsCache;

  unsigned NumEliminated = 0;
  for (ProgramPoint &PP : G) {
    if (PP.empty())
      continue;
    Instruction &Context = const_cast<Instruction &>(PP.getAnchor());
    const Loop *ContextLoop = G.getLoopInfo().getLoopFor(Context.getParent());
    BoundsProver Prover(SE, LVI, AC, DT, PP.getSite(), Context, ContextLoop,
                        GuardsCache);
    for (Observation &Obs : make_early_inc_range(PP)) {
      if (!Obs.isDeletable() || !Obs.getBase())
        continue;
      std::optional<uint64_t> ObjectSize =
          Config.getTrustedObjectSize(*Obs.getBase());
      if (!ObjectSize)
        continue;
      Prover.resetUsedLVI();
      if (!isWithinObject(Obs, *ObjectSize, SE, Prover))
        continue;
      MAIRStatScope::add(Prover.usedLVI() ? MAIRStatField::Lvi
                                          : MAIRStatField::Scev);
      Obs.eraseFromParent();
      ++NumEliminated;
    }
  }

  NumEliminatedObservations += NumEliminated;
  MAIRStatScope::add(MAIRStatField::Eliminated, NumEliminated);
  return NumEliminated == 0 ? PreservedAnalyses::all()
                            : PreservedAnalyses::none();
}

} // namespace mair
