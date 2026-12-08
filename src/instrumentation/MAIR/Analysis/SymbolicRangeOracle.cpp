#include "MAIR/Analysis/SymbolicRangeOracle.h"
#include "MAIR/Analysis/LoopAnalysis.h"
#include "MAIR/MAIRInternal.h"

#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/ConstraintSystem.h"
#include "llvm/Analysis/LazyValueInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/CheckedArithmetic.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;
using namespace llvm::PatternMatch;

namespace mair {

namespace {

cl::opt<bool> ClSymbolicSolver(
    "mair-symbolic-solver", cl::Hidden, cl::init(false),
    cl::desc(
        "Enable SCEV and ConstraintSystem symbolic range solving in MAIR"));

const AbstractAccess *getObservationBounds(const Observation &Obs) {
  if (const AbstractAccess *Contig = Obs.getContiguousRegion())
    return Contig;
  if (const MaskedRegion *Masked = Obs.getMaskedRegion())
    return &Masked->getBounds();
  return nullptr;
}

using ScalarExprRangeMap = SmallDenseMap<const void *, ConstantRange, 8>;

/// True if an Add/Mul MAIRScalarExpr node never wraps unsigned [0, 2^Bits - 1],
/// looking up pre-memoized operand ranges in O(1).
bool exprNodeNeverUnsignedWraps(const MAIRScalarExpr &Expr,
                                const DataLayout *DL,
                                ScalarExprRangeMap &Memo) {
  unsigned Bits = Expr.getType()->getIntegerBitWidth();
  using Kind = MAIRScalarExpr::Kind;
  if (Expr.getKind() != Kind::Add && Expr.getKind() != Kind::Mul)
    return false;
  unsigned WideBits = Bits * 2 + 2;
  APInt MaxAcc(WideBits, Expr.getKind() == Kind::Mul ? 1 : 0);
  for (const MAIRScalarExpr &Op : Expr.operands()) {
    APInt OpMax =
        Op.computeConstantRange(DL, &Memo).getUnsignedMax().zext(WideBits);
    if (Expr.getKind() == Kind::Mul)
      MaxAcc *= OpMax;
    else
      MaxAcc += OpMax;
    if (MaxAcc.getActiveBits() > Bits)
      return false;
  }
  return MaxAcc.getActiveBits() <= Bits;
}

bool appendScaledTerm(SmallVectorImpl<SymbolicRangeOracle::LinearTerm> &Terms,
                      const Value *V, int64_t Scale, bool ZeroExtended) {
  if (Scale == 0)
    return true;
  for (auto &Term : Terms) {
    if (Term.Val == V && Term.ZeroExtended == ZeroExtended) {
      int64_t Sum = 0;
      if (AddOverflow(Term.Scale, Scale, Sum))
        return false;
      Term.Scale = Sum;
      return true;
    }
  }
  Terms.push_back({V, Scale, ZeroExtended});
  return true;
}

void canonicalizeTerms(
    SmallVectorImpl<SymbolicRangeOracle::LinearTerm> &Terms) {
  llvm::erase_if(Terms, [](const auto &T) { return T.Scale == 0; });
  llvm::sort(Terms, [](const auto &A, const auto &B) {
    if (A.Val != B.Val)
      return A.Val < B.Val;
    return A.ZeroExtended < B.ZeroExtended;
  });
}

/// Decompose a scaled GEP/byte index into canonical Tier-1 linear terms.
bool decomposeScaledIndex(
    const Value &V, int64_t Scale, unsigned IndexBits,
    SmallVectorImpl<SymbolicRangeOracle::LinearTerm> &Terms,
    int64_t &ConstDelta, unsigned Depth = 0) {
  if (Scale == 0)
    return true;
  if (!V.getType()->isIntegerTy() ||
      V.getType()->getIntegerBitWidth() > IndexBits)
    return false;
  if (const auto *CI = dyn_cast<ConstantInt>(&V)) {
    std::optional<int64_t> C = CI->getValue().trySExtValue();
    int64_t Prod = 0, Sum = 0;
    if (!C || MulOverflow(*C, Scale, Prod) ||
        AddOverflow(ConstDelta, Prod, Sum))
      return false;
    ConstDelta = Sum;
    return true;
  }
  if (Depth < 4) {
    if (const auto *ZExt = dyn_cast<ZExtInst>(&V)) {
      const Value *Src = ZExt->getOperand(0);
      if (const auto *BO = dyn_cast<OverflowingBinaryOperator>(Src)) {
        if (BO->getOpcode() == Instruction::Add && BO->hasNoUnsignedWrap()) {
          if (const auto *RHS = dyn_cast<ConstantInt>(BO->getOperand(1))) {
            if (RHS->getValue().getActiveBits() <= 62) {
              int64_t C = static_cast<int64_t>(RHS->getZExtValue());
              int64_t Prod = 0, Sum = 0;
              if (!MulOverflow(C, Scale, Prod) &&
                  !AddOverflow(ConstDelta, Prod, Sum)) {
                ConstDelta = Sum;
                return appendScaledTerm(Terms, BO->getOperand(0), Scale,
                                        /*ZeroExtended=*/true);
              }
            }
          }
        }
      }
      return appendScaledTerm(Terms, Src, Scale, /*ZeroExtended=*/true);
    }
    if (const auto *SExt = dyn_cast<SExtInst>(&V)) {
      const Value *Src = SExt->getOperand(0);
      if (const auto *BO = dyn_cast<OverflowingBinaryOperator>(Src)) {
        if (BO->getOpcode() == Instruction::Add && BO->hasNoSignedWrap())
          return decomposeScaledIndex(*BO->getOperand(0), Scale, IndexBits,
                                      Terms, ConstDelta, Depth + 1) &&
                 decomposeScaledIndex(*BO->getOperand(1), Scale, IndexBits,
                                      Terms, ConstDelta, Depth + 1);
      }
      return appendScaledTerm(Terms, Src, Scale, /*ZeroExtended=*/false);
    }
    if (const auto *BO = dyn_cast<OverflowingBinaryOperator>(&V)) {
      bool ExactWidth = V.getType()->isIntegerTy(IndexBits);
      if (BO->getOpcode() == Instruction::Add &&
          (BO->hasNoSignedWrap() || ExactWidth))
        return decomposeScaledIndex(*BO->getOperand(0), Scale, IndexBits, Terms,
                                    ConstDelta, Depth + 1) &&
               decomposeScaledIndex(*BO->getOperand(1), Scale, IndexBits, Terms,
                                    ConstDelta, Depth + 1);
      if (BO->getOpcode() == Instruction::Mul &&
          (BO->hasNoSignedWrap() || ExactWidth)) {
        if (const auto *RHS = dyn_cast<ConstantInt>(BO->getOperand(1))) {
          if (std::optional<int64_t> C = RHS->getValue().trySExtValue()) {
            int64_t NewScale = 0;
            if (!MulOverflow(Scale, *C, NewScale))
              return decomposeScaledIndex(*BO->getOperand(0), NewScale,
                                          IndexBits, Terms, ConstDelta,
                                          Depth + 1);
          }
        }
      }
      if (BO->getOpcode() == Instruction::Shl &&
          (BO->hasNoSignedWrap() || ExactWidth)) {
        if (const auto *RHS = dyn_cast<ConstantInt>(BO->getOperand(1))) {
          uint64_t Shift = RHS->getLimitedValue(63);
          if (Shift < 62) {
            int64_t NewScale = 0;
            if (!MulOverflow(Scale, int64_t(1) << Shift, NewScale))
              return decomposeScaledIndex(*BO->getOperand(0), NewScale,
                                          IndexBits, Terms, ConstDelta,
                                          Depth + 1);
          }
        }
      }
    }
    if (const auto *PBO = dyn_cast<PossiblyDisjointInst>(&V)) {
      if (PBO->getOpcode() == Instruction::Or && PBO->isDisjoint())
        return decomposeScaledIndex(*PBO->getOperand(0), Scale, IndexBits,
                                    Terms, ConstDelta, Depth + 1) &&
               decomposeScaledIndex(*PBO->getOperand(1), Scale, IndexBits,
                                    Terms, ConstDelta, Depth + 1);
    }
  }
  return appendScaledTerm(Terms, &V, Scale, /*ZeroExtended=*/false);
}

/// Decompose a pointer relative to Base into linear terms + constant offset.
bool decomposePointerRelativeToBase(
    const Value &Ptr, const Value &Base, const DataLayout &DL,
    SmallVectorImpl<SymbolicRangeOracle::LinearTerm> &Terms,
    int64_t &ConstDelta) {
  if (!Base.getType()->isPointerTy() || !Ptr.getType()->isPointerTy())
    return false;
  unsigned IndexBits = DL.getIndexTypeSizeInBits(Base.getType());
  if (IndexBits > 64)
    return false;

  APInt TotalConst(IndexBits, 0);
  SmallVector<std::pair<const Value *, APInt>, 4> CollectedVars;
  const Value *Cur = &Ptr;
  SmallPtrSet<const Value *, 8> Visited;
  APInt LeadingConst(IndexBits, 0);
  const Value *ConstStripped = &Ptr;
  bool StillConstantOnly = true;

  while (Cur != &Base && !isa<AddrSpaceCastOperator>(Cur) &&
         Visited.insert(Cur).second) {
    if (const auto *GEP = dyn_cast<GEPOperator>(Cur)) {
      SmallMapVector<Value *, APInt, 4> VarOffsets;
      APInt LocalConst(IndexBits, 0);
      if (!GEP->collectOffset(DL, IndexBits, VarOffsets, LocalConst))
        break;
      TotalConst += LocalConst;
      for (const auto &[Var, Scale] : VarOffsets)
        CollectedVars.push_back({Var, Scale});
      if (StillConstantOnly) {
        if (VarOffsets.empty()) {
          LeadingConst += LocalConst;
          ConstStripped = GEP->getPointerOperand();
        } else {
          StillConstantOnly = false;
        }
      }
      Cur = GEP->getPointerOperand();
      continue;
    }
    if (const auto *Call = dyn_cast<CallBase>(Cur)) {
      if (const Value *RetArg = Call->getReturnedArgOperand()) {
        if (StillConstantOnly)
          ConstStripped = RetArg;
        Cur = RetArg;
        continue;
      }
      break;
    }
    if (isa<BitCastOperator, GlobalAlias>(Cur)) {
      const Value *Next = getUnderlyingObject(Cur, /*MaxLookup=*/1);
      if (Next == Cur)
        break;
      if (StillConstantOnly)
        ConstStripped = Next;
      Cur = Next;
      continue;
    }
    break;
  }

  if (Cur == &Base) {
    std::optional<int64_t> SignedConst = TotalConst.trySExtValue();
    if (!SignedConst)
      return false;
    ConstDelta = *SignedConst;
    for (const auto &[Var, ScaleAP] : CollectedVars) {
      std::optional<int64_t> Scale = ScaleAP.trySExtValue();
      if (!Scale ||
          !decomposeScaledIndex(*Var, *Scale, IndexBits, Terms, ConstDelta))
        return false;
    }
    canonicalizeTerms(Terms);
    return true;
  }

  // Fallback: outer constant GEPs peeled down to a shared sub-pointer anchor.
  if (ConstStripped != &Ptr) {
    if (std::optional<int64_t> SignedLead = LeadingConst.trySExtValue()) {
      Terms.assign({{ConstStripped, 1, false}});
      ConstDelta = *SignedLead;
      return true;
    }
  }
  return false;
}

/// Decompose a non-wrapping unsigned size into linear terms + constant bytes.
bool decomposeUnsignedSizeTerms(
    const AbstractAccess &Access, unsigned IndexBits, const DataLayout *DL,
    SmallVectorImpl<SymbolicRangeOracle::LinearTerm> &Terms,
    int64_t &ConstDelta) {
  auto AppendSymbol = [&](const Value *V, int64_t Scale) {
    if (!V || !V->getType()->isIntegerTy())
      return false;
    unsigned Bits = V->getType()->getIntegerBitWidth();
    if (Bits > IndexBits)
      return false;
    bool ZeroExt = Bits < IndexBits;
    if (const auto *ZE = dyn_cast<ZExtInst>(V)) {
      V = ZE->getOperand(0);
      ZeroExt = true;
    }
    return appendScaledTerm(Terms, V, Scale, ZeroExt);
  };

  if (!Access.hasSizeExpr()) {
    const AbstractValue &Sz = Access.getSize();
    if (Sz.isConstant()) {
      if (Sz.getConstant() > static_cast<uint64_t>(INT64_MAX))
        return false;
      ConstDelta = static_cast<int64_t>(Sz.getConstant());
      return true;
    }
    return Sz.isSymbol() && AppendSymbol(Sz.getSymbol(), 1);
  }

  // Decompose a MAIRScalarExpr tree only when proven free of modular wrap.
  ScalarExprRangeMap RangeMemo;
  ConstantRange MaxRange =
      Access.getSizeExpr().computeConstantRange(DL, &RangeMemo);
  if (MaxRange.getUnsignedMax().getActiveBits() > 62)
    return false;
  auto Walk = [&](auto &Self, const MAIRScalarExpr &E, int64_t Scale) -> bool {
    using Kind = MAIRScalarExpr::Kind;
    switch (E.getKind()) {
    case Kind::Constant: {
      const APInt &C = E.getConstant();
      if (C.getActiveBits() > 62)
        return false;
      int64_t Prod = 0, Sum = 0;
      if (MulOverflow(static_cast<int64_t>(C.getZExtValue()), Scale, Prod) ||
          AddOverflow(ConstDelta, Prod, Sum))
        return false;
      ConstDelta = Sum;
      return true;
    }
    case Kind::ZeroExtend:
      return Self(Self, E.operands().front(), Scale);
    case Kind::LLVMValue:
      return AppendSymbol(E.getLLVMValue(), Scale);
    case Kind::Add:
      if (!exprNodeNeverUnsignedWraps(E, DL, RangeMemo))
        return false;
      for (const MAIRScalarExpr &Op : E.operands())
        if (!Self(Self, Op, Scale))
          return false;
      return true;
    case Kind::Mul: {
      if (!exprNodeNeverUnsignedWraps(E, DL, RangeMemo) ||
          E.operands().size() != 2)
        return false;
      for (unsigned Idx = 0; Idx < 2; ++Idx) {
        if (E.operands()[Idx].getKind() == Kind::Constant) {
          const APInt &C = E.operands()[Idx].getConstant();
          if (C.getActiveBits() > 62)
            return false;
          int64_t NewScale = 0;
          if (MulOverflow(Scale, static_cast<int64_t>(C.getZExtValue()),
                          NewScale))
            return false;
          return Self(Self, E.operands()[1 - Idx], NewScale);
        }
      }
      return false;
    }
    default:
      return false;
    }
  };
  if (!Walk(Walk, Access.getSizeExpr(), 1))
    return false;
  canonicalizeTerms(Terms);
  return true;
}

/// Recursively peel constant byte deltas from an affine SCEV expression,
/// including SCEVAddRecExpr starts ({Start + C, +, Step} -> {Start, +, Step} +
/// C).
std::pair<const SCEV *, int64_t>
decomposeAffineSCEV(ScalarEvolution &SE, const SCEV *S, unsigned Depth = 0) {
  if (!S || !S->getType()->isIntegerTy() || Depth > 6)
    return {S, 0};
  Type *Ty = S->getType();
  if (const auto *Const = dyn_cast<SCEVConstant>(S)) {
    if (std::optional<int64_t> V = Const->getAPInt().trySExtValue())
      return {SE.getZero(Ty), *V};
    return {S, 0};
  }
  if (const auto *Add = dyn_cast<SCEVAddExpr>(S)) {
    SmallVector<const SCEV *, 4> Rem;
    int64_t TotalC = 0;
    for (const SCEV *Op : Add->operands()) {
      auto [SubAnchor, SubC] = decomposeAffineSCEV(SE, Op, Depth + 1);
      int64_t NextC = 0;
      if (AddOverflow(TotalC, SubC, NextC))
        return {S, 0};
      TotalC = NextC;
      if (!SubAnchor->isZero())
        Rem.push_back(SubAnchor);
    }
    if (TotalC == 0)
      return {S, 0};
    const SCEV *Pure = Rem.empty() ? SE.getZero(Ty) : SE.getAddExpr(Rem);
    return {Pure, TotalC};
  }
  if (const auto *AddRec = dyn_cast<SCEVAddRecExpr>(S)) {
    if (AddRec->isAffine()) {
      auto [StartAnchor, StartC] =
          decomposeAffineSCEV(SE, AddRec->getStart(), Depth + 1);
      if (StartC != 0) {
        const SCEV *PureRec =
            SE.getAddRecExpr(StartAnchor, AddRec->getStepRecurrence(SE),
                             AddRec->getLoop(), SCEV::FlagAnyWrap);
        return {PureRec, StartC};
      }
    }
    return {S, 0};
  }
  if (const auto *Mul = dyn_cast<SCEVMulExpr>(S)) {
    if (Mul->getNumOperands() == 2) {
      if (const auto *Const = dyn_cast<SCEVConstant>(Mul->getOperand(0))) {
        if (std::optional<int64_t> K = Const->getAPInt().trySExtValue()) {
          auto [InnerAnchor, InnerC] =
              decomposeAffineSCEV(SE, Mul->getOperand(1), Depth + 1);
          int64_t ScaledC = 0;
          if (InnerC != 0 && !MulOverflow(*K, InnerC, ScaledC)) {
            const SCEV *PureMul = InnerAnchor->isZero()
                                      ? SE.getZero(Ty)
                                      : SE.getMulExpr(Const, InnerAnchor);
            return {PureMul, ScaledC};
          }
        }
      }
    }
  }
  return {S, 0};
}

const SCEV *getSizeSCEV(const AbstractAccess &Region, ScalarEvolution &SE) {
  if (Region.hasSizeExpr())
    return getSCEVOf(Region.getSizeExpr(), SE);
  if (Region.getSize().isConstant())
    return SE.getConstant(IntegerType::get(SE.getContext(), 64),
                          Region.getSize().getConstant());
  if (Region.getSize().isSymbol() &&
      Region.getSize().getSymbol()->getType()->isIntegerTy())
    return SE.getSCEV(const_cast<Value *>(Region.getSize().getSymbol()));
  return nullptr;
}

struct WidenedOffsetAndSize {
  Type *WideTy = nullptr;
  const SCEV *Offset = nullptr;
  const SCEV *Size = nullptr;
};

WidenedOffsetAndSize widenOffsetAndSizeSCEV(ScalarEvolution &SE,
                                            const Value &Base,
                                            const SCEV &OffsetSCEV,
                                            const SCEV &SizeSCEV) {
  const unsigned IndexBits =
      SE.getTypeSizeInBits(SE.getEffectiveSCEVType(Base.getType()));
  const unsigned OffBits = SE.getTypeSizeInBits(OffsetSCEV.getType());
  const unsigned SizeBits = SE.getTypeSizeInBits(SizeSCEV.getType());
  const unsigned WideBits = std::max({IndexBits, OffBits, SizeBits}) + 2;
  Type *WideTy = IntegerType::get(SE.getContext(), WideBits);
  return {WideTy, SE.getNoopOrSignExtend(&OffsetSCEV, WideTy),
          SE.getNoopOrZeroExtend(&SizeSCEV, WideTy)};
}

/// Whether LVI::getConstantRange(&V, &Ctx) satisfies all SSA dominance and
/// reachability preconditions (integer Argument or dominating Instruction).
bool canQueryLVIAt(const MAIRGraph &Graph, const Value &V,
                   const Instruction &Ctx) {
  if (!V.getType()->isIntegerTy() || !Graph.hasLoopInfo())
    return false;
  const Function *F = Ctx.getFunction();
  if (!F)
    return false;
  const DominatorTree &DT = Graph.getDominatorTree();
  if (!DT.isReachableFromEntry(Ctx.getParent()))
    return false;
  if (const auto *Arg = dyn_cast<Argument>(&V))
    return Arg->getParent() == F;
  if (const auto *I = dyn_cast<Instruction>(&V))
    return I->getFunction() == F && DT.dominates(I, &Ctx);
  return false;
}

using LoopGuardsMap =
    SmallDenseMap<const Loop *, ScalarEvolution::LoopGuards, 4>;

const SCEV *applyCachedLoopGuards(ScalarEvolution &SE, const SCEV *S,
                                  const Loop *ContextLoop,
                                  LoopGuardsMap *GuardsCache) {
  if (!ContextLoop)
    return S;
  if (!GuardsCache)
    return SE.applyLoopGuards(S, ContextLoop);
  auto It = GuardsCache->find(ContextLoop);
  if (It == GuardsCache->end())
    It =
        GuardsCache
            ->try_emplace(ContextLoop,
                          ScalarEvolution::LoopGuards::collect(ContextLoop, SE))
            .first;
  return SE.applyLoopGuards(S, It->second);
}

/// Try proving S >=s 0 via SCEV range, loop guards, and dominating predicates
/// (including K * zext(X) >= C constant-division peeling).
bool proveSCEVNonNegative(ScalarEvolution &SE, const SCEV *S,
                          const Instruction *Ctx, const Loop *ContextLoop,
                          LoopGuardsMap *GuardsCache = nullptr) {
  if (SE.getSignedRangeMin(S).isNonNegative())
    return true;
  if (ContextLoop && SE.getSignedRangeMin(applyCachedLoopGuards(
                                              SE, S, ContextLoop, GuardsCache))
                         .isNonNegative())
    return true;
  if (!Ctx)
    return false;
  const SCEV *Zero = SE.getZero(S->getType());
  if (SE.isKnownPredicateAt(ICmpInst::ICMP_SGE, S, Zero, Ctx))
    return true;

  // Peel (-C + K * zext(X)) >=s 0  <==>  X >=u ceil(C / K).
  if (const auto *Add = dyn_cast<SCEVAddExpr>(S)) {
    if (Add->getNumOperands() == 2) {
      if (const auto *C = dyn_cast<SCEVConstant>(Add->getOperand(0))) {
        if (C->getAPInt().isNegative()) {
          APInt Need = -C->getAPInt();
          const SCEV *Term = Add->getOperand(1);
          APInt Factor(Need.getBitWidth(), 1);
          if (const auto *Mul = dyn_cast<SCEVMulExpr>(Term)) {
            if (Mul->getNumOperands() == 2)
              if (const auto *MC = dyn_cast<SCEVConstant>(Mul->getOperand(0)))
                if (MC->getAPInt().isStrictlyPositive()) {
                  Factor = MC->getAPInt();
                  Term = Mul->getOperand(1);
                }
          }
          bool PeeledZExt = false;
          while (const auto *ZE = dyn_cast<SCEVZeroExtendExpr>(Term)) {
            Term = ZE->getOperand();
            PeeledZExt = true;
          }
          unsigned WideBits = SE.getTypeSizeInBits(S->getType());
          unsigned TermBits = SE.getTypeSizeInBits(Term->getType());
          if (PeeledZExt && TermBits < WideBits) {
            unsigned CheckBits = WideBits + TermBits;
            APInt MaxProd = Factor.zext(CheckBits) *
                            APInt::getMaxValue(TermBits).zext(CheckBits);
            APInt MaxSigned =
                APInt::getSignedMaxValue(WideBits).zext(CheckBits);
            if (MaxProd.ule(MaxSigned)) {
              APInt Quotient =
                  Need.udiv(Factor) + (Need.urem(Factor).isZero() ? 0 : 1);
              if (Quotient.getActiveBits() <= TermBits) {
                const SCEV *Bound =
                    SE.getConstant(Quotient.zextOrTrunc(TermBits));
                if (SE.isKnownPredicateAt(ICmpInst::ICMP_UGE, Term, Bound, Ctx))
                  return true;
                if (!Quotient.zextOrTrunc(TermBits).isSignBitSet() &&
                    SE.isKnownPredicateAt(ICmpInst::ICMP_SGE, Term, Bound, Ctx))
                  return true;
              }
            }
          }
        }
      }
    }
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Tier 3: On-Demand DomTree-Scoped llvm::ConstraintSystem Linear Solver
//===----------------------------------------------------------------------===//

struct LinearMapExpr {
  int64_t Const = 0;
  SmallVector<std::pair<unsigned, int64_t>, 4> Vars; // (1-based VarId, Coeff)

  bool addScaled(const LinearMapExpr &Other, int64_t Factor) {
    int64_t ProdC = 0, NextC = 0;
    if (MulOverflow(Other.Const, Factor, ProdC) ||
        AddOverflow(Const, ProdC, NextC))
      return false;
    Const = NextC;
    for (auto [Id, Coeff] : Other.Vars) {
      int64_t Scaled = 0;
      if (MulOverflow(Coeff, Factor, Scaled))
        return false;
      if (Scaled == 0)
        continue;
      bool Found = false;
      for (auto &[ExistId, ExistCoeff] : Vars) {
        if (ExistId == Id) {
          int64_t Sum = 0;
          if (AddOverflow(ExistCoeff, Scaled, Sum))
            return false;
          ExistCoeff = Sum;
          Found = true;
          break;
        }
      }
      if (!Found)
        Vars.push_back({Id, Scaled});
    }
    llvm::erase_if(Vars, [](const auto &P) { return P.second == 0; });
    return true;
  }
};

struct DualConstraintContext {
  ConstraintSystem UnsignedCS;
  ConstraintSystem SignedCS;
  DenseMap<const Value *, unsigned> UnsignedVars;
  DenseMap<const Value *, unsigned> SignedVars;
  DenseMap<const Value *, std::pair<ConstantRange, ConstantRange>>
      LeafBoundsCache;
  unsigned NumCSUnsignedVars = 0;
  unsigned NumCSSignedVars = 0;
  const DataLayout &DL;
  AssumptionCache *AC = nullptr;
  const DominatorTree *DT = nullptr;
  const MAIRGraph *OwnerGraph = nullptr;
  LazyValueInfo *LVI = nullptr;
  const Instruction *CtxI = nullptr;
  SymbolicQueryBudget *Budget = nullptr;

  DualConstraintContext(const DataLayout &DL, AssumptionCache *AC,
                        const DominatorTree *DT,
                        const MAIRGraph *OwnerGraph = nullptr,
                        LazyValueInfo *LVI = nullptr,
                        const Instruction *CtxI = nullptr,
                        SymbolicQueryBudget *Budget = nullptr)
      : DL(DL), AC(AC), DT(DT), OwnerGraph(OwnerGraph), LVI(LVI), CtxI(CtxI),
        Budget(Budget) {}

  /// Build dense row [RHSConst, c_1, ..., c_N] for sum(c_i * v_i) <= RHSConst,
  /// padded to TotalVars + 1 as required by
  /// ConstraintSystem::isConditionImplied.
  static std::optional<SmallVector<int64_t, 8>>
  makeLeZeroRow(const LinearMapExpr &LHSMinusRHS, unsigned TotalVars) {
    // LHS - RHS <= 0  <==>  sum(c_i * v_i) <= -Const.
    int64_t Bound = 0;
    if (SubOverflow(int64_t(0), LHSMinusRHS.Const, Bound))
      return std::nullopt;
    SmallVector<int64_t, 8> Row(TotalVars + 1, 0);
    Row[0] = Bound;
    for (auto [Id, Coeff] : LHSMinusRHS.Vars) {
      if (Id == 0 || Id > TotalVars)
        return std::nullopt;
      Row[Id] = Coeff;
    }
    return Row;
  }

  static bool addTrimmedRow(ConstraintSystem &CS, unsigned &NumCSVars,
                            SmallVector<int64_t, 8> Row) {
    while (Row.size() > 1 && Row.back() == 0)
      Row.pop_back();
    if (Row.size() <= 1 || CS.size() >= 250)
      return false;
    unsigned TargetVars =
        std::max<unsigned>(NumCSVars, static_cast<unsigned>(Row.size() - 1));
    if (Row.size() < TargetVars + 1)
      Row.resize(TargetVars + 1, 0);
    if (!CS.addVariableRowFill(Row))
      return false;
    NumCSVars = TargetVars;
    return true;
  }

  static bool impliesLeZero(const ConstraintSystem &CS, unsigned NumCSVars,
                            const LinearMapExpr &Expr) {
    if (Expr.Vars.empty())
      return Expr.Const <= 0;
    if (CS.size() == 0 || NumCSVars == 0)
      return false;
    auto Row = makeLeZeroRow(Expr, NumCSVars);
    return Row && CS.isConditionImplied(*Row);
  }

  static void addLeZeroFact(ConstraintSystem &CS, unsigned &NumCSVars,
                            unsigned TotalVars, const LinearMapExpr &Expr) {
    if (Expr.Vars.empty() || CS.size() >= 250)
      return;
    if (auto Row = makeLeZeroRow(Expr, TotalVars))
      addTrimmedRow(CS, NumCSVars, std::move(*Row));
  }

  unsigned getOrCreateVar(const Value &V, bool IsSigned) {
    auto &Map = IsSigned ? SignedVars : UnsignedVars;
    auto [It, Inserted] = Map.try_emplace(&V, Map.size() + 1);
    if (!Inserted)
      return It->second;
    unsigned Id = It->second;
    ConstraintSystem &CS = IsSigned ? SignedCS : UnsignedCS;
    unsigned &NumCSVars = IsSigned ? NumCSSignedVars : NumCSUnsignedVars;

    auto AddVarBound = [&](int64_t Coeff, int64_t Bound) {
      // Reserve the final 50 rows up to 250 for actual branch inequality facts
      // so unrelated leaf bounds cannot crowd out innermost branch conditions.
      if (CS.size() >= 200)
        return;
      SmallVector<int64_t, 8> Row(Id + 1, 0);
      Row[0] = Bound;
      Row[Id] = Coeff;
      addTrimmedRow(CS, NumCSVars, std::move(Row));
    };

    // Compute and cache (UnsignedCR, SignedCR) at most once per leaf Value,
    // respecting the shared MaxLVIQueries budget.
    auto BoundsIt = LeafBoundsCache.find(&V);
    if (BoundsIt == LeafBoundsCache.end()) {
      SimplifyQuery SQ(DL, DT, AC, CtxI);
      WithCache<const Value *> CachedV(&V);
      ConstantRange ULocal = computeConstantRangeIncludingKnownBits(
          CachedV, /*ForSigned=*/false, SQ);
      ConstantRange SLocal = computeConstantRangeIncludingKnownBits(
          CachedV, /*ForSigned=*/true, SQ);
      if (LVI && CtxI && OwnerGraph && (!Budget || Budget->canQueryLVI()) &&
          canQueryLVIAt(*OwnerGraph, V, *CtxI)) {
        if (Budget)
          ++Budget->LVIQueriesUsed;
        ConstantRange LVIRange = LVI->getConstantRange(
            const_cast<Value *>(&V), const_cast<Instruction *>(CtxI),
            /*UndefAllowed=*/false);
        if (!LVIRange.isEmptySet() && !LVIRange.isFullSet()) {
          ULocal = ULocal.intersectWith(LVIRange, ConstantRange::Unsigned);
          SLocal = SLocal.intersectWith(LVIRange, ConstantRange::Signed);
        }
      }
      BoundsIt =
          LeafBoundsCache.try_emplace(&V, std::move(ULocal), std::move(SLocal))
              .first;
    }
    const ConstantRange &Combined =
        IsSigned ? BoundsIt->second.second : BoundsIt->second.first;
    if (!IsSigned) {
      AddVarBound(-1, 0);
      APInt MaxU = Combined.getUnsignedMax();
      if (MaxU.getActiveBits() <= 62)
        AddVarBound(1, static_cast<int64_t>(MaxU.getZExtValue()));
      APInt MinU = Combined.getUnsignedMin();
      if (!MinU.isZero() && MinU.getActiveBits() <= 62)
        AddVarBound(-1, -static_cast<int64_t>(MinU.getZExtValue()));
    } else {
      APInt MaxS = Combined.getSignedMax();
      APInt MinS = Combined.getSignedMin();
      if (!MinS.isNegative())
        AddVarBound(-1, 0);
      if (std::optional<int64_t> Hi = MaxS.trySExtValue();
          Hi && *Hi < INT64_MAX)
        AddVarBound(1, *Hi);
      if (std::optional<int64_t> Lo = MinS.trySExtValue();
          Lo && *Lo > INT64_MIN + 1)
        AddVarBound(-1, -*Lo);
    }
    return Id;
  }

  bool isProvenNonNegativeSigned(const Value &V) {
    if (isKnownNonNegative(&V, SimplifyQuery(DL, DT, AC, CtxI)))
      return true;
    auto It = SignedVars.find(&V);
    if (It == SignedVars.end())
      return false;
    LinearMapExpr NegV;
    NegV.Vars.push_back({It->second, -1});
    return impliesLeZero(SignedCS, NumCSSignedVars, NegV);
  }

  std::optional<LinearMapExpr> decomposeValue(const Value &V, bool IsSigned,
                                              unsigned Depth = 0) {
    if (!V.getType()->isIntegerTy() || V.getType()->getIntegerBitWidth() > 64)
      return std::nullopt;
    if (const auto *CI = dyn_cast<ConstantInt>(&V)) {
      if (!IsSigned) {
        if (CI->getValue().getActiveBits() > 62)
          return std::nullopt;
        return LinearMapExpr{static_cast<int64_t>(CI->getZExtValue()), {}};
      }
      std::optional<int64_t> S = CI->getValue().trySExtValue();
      if (!S || *S == INT64_MIN)
        return std::nullopt;
      return LinearMapExpr{*S, {}};
    }
    if (Depth < 6) {
      auto ScaleSub = [&](const Value &Sub,
                          int64_t Factor) -> std::optional<LinearMapExpr> {
        auto LX = decomposeValue(Sub, IsSigned, Depth + 1);
        LinearMapExpr Out;
        if (!LX || !Out.addScaled(*LX, Factor))
          return std::nullopt;
        return Out;
      };
      if (!IsSigned) {
        if (const auto *ZE = dyn_cast<ZExtInst>(&V))
          return decomposeValue(*ZE->getOperand(0), /*IsSigned=*/false,
                                Depth + 1);
        if (const auto *SE = dyn_cast<SExtInst>(&V))
          if (isProvenNonNegativeSigned(*SE->getOperand(0)))
            return decomposeValue(*SE->getOperand(0), /*IsSigned=*/false,
                                  Depth + 1);
        if (const auto *BO = dyn_cast<BinaryOperator>(&V)) {
          auto Combine = [&](const Value &A, const Value &B,
                             int64_t BSign) -> std::optional<LinearMapExpr> {
            auto LA = decomposeValue(A, false, Depth + 1);
            auto LB = decomposeValue(B, false, Depth + 1);
            if (!LA || !LB || !LA->addScaled(*LB, BSign))
              return std::nullopt;
            return LA;
          };
          if (BO->getOpcode() == Instruction::Add) {
            if (BO->hasNoUnsignedWrap() ||
                (BO->hasNoSignedWrap() &&
                 isProvenNonNegativeSigned(*BO->getOperand(0)) &&
                 isProvenNonNegativeSigned(*BO->getOperand(1))))
              return Combine(*BO->getOperand(0), *BO->getOperand(1), 1);
            // Wrapping `add X, -C` is exact X - C when UnsignedCS proves X >=
            // C!
            if (const auto *CI = dyn_cast<ConstantInt>(BO->getOperand(1))) {
              if (CI->getValue().isNegative()) {
                APInt PosC = -CI->getValue();
                if (PosC.getActiveBits() <= 62) {
                  int64_t C = static_cast<int64_t>(PosC.getZExtValue());
                  if (auto LX = decomposeValue(*BO->getOperand(0), false,
                                               Depth + 1)) {
                    // Check C - LX <= 0  <==>  LX >= C.
                    LinearMapExpr Need{C, {}};
                    if (Need.addScaled(*LX, -1) &&
                        impliesLeZero(UnsignedCS, NumCSUnsignedVars, Need)) {
                      int64_t NextC = 0;
                      if (!SubOverflow(LX->Const, C, NextC)) {
                        LX->Const = NextC;
                        return LX;
                      }
                    }
                  }
                }
              }
            }
          }
          if (BO->getOpcode() == Instruction::Sub) {
            if (BO->hasNoUnsignedWrap())
              return Combine(*BO->getOperand(0), *BO->getOperand(1), -1);
            auto LA = decomposeValue(*BO->getOperand(0), false, Depth + 1);
            auto LB = decomposeValue(*BO->getOperand(1), false, Depth + 1);
            if (LA && LB) {
              LinearMapExpr Need = *LB;
              if (Need.addScaled(*LA, -1) &&
                  impliesLeZero(UnsignedCS, NumCSUnsignedVars, Need) &&
                  LA->addScaled(*LB, -1))
                return LA;
            }
          }
          if (BO->getOpcode() == Instruction::Mul && BO->hasNoUnsignedWrap()) {
            const auto *CI = dyn_cast<ConstantInt>(BO->getOperand(1));
            if (CI && CI->getValue().getActiveBits() <= 62)
              if (auto Scaled =
                      ScaleSub(*BO->getOperand(0),
                               static_cast<int64_t>(CI->getZExtValue())))
                return Scaled;
          }
          if (BO->getOpcode() == Instruction::Shl && BO->hasNoUnsignedWrap()) {
            const auto *CI = dyn_cast<ConstantInt>(BO->getOperand(1));
            if (CI && CI->getLimitedValue(63) < 62)
              if (auto Scaled = ScaleSub(*BO->getOperand(0),
                                         int64_t(1) << CI->getLimitedValue(63)))
                return Scaled;
          }
        }
        if (const auto *PBO = dyn_cast<PossiblyDisjointInst>(&V)) {
          if (PBO->getOpcode() == Instruction::Or && PBO->isDisjoint()) {
            auto LA = decomposeValue(*PBO->getOperand(0), false, Depth + 1);
            auto LB = decomposeValue(*PBO->getOperand(1), false, Depth + 1);
            if (LA && LB && LA->addScaled(*LB, 1))
              return LA;
          }
        }
      } else {
        if (const auto *SE = dyn_cast<SExtInst>(&V))
          return decomposeValue(*SE->getOperand(0), /*IsSigned=*/true,
                                Depth + 1);
        if (const auto *ZE = dyn_cast<ZExtInst>(&V))
          if (ZE->hasNonNeg() || isProvenNonNegativeSigned(*ZE->getOperand(0)))
            return decomposeValue(*ZE->getOperand(0), /*IsSigned=*/true,
                                  Depth + 1);
        if (const auto *BO = dyn_cast<BinaryOperator>(&V)) {
          if (BO->hasNoSignedWrap()) {
            if (BO->getOpcode() == Instruction::Add ||
                BO->getOpcode() == Instruction::Sub) {
              auto LA = decomposeValue(*BO->getOperand(0), true, Depth + 1);
              auto LB = decomposeValue(*BO->getOperand(1), true, Depth + 1);
              int64_t Sign = BO->getOpcode() == Instruction::Add ? 1 : -1;
              if (LA && LB && LA->addScaled(*LB, Sign))
                return LA;
            }
            if (BO->getOpcode() == Instruction::Mul) {
              if (const auto *CI = dyn_cast<ConstantInt>(BO->getOperand(1)))
                if (std::optional<int64_t> K = CI->getValue().trySExtValue();
                    K && *K != INT64_MIN)
                  if (auto Scaled = ScaleSub(*BO->getOperand(0), *K))
                    return Scaled;
            }
            if (BO->getOpcode() == Instruction::Shl) {
              if (const auto *CI = dyn_cast<ConstantInt>(BO->getOperand(1))) {
                uint64_t Sh = CI->getLimitedValue(63);
                if (Sh < V.getType()->getIntegerBitWidth() - 1 && Sh < 62)
                  if (auto Scaled =
                          ScaleSub(*BO->getOperand(0), int64_t(1) << Sh))
                    return Scaled;
              }
            }
          }
        }
      }
    }

    unsigned VarId = getOrCreateVar(V, IsSigned);
    LinearMapExpr Leaf;
    Leaf.Vars.push_back({VarId, 1});
    return Leaf;
  }

  void addICmpFact(ICmpInst::Predicate Pred, const Value &LHS,
                   const Value &RHS) {
    if (!LHS.getType()->isIntegerTy() ||
        LHS.getType()->getIntegerBitWidth() > 64)
      return;

    auto EmitIneq = [&](bool IsSigned, const Value &A, const Value &B,
                        bool Strict) {
      auto LA = decomposeValue(A, IsSigned);
      auto LB = decomposeValue(B, IsSigned);
      if (!LA || !LB)
        return;
      // A <= B (or A + 1 <= B): (LA - LB + (Strict ? 1 : 0)) <= 0.
      LinearMapExpr Diff = *LA;
      if (!Diff.addScaled(*LB, -1))
        return;
      if (Strict) {
        if (AddOverflow(Diff.Const, int64_t(1), Diff.Const))
          return;
      }
      auto &CS = IsSigned ? SignedCS : UnsignedCS;
      unsigned &NumCSVars = IsSigned ? NumCSSignedVars : NumCSUnsignedVars;
      unsigned NVars = IsSigned ? SignedVars.size() : UnsignedVars.size();
      addLeZeroFact(CS, NumCSVars, NVars, Diff);
    };

    auto EmitNonNegSigned = [&](const Value &A) {
      if (auto LA = decomposeValue(A, /*IsSigned=*/true)) {
        LinearMapExpr Neg;
        if (Neg.addScaled(*LA, -1))
          addLeZeroFact(SignedCS, NumCSSignedVars, SignedVars.size(), Neg);
      }
    };

    switch (Pred) {
    case ICmpInst::ICMP_EQ:
      for (bool S : {false, true}) {
        EmitIneq(S, LHS, RHS, /*Strict=*/false);
        EmitIneq(S, RHS, LHS, /*Strict=*/false);
      }
      break;
    case ICmpInst::ICMP_NE:
      if (match(&RHS, m_Zero()))
        EmitIneq(/*IsSigned=*/false, RHS, LHS, /*Strict=*/true);
      else if (match(&LHS, m_Zero()))
        EmitIneq(/*IsSigned=*/false, LHS, RHS, /*Strict=*/true);
      break;
    case ICmpInst::ICMP_ULE:
    case ICmpInst::ICMP_ULT:
      EmitIneq(false, LHS, RHS, Pred == ICmpInst::ICMP_ULT);
      if (isProvenNonNegativeSigned(RHS)) {
        EmitNonNegSigned(LHS);
        EmitIneq(true, LHS, RHS, Pred == ICmpInst::ICMP_ULT);
      }
      break;
    case ICmpInst::ICMP_UGE:
    case ICmpInst::ICMP_UGT:
      EmitIneq(false, RHS, LHS, Pred == ICmpInst::ICMP_UGT);
      if (isProvenNonNegativeSigned(LHS)) {
        EmitNonNegSigned(RHS);
        EmitIneq(true, RHS, LHS, Pred == ICmpInst::ICMP_UGT);
      }
      break;
    case ICmpInst::ICMP_SLE:
    case ICmpInst::ICMP_SLT:
      EmitIneq(true, LHS, RHS, Pred == ICmpInst::ICMP_SLT);
      if (isProvenNonNegativeSigned(LHS))
        EmitIneq(false, LHS, RHS, Pred == ICmpInst::ICMP_SLT);
      break;
    case ICmpInst::ICMP_SGE:
    case ICmpInst::ICMP_SGT:
      EmitIneq(true, RHS, LHS, Pred == ICmpInst::ICMP_SGT);
      if (isProvenNonNegativeSigned(RHS))
        EmitIneq(false, RHS, LHS, Pred == ICmpInst::ICMP_SGT);
      break;
    default:
      break;
    }
  }

  void addConditionFacts(const Value &Cond, bool IsTrue, unsigned Depth = 0) {
    if (Depth > 4)
      return;
    const Value *X = nullptr, *Y = nullptr;
    if (IsTrue && match(&Cond, m_LogicalAnd(m_Value(X), m_Value(Y)))) {
      addConditionFacts(*X, true, Depth + 1);
      addConditionFacts(*Y, true, Depth + 1);
      return;
    }
    if (!IsTrue && match(&Cond, m_LogicalOr(m_Value(X), m_Value(Y)))) {
      addConditionFacts(*X, false, Depth + 1);
      addConditionFacts(*Y, false, Depth + 1);
      return;
    }
    if (match(&Cond, m_Not(m_Value(X)))) {
      addConditionFacts(*X, !IsTrue, Depth + 1);
      return;
    }
    if (const auto *ICmp = dyn_cast<ICmpInst>(&Cond)) {
      ICmpInst::Predicate Pred =
          IsTrue ? ICmp->getPredicate() : ICmp->getInversePredicate();
      addICmpFact(Pred, *ICmp->getOperand(0), *ICmp->getOperand(1));
      if (ICmp->hasSameSign() && ICmpInst::isRelational(Pred))
        addICmpFact(ICmpInst::getFlippedSignednessPredicate(Pred),
                    *ICmp->getOperand(0), *ICmp->getOperand(1));
    }
  }

  /// Theorem B: Lift an AbstractAccess start offset into UnsignedCS / SignedCS
  /// only when GEP no-wrap flags guarantee exact integer arithmetic in Z.
  std::optional<LinearMapExpr> liftAccessStart(const Observation &Obs,
                                               const AbstractAccess &Access,
                                               bool IsSigned) {
    const Value *Base = Access.getBase();
    if (!Base || !Base->getType()->isPointerTy())
      return std::nullopt;
    unsigned IndexBits = DL.getIndexTypeSizeInBits(Base->getType());
    if (IndexBits > 64)
      return std::nullopt;

    const AbstractValue &Off = Access.getOffset();
    if (Off.isConstant()) {
      if (Off.getConstant() > static_cast<uint64_t>(INT64_MAX))
        return std::nullopt;
      return LinearMapExpr{static_cast<int64_t>(Off.getConstant()), {}};
    }
    if (!Off.isSymbol())
      return std::nullopt;

    const Value *Sym = Off.getSymbol();
    if (Sym->getType()->isIntegerTy()) {
      // Single i8 byte-offset GEP index from Base (MAIRRegion.cpp:254).
      // Recover GEPNoWrapFlags from the observation's source pointers.
      if (Sym->getType()->getIntegerBitWidth() != IndexBits)
        return std::nullopt;
      bool AllHaveNUW = !Obs.getInstructions().empty();
      bool AllHaveNUSW = !Obs.getInstructions().empty();
      for (const Instruction *Src : Obs.getInstructions()) {
        const Value *PtrOp =
            Src ? llvm::getLoadStorePointerOperand(Src) : nullptr;
        const auto *GEP = dyn_cast_or_null<GEPOperator>(PtrOp);
        if (!GEP) {
          AllHaveNUW = false;
          AllHaveNUSW = false;
          break;
        }
        GEPNoWrapFlags NW = GEP->getNoWrapFlags();
        AllHaveNUW &= NW.hasNoUnsignedWrap();
        AllHaveNUSW &= NW.hasNoUnsignedSignedWrap();
      }
      if (!IsSigned) {
        if (AllHaveNUW)
          return decomposeValue(*Sym, /*IsSigned=*/false);
        if (AllHaveNUSW) {
          if (const auto *ZE = dyn_cast<ZExtInst>(Sym))
            return decomposeValue(*ZE->getOperand(0), /*IsSigned=*/false);
          if (isProvenNonNegativeSigned(*Sym))
            return decomposeValue(*Sym, /*IsSigned=*/false);
        }
        return std::nullopt;
      }
      return decomposeValue(*Sym, /*IsSigned=*/true);
    }

    if (!Sym->getType()->isPointerTy())
      return std::nullopt;

    // Walk GEP chain from Sym to Base while enforcing GEPNoWrapFlags.
    LinearMapExpr Total;
    const Value *Cur = Sym;
    unsigned NumGEPs = 0;
    bool AllInBoundsOrNUW = true;
    SmallPtrSet<const Value *, 8> Visited;
    while (Cur != Base && !isa<AddrSpaceCastOperator>(Cur) &&
           Visited.insert(Cur).second) {
      if (const auto *GEP = dyn_cast<GEPOperator>(Cur)) {
        ++NumGEPs;
        GEPNoWrapFlags NW = GEP->getNoWrapFlags();
        if (!NW.isInBounds() && !NW.hasNoUnsignedWrap())
          AllInBoundsOrNUW = false;

        if (!IsSigned) {
          if (!NW.hasNoUnsignedWrap() && !NW.hasNoUnsignedSignedWrap())
            return std::nullopt;
        } else {
          TypeSize ElemStride =
              DL.getTypeAllocSize(GEP->getSourceElementType());
          bool SingleByteGEP = GEP->getNumIndices() == 1 &&
                               ElemStride.isFixed() &&
                               ElemStride.getFixedValue() == 1;
          if (!NW.hasNoUnsignedSignedWrap() && !NW.hasNoUnsignedWrap() &&
              !SingleByteGEP)
            return std::nullopt;
        }

        SmallMapVector<Value *, APInt, 4> VarOffsets;
        APInt LocalConst(IndexBits, 0);
        if (!GEP->collectOffset(DL, IndexBits, VarOffsets, LocalConst))
          return std::nullopt;
        std::optional<int64_t> SignedConst = LocalConst.trySExtValue();
        if (!SignedConst || (!IsSigned && *SignedConst < 0))
          return std::nullopt;
        if (AddOverflow(Total.Const, *SignedConst, Total.Const))
          return std::nullopt;

        for (const auto &[Var, ScaleAP] : VarOffsets) {
          std::optional<int64_t> Scale = ScaleAP.trySExtValue();
          if (!Scale || (!IsSigned && *Scale < 0))
            return std::nullopt;
          if (!IsSigned && !NW.hasNoUnsignedWrap()) {
            // nusw / inbounds requires the signed GEP index to be >= 0 for
            // unsigned non-wrap!
            bool NonNegIdx =
                isa<ZExtInst>(Var) || isProvenNonNegativeSigned(*Var);
            if (!NonNegIdx)
              return std::nullopt;
          }
          auto LVar = decomposeValue(*Var, IsSigned);
          if (!LVar || !Total.addScaled(*LVar, *Scale))
            return std::nullopt;
        }
        Cur = GEP->getPointerOperand();
        continue;
      }
      if (isa<BitCastOperator, GlobalAlias>(Cur)) {
        const Value *Next = getUnderlyingObject(Cur, /*MaxLookup=*/1);
        if (Next == Cur)
          break;
        Cur = Next;
        continue;
      }
      break;
    }

    if (Cur != Base)
      return std::nullopt;
    // Chaining >= 2 nusw-only GEPs does not preserve nusw without inbounds/nuw.
    if (NumGEPs >= 2 && !AllInBoundsOrNUW)
      return std::nullopt;
    return Total;
  }

  std::optional<LinearMapExpr> liftAccessSize(const AbstractAccess &Access,
                                              unsigned IndexBits,
                                              bool IsSigned) {
    if (!Access.hasSizeExpr()) {
      const AbstractValue &Sz = Access.getSize();
      if (Sz.isConstant()) {
        if (Sz.getConstant() > static_cast<uint64_t>(INT64_MAX))
          return std::nullopt;
        return LinearMapExpr{static_cast<int64_t>(Sz.getConstant()), {}};
      }
      if (!Sz.isSymbol() || !Sz.getSymbol()->getType()->isIntegerTy())
        return std::nullopt;
      const Value &Sym = *Sz.getSymbol();
      if (Sym.getType()->getIntegerBitWidth() > IndexBits)
        return std::nullopt;
      if (IsSigned && !isProvenNonNegativeSigned(Sym))
        return std::nullopt;
      return decomposeValue(Sym, IsSigned);
    }

    // MAIRScalarExpr size: check non-truncation to IndexBits and non-wrap per
    // node before lifting into Z (memoized in a single bottom-up pass).
    const MAIRScalarExpr &Root = Access.getSizeExpr();
    ScalarExprRangeMap RangeMemo;
    ConstantRange RootRange = Root.computeConstantRange(&DL, &RangeMemo);
    if (RootRange.getUnsignedMax().getActiveBits() > 62 ||
        RootRange.getUnsignedMax().getActiveBits() > IndexBits)
      return std::nullopt;

    auto LiftExpr =
        [&](auto &Self,
            const MAIRScalarExpr &E) -> std::optional<LinearMapExpr> {
      using Kind = MAIRScalarExpr::Kind;
      switch (E.getKind()) {
      case Kind::Constant: {
        const APInt &C = E.getConstant();
        if (C.getActiveBits() > 62)
          return std::nullopt;
        return LinearMapExpr{static_cast<int64_t>(C.getZExtValue()), {}};
      }
      case Kind::ZeroExtend:
        return Self(Self, E.operands().front());
      case Kind::LLVMValue: {
        const Value *V = E.getLLVMValue();
        if (!V || !V->getType()->isIntegerTy() ||
            V->getType()->getIntegerBitWidth() > 64)
          return std::nullopt;
        if (IsSigned && !isProvenNonNegativeSigned(*V))
          return std::nullopt;
        return decomposeValue(*V, IsSigned);
      }
      case Kind::Add: {
        if (exprNodeNeverUnsignedWraps(E, &DL, RangeMemo)) {
          LinearMapExpr Acc;
          for (const MAIRScalarExpr &Op : E.operands()) {
            auto Sub = Self(Self, Op);
            if (!Sub || !Acc.addScaled(*Sub, 1))
              return std::nullopt;
          }
          return Acc;
        }
        // Wrapping subtraction idiom in MAIRScalarExpr: `Add(-C, X)` in width w
        // equals `X - C` in Z whenever 0 <= C <= X < 2^w holds in UnsignedCS.
        if (!IsSigned && E.operands().size() == 2) {
          for (unsigned Idx = 0; Idx < 2; ++Idx) {
            const MAIRScalarExpr &ConstOp = E.operands()[Idx];
            const MAIRScalarExpr &ValOp = E.operands()[1 - Idx];
            if (ConstOp.getKind() != Kind::Constant ||
                !ConstOp.getConstant().isNegative())
              continue;
            APInt PosAP = -ConstOp.getConstant();
            if (PosAP.getActiveBits() > 62)
              continue;
            int64_t C = static_cast<int64_t>(PosAP.getZExtValue());
            auto Sub = Self(Self, ValOp);
            if (!Sub)
              continue;
            LinearMapExpr Need{C, {}};
            if (Need.addScaled(*Sub, -1) &&
                impliesLeZero(UnsignedCS, NumCSUnsignedVars, Need)) {
              int64_t NextC = 0;
              if (!SubOverflow(Sub->Const, C, NextC)) {
                Sub->Const = NextC;
                return Sub;
              }
            }
          }
        }
        return std::nullopt;
      }
      case Kind::Mul: {
        if (!exprNodeNeverUnsignedWraps(E, &DL, RangeMemo) ||
            E.operands().size() != 2)
          return std::nullopt;
        for (unsigned Idx = 0; Idx < 2; ++Idx) {
          if (E.operands()[Idx].getKind() == Kind::Constant) {
            const APInt &C = E.operands()[Idx].getConstant();
            if (C.getActiveBits() > 62)
              return std::nullopt;
            auto Sub = Self(Self, E.operands()[1 - Idx]);
            LinearMapExpr Out;
            if (!Sub ||
                !Out.addScaled(*Sub, static_cast<int64_t>(C.getZExtValue())))
              return std::nullopt;
            return Out;
          }
        }
        return std::nullopt;
      }
      default:
        return std::nullopt;
      }
    };
    return LiftExpr(LiftExpr, Root);
  }
};

} // namespace

bool isSymbolicSolverEnabled() { return ClSymbolicSolver; }

void setSymbolicSolverEnabled(bool Enable) { ClSymbolicSolver = Enable; }

struct SymbolicRangeOracle::DomConstraintCacheEntry {
  DenseMap<const BasicBlock *, std::unique_ptr<DualConstraintContext>> Blocks;
  LoopGuardsMap LoopGuards;
};

AnalysisKey SymbolicRangeAnalysis::Key;

SymbolicRangeOracle SymbolicRangeAnalysis::run(MAIRGraph &G,
                                               MAIRGraphAnalysisManager &AM) {
  ScalarEvolution *SE = getOptionalSE(G, AM);
  AssumptionCache *AC =
      isSymbolicSolverEnabled() ? getOptionalAC(G, AM) : nullptr;
  LazyValueInfo *LVI = getOptionalLVI(G, AM);
  return SymbolicRangeOracle(G, SE, AC, LVI);
}

SymbolicRangeOracle::SymbolicRangeOracle(MAIRGraph &G, ScalarEvolution *SE,
                                         AssumptionCache *AC,
                                         LazyValueInfo *LVI,
                                         SymbolicQueryBudget B)
    : GraphPtr(&G),
      DL(G.getFunction() ? &G.getFunction()->getDataLayout() : nullptr), SE(SE),
      AC(AC), LVI(LVI), Budget(B), SolverEnabled(isSymbolicSolverEnabled()),
      DomCache(SolverEnabled ? std::make_unique<DomConstraintCacheEntry>()
                             : nullptr) {}

SymbolicRangeOracle::~SymbolicRangeOracle() = default;
SymbolicRangeOracle::SymbolicRangeOracle(SymbolicRangeOracle &&) noexcept =
    default;
SymbolicRangeOracle &
SymbolicRangeOracle::operator=(SymbolicRangeOracle &&) noexcept = default;

bool SymbolicRangeOracle::invalidate(
    MAIRGraph &G, const PreservedAnalyses &PA,
    MAIRGraphAnalysisManager::Invalidator &Inv) {
  (void)G;
  (void)Inv;
  if (SolverEnabled != isSymbolicSolverEnabled())
    return true;
  auto PAC = PA.getChecker<SymbolicRangeAnalysis>();
  if (PAC.preserved() || PAC.preservedSet<AllAnalysesOn<MAIRGraph>>())
    return false;
  // Drop Observation*-keyed caches across MAIRGraph mutations while retaining
  // immutable IR-level DomCache, LoopGuards, and interned linear/SCEV anchors.
  RangeCache.clear();
  LVIBoundsCache.clear();
  RelationMemo.clear();
  Budget.LVIQueriesUsed = 0;
  Budget.NormalizationsUsed = 0;
  Budget.PredicateQueriesUsed = 0;
  return false;
}

void SymbolicRangeOracle::invalidate(const Observation &Obs) {
  RangeCache.erase(&Obs);
  if (!LVIBoundsCache.empty()) {
    for (auto It = LVIBoundsCache.begin(); It != LVIBoundsCache.end();) {
      auto Next = std::next(It);
      if (It->first.first == &Obs)
        LVIBoundsCache.erase(It);
      It = Next;
    }
  }
  if (!RelationMemo.empty()) {
    for (auto It = RelationMemo.begin(); It != RelationMemo.end();) {
      auto Next = std::next(It);
      if (It->first.first.first == &Obs || It->first.first.second == &Obs)
        RelationMemo.erase(It);
      It = Next;
    }
  }
}

void SymbolicRangeOracle::updateMergedConstEnd(const Observation &Obs,
                                               int64_t NewEndDelta) {
  auto It = RangeCache.find(&Obs);
  if (It != RangeCache.end() && It->second.HasConstSize) {
    It->second.EndDelta = NewEndDelta;
    It->second.OuterBoundsChecked = false;
    It->second.HasOuterBounds = false;
    It->second.Tier2Populated = false;
    It->second.OffsetSCEV = nullptr;
    It->second.SizeSCEV = nullptr;
  } else {
    RangeCache.erase(&Obs);
  }
  if (!LVIBoundsCache.empty()) {
    for (auto LIt = LVIBoundsCache.begin(); LIt != LVIBoundsCache.end();) {
      auto Next = std::next(LIt);
      if (LIt->first.first == &Obs)
        LVIBoundsCache.erase(LIt);
      LIt = Next;
    }
  }
  if (!RelationMemo.empty()) {
    for (auto RIt = RelationMemo.begin(); RIt != RelationMemo.end();) {
      auto Next = std::next(RIt);
      if (RIt->first.first.first == &Obs || RIt->first.first.second == &Obs)
        RelationMemo.erase(RIt);
      RIt = Next;
    }
  }
}

std::optional<SymbolicRangeOracle::SinglePositiveTerm>
SymbolicRangeOracle::extractSinglePositiveTerm(const SymbolicRange &R) const {
  if (!R.HasConstSize || R.getConstSize() > static_cast<uint64_t>(INT64_MAX))
    return std::nullopt;
  SinglePositiveTerm Out;
  if (R.StartAnchor.getKind() == SymbolicAnchor::Kind::IRValue) {
    Out.Val = static_cast<const Value *>(R.StartAnchor.getPayload());
  } else if (R.StartAnchor.getKind() == SymbolicAnchor::Kind::Interned) {
    const uintptr_t Id = R.StartAnchor.getInternedId();
    if (Id >= 1 && Id <= InternedLinearAnchors.size() &&
        InternedLinearAnchors[Id - 1].size() == 1) {
      const LinearTerm &T = InternedLinearAnchors[Id - 1][0];
      if (T.Scale > 0) {
        Out.Val = T.Val;
        Out.Scale = T.Scale;
        Out.ZeroExtended = T.ZeroExtended;
      }
    }
  }
  if (!Out.Val || !Out.Val->getType()->isIntegerTy() ||
      Out.Val->getType()->getIntegerBitWidth() > 64)
    return std::nullopt;
  return Out;
}

uintptr_t SymbolicRangeOracle::internLinearTerms(ArrayRef<LinearTerm> Terms) {
  if (Terms.size() == 1) {
    uint64_t PackedScale = (static_cast<uint64_t>(Terms[0].Scale) << 1) |
                           static_cast<uint64_t>(Terms[0].ZeroExtended);
    auto [It, Inserted] = SingleTermAnchorIndex.try_emplace(
        {Terms[0].Val, PackedScale}, InternedLinearAnchors.size() + 1);
    if (Inserted)
      InternedLinearAnchors.emplace_back(Terms.begin(), Terms.end());
    return It->second;
  }
  uint64_t H = Terms.size();
  for (const LinearTerm &T : Terms)
    H = llvm::hash_combine(H, T.Val, T.Scale, T.ZeroExtended);
  auto &Bucket = MultiTermAnchorIndex[H];
  for (uintptr_t Id : Bucket)
    if (llvm::equal(InternedLinearAnchors[Id - 1], Terms))
      return Id;
  InternedLinearAnchors.emplace_back(Terms.begin(), Terms.end());
  uintptr_t NewId = InternedLinearAnchors.size();
  Bucket.push_back(NewId);
  return NewId;
}

uintptr_t SymbolicRangeOracle::internSCEVAnchor(const SCEV *S) {
  uintptr_t BaseOffset = uintptr_t(1) << 28;
  auto [It, Inserted] =
      InternedSCEVAnchors.try_emplace(S, BaseOffset + NextInternId);
  if (Inserted)
    ++NextInternId;
  return It->second;
}

const SymbolicRange &SymbolicRangeOracle::getRange(const Observation &Obs) {
  auto [It, Inserted] = RangeCache.try_emplace(&Obs);
  if (!Inserted)
    return It->second;

  // 1. Initialize default opaque fallback.
  SymbolicRange &R = It->second;
  R.Base = Obs.getBase();
  R.StartAnchor = SymbolicAnchor::opaque(&Obs);
  R.EndAnchor = SymbolicAnchor::opaque(&Obs);

  const AbstractAccess *Access = getObservationBounds(Obs);
  if (!Access || !R.Base || !DL || !R.Base->getType()->isPointerTy())
    return R;
  R.HasKnownSize = Access->hasKnownSize();
  unsigned IndexBits = DL->getIndexTypeSizeInBits(R.Base->getType());
  if (IndexBits > 64)
    return R;

  auto MakeAnchor = [&](ArrayRef<LinearTerm> Terms) -> SymbolicAnchor {
    if (Terms.empty())
      return SymbolicAnchor::zero();
    if (Terms.size() == 1 && Terms[0].Scale == 1 && !Terms[0].ZeroExtended)
      return SymbolicAnchor::irValue(*Terms[0].Val);
    return SymbolicAnchor::interned(internLinearTerms(Terms));
  };

  // 2. Decompose start offset via DataLayout-only Tier 1.
  SmallVector<LinearTerm, 2> StartTerms;
  int64_t StartDelta = 0;
  bool StartOK = false;
  const AbstractValue &Off = Access->getOffset();
  if (Off.isConstant()) {
    if (Off.getConstant() <= static_cast<uint64_t>(INT64_MAX)) {
      StartDelta = static_cast<int64_t>(Off.getConstant());
      StartOK = true;
    }
  } else if (Off.isSymbol()) {
    const Value *Sym = Off.getSymbol();
    if (Sym->getType()->isIntegerTy()) {
      StartOK =
          decomposeScaledIndex(*Sym, 1, IndexBits, StartTerms, StartDelta);
      if (StartOK)
        canonicalizeTerms(StartTerms);
    } else if (Sym->getType()->isPointerTy()) {
      StartOK = decomposePointerRelativeToBase(*Sym, *R.Base, *DL, StartTerms,
                                               StartDelta);
    }
  }

  if (!StartOK) {
    if (SolverEnabled && SE && !Obs.hasConcreteRange())
      populateTier2(Obs, R);
    return R;
  }

  R.StartAnchor = MakeAnchor(StartTerms);
  R.StartDelta = StartDelta;

  // 3. Decompose end offset [Start, Start + Size).
  std::optional<uint64_t> ConstSize;
  if (Access->getSize().isConstant()) {
    ConstSize = Access->getSize().getConstant();
  } else if (Access->hasSizeExpr() && Access->getSizeExpr().getKind() ==
                                          MAIRScalarExpr::Kind::Constant) {
    const APInt &C = Access->getSizeExpr().getConstant();
    if (C.getActiveBits() <= 64)
      ConstSize = C.getZExtValue();
  }

  if (ConstSize) {
    int64_t EndDelta = 0;
    if (*ConstSize <= static_cast<uint64_t>(INT64_MAX) &&
        !AddOverflow(StartDelta, static_cast<int64_t>(*ConstSize), EndDelta)) {
      R.HasConstSize = true;
      R.EndAnchor = R.StartAnchor;
      R.EndDelta = EndDelta;
    }
    if (SolverEnabled && SE && !Obs.hasConcreteRange())
      populateTier2(Obs, R);
    return R;
  }

  SmallVector<LinearTerm, 2> EndTerms(StartTerms.begin(), StartTerms.end());
  int64_t SizeConst = 0;
  if (decomposeUnsignedSizeTerms(*Access, IndexBits, DL, EndTerms, SizeConst)) {
    int64_t EndDelta = 0;
    if (!AddOverflow(StartDelta, SizeConst, EndDelta)) {
      canonicalizeTerms(EndTerms);
      R.EndAnchor = MakeAnchor(EndTerms);
      R.EndDelta = EndDelta;
    }
  }
  if (SolverEnabled && SE && !Obs.hasConcreteRange())
    populateTier2(Obs, R);
  return R;
}

void SymbolicRangeOracle::populateTier2(const Observation &Obs,
                                        SymbolicRange &R) {
  if (R.Tier2Populated)
    return;
  R.Tier2Populated = true;
  if (!SE || !Budget.canNormalizeSCEV() || !R.Base ||
      !R.Base->getType()->isPointerTy())
    return;
  const AbstractAccess *Access = getObservationBounds(Obs);
  if (!Access)
    return;

  ++Budget.NormalizationsUsed;
  const SCEV *Addr =
      Access->getAddressSCEV(*SE, AbstractAccess::ZeroOffsetBase::Opaque);
  if (Addr && Addr->getType()->isPointerTy()) {
    const SCEV *Off =
        SE->getMinusSCEV(Addr, SE->getUnknown(const_cast<Value *>(R.Base)));
    if (!isa<SCEVCouldNotCompute>(Off))
      R.OffsetSCEV = Off;
  }
  R.SizeSCEV = getSizeSCEV(*Access, *SE);

  // Upgrade constant-sized loop/polynomial ranges to canonical SCEV anchors so
  // AddRec fields like arr[i].f0 and arr[i].f1 share one anchor ID.
  if (R.OffsetSCEV && R.HasConstSize && !R.StartAnchor.isZero()) {
    uint64_t Width = R.getConstSize();
    auto [AnchorSCEV, PeeledC] = decomposeAffineSCEV(*SE, R.OffsetSCEV);
    int64_t EndC = 0;
    if (Width <= static_cast<uint64_t>(INT64_MAX) &&
        !AddOverflow(PeeledC, static_cast<int64_t>(Width), EndC)) {
      R.StartAnchor =
          AnchorSCEV->isZero()
              ? SymbolicAnchor::zero()
              : SymbolicAnchor::interned(internSCEVAnchor(AnchorSCEV));
      R.StartDelta = PeeledC;
      R.EndAnchor = R.StartAnchor;
      R.EndDelta = EndC;
    }
  }
}

std::optional<std::pair<int64_t, int64_t>>
SymbolicRangeOracle::getFastOuterBounds(const Observation &Obs,
                                        const Loop *ContextLoop) {
  MAIRGraph &Graph = *GraphPtr;
  const SymbolicRange &R = getRange(Obs);
  if (!R.HasKnownSize || !DL)
    return std::nullopt;
  if (R.StartAnchor.isZero() && R.HasConstSize)
    return std::make_pair(R.StartDelta, R.EndDelta);

  // 1. Tier-1 KnownBits bounds (handles `p[idx & 63]` without SCEV), cached
  // per observation when contextual loop guards are not active.
  SymbolicRange &CachedR = RangeCache.find(&Obs)->second;
  if (!SolverEnabled && CachedR.OuterBoundsChecked) {
    if (!CachedR.HasOuterBounds)
      return std::nullopt;
    return std::make_pair(CachedR.OuterLo, CachedR.OuterHi);
  }
  if (!SolverEnabled)
    CachedR.OuterBoundsChecked = true;

  if (std::optional<SinglePositiveTerm> Term =
          extractSinglePositiveTerm(CachedR)) {
    const DominatorTree *DT = (SolverEnabled && Graph.hasLoopInfo())
                                  ? &Graph.getDominatorTree()
                                  : nullptr;
    AssumptionCache *QueryAC = SolverEnabled ? AC : nullptr;
    const Instruction *QueryCtx = (SolverEnabled && Obs.getParent())
                                      ? &Obs.getParent()->getAnchor()
                                      : nullptr;
    SimplifyQuery SQ(*DL, DT, QueryAC, QueryCtx);
    ConstantRange CR = computeConstantRangeIncludingKnownBits(
        Term->Val, /*ForSigned=*/!Term->ZeroExtended, SQ);
    if (!CR.isEmptySet() && !CR.isFullSet()) {
      int64_t LoIdx = 0, HiIdx = 0;
      bool RangeOK = false;
      if (Term->ZeroExtended) {
        APInt MinU = CR.getUnsignedMin();
        APInt MaxU = CR.getUnsignedMax();
        if (MaxU.getActiveBits() <= 62) {
          LoIdx = static_cast<int64_t>(MinU.getZExtValue());
          HiIdx = static_cast<int64_t>(MaxU.getZExtValue());
          RangeOK = true;
        }
      } else {
        std::optional<int64_t> MinS = CR.getSignedMin().trySExtValue();
        std::optional<int64_t> MaxS = CR.getSignedMax().trySExtValue();
        if (MinS && MaxS && *MinS <= *MaxS) {
          LoIdx = *MinS;
          HiIdx = *MaxS;
          RangeOK = true;
        }
      }
      if (RangeOK) {
        int64_t MinScaled = 0, MaxScaled = 0, Lo = 0, Mid = 0, Hi = 0;
        if (!MulOverflow(LoIdx, Term->Scale, MinScaled) &&
            !MulOverflow(HiIdx, Term->Scale, MaxScaled) &&
            !AddOverflow(CachedR.StartDelta, MinScaled, Lo) &&
            !AddOverflow(CachedR.StartDelta, MaxScaled, Mid) &&
            !AddOverflow(Mid, static_cast<int64_t>(CachedR.getConstSize()),
                         Hi)) {
          const unsigned IndexBits =
              DL->getIndexTypeSizeInBits(CachedR.Base->getType());
          if (IndexBits < 64) {
            const int64_t MinPtrOff = -(int64_t(1) << (IndexBits - 1));
            const int64_t MaxPtrOff = (int64_t(1) << (IndexBits - 1)) - 1;
            if (Lo < MinPtrOff || Hi > MaxPtrOff + 1)
              return std::nullopt;
          }
          CachedR.HasOuterBounds = true;
          CachedR.OuterLo = Lo;
          CachedR.OuterHi = Hi;
          return std::make_pair(Lo, Hi);
        }
      }
    }
  }

  if (!SolverEnabled)
    return std::nullopt;

  // 2. Tier-2 SCEV ConstantRange + loop guards.
  SymbolicRange &MutR = RangeCache[&Obs];
  populateTier2(Obs, MutR);
  if (!SE || !MutR.OffsetSCEV || !MutR.SizeSCEV)
    return std::nullopt;

  auto [WideTy, OffW, SizeW] =
      widenOffsetAndSizeSCEV(*SE, *MutR.Base, *MutR.OffsetSCEV, *MutR.SizeSCEV);
  (void)WideTy;
  if (ContextLoop) {
    LoopGuardsMap *Guards = DomCache ? &DomCache->LoopGuards : nullptr;
    OffW = applyCachedLoopGuards(*SE, OffW, ContextLoop, Guards);
    SizeW = applyCachedLoopGuards(*SE, SizeW, ContextLoop, Guards);
  }
  const SCEV *EndW = SE->getAddExpr(OffW, SizeW);
  std::optional<int64_t> Lo = SE->getSignedRangeMin(OffW).trySExtValue();
  std::optional<int64_t> Hi = SE->getSignedRangeMax(EndW).trySExtValue();
  if (Lo && Hi && *Lo <= *Hi)
    return std::make_pair(*Lo, *Hi);
  return std::nullopt;
}

std::optional<std::pair<int64_t, int64_t>>
SymbolicRangeOracle::getLVIOuterBounds(const Observation &Obs,
                                       const Instruction *Ctx) {
  MAIRGraph &Graph = *GraphPtr;
  const ProgramPoint *PP = Obs.getParent();
  const Instruction *AnchorCtx = PP ? &PP->getAnchor() : Ctx;
  if (!LVI || !AnchorCtx || !DL)
    return std::nullopt;
  const Instruction *CacheCtx = Ctx ? Ctx : AnchorCtx;
  auto CachedIt = LVIBoundsCache.find({&Obs, CacheCtx});
  if (CachedIt != LVIBoundsCache.end()) {
    if (CachedIt->second.first > CachedIt->second.second)
      return std::nullopt;
    return CachedIt->second;
  }
  if (!Budget.canQueryLVI())
    return std::nullopt;

  const SymbolicRange &R = getRange(Obs);
  if (!R.HasKnownSize || !R.Base || !R.Base->getType()->isPointerTy())
    return std::nullopt;
  const unsigned IndexBits = DL->getIndexTypeSizeInBits(R.Base->getType());
  if (IndexBits > 64)
    return std::nullopt;

  const AbstractAccess *Access = getObservationBounds(Obs);
  if (!Access)
    return std::nullopt;

  int64_t BaseDelta = R.StartDelta;
  uint64_t ConstWidth = 0;
  bool VariableSizeQuery = false;
  std::optional<SinglePositiveTerm> Term = extractSinglePositiveTerm(R);
  if (Term) {
    ConstWidth = R.getConstSize();
  } else if (R.HasConstSize &&
             R.getConstSize() <= static_cast<uint64_t>(INT64_MAX)) {
    // Fallback for composite indices (such as `%sum = add nuw nsw %a, %b`)
    // split into >=2 terms by Tier-1 linear decomposition: query LVI directly
    // on the unsplit byte-offset or single-variable GEP index Value!
    ConstWidth = R.getConstSize();
    const AbstractValue &Off = Access->getOffset();
    if (Off.isSymbol()) {
      const Value *Sym = Off.getSymbol();
      if (Sym->getType()->isIntegerTy() &&
          Sym->getType()->getIntegerBitWidth() <= IndexBits) {
        Term = SinglePositiveTerm{
            Sym, 1, Sym->getType()->getIntegerBitWidth() < IndexBits};
        BaseDelta = 0;
      } else if (const auto *GEP = dyn_cast<GEPOperator>(Sym)) {
        if (GEP->getPointerOperand() == R.Base) {
          SmallMapVector<Value *, APInt, 4> VarOffsets;
          APInt LocalConst(IndexBits, 0);
          if (GEP->collectOffset(*DL, IndexBits, VarOffsets, LocalConst) &&
              VarOffsets.size() == 1) {
            const Value *IdxV = VarOffsets.front().first;
            std::optional<int64_t> Scale =
                VarOffsets.front().second.trySExtValue();
            std::optional<int64_t> CDelta = LocalConst.trySExtValue();
            if (IdxV->getType()->isIntegerTy() &&
                IdxV->getType()->getIntegerBitWidth() <= IndexBits && Scale &&
                *Scale > 0 && CDelta) {
              bool ZExt = false;
              if (const auto *ZE = dyn_cast<ZExtInst>(IdxV)) {
                IdxV = ZE->getOperand(0);
                ZExt = true;
              }
              Term = SinglePositiveTerm{IdxV, *Scale, ZExt};
              BaseDelta = *CDelta;
            }
          }
        }
      }
    }
  } else if (R.StartAnchor.isZero() && !Access->hasSizeExpr() &&
             Access->getSize().isSymbol()) {
    // Constant start + symbolic unsigned byte size (e.g. [Base + C, + %len)).
    const Value *SzSym = Access->getSize().getSymbol();
    if (SzSym->getType()->isIntegerTy() &&
        SzSym->getType()->getIntegerBitWidth() <= IndexBits) {
      Term = SinglePositiveTerm{SzSym, 1, /*ZeroExtended=*/true};
      BaseDelta = R.StartDelta;
      VariableSizeQuery = true;
    }
  }

  if (!Term)
    return std::nullopt;

  // Prefer Ctx when Term->Val dominates Ctx (capturing branch facts at the
  // comparison point), falling back to AnchorCtx for post-dominating locals.
  const Instruction *QueryCtx = nullptr;
  if (Ctx && canQueryLVIAt(Graph, *Term->Val, *Ctx))
    QueryCtx = Ctx;
  else if (canQueryLVIAt(Graph, *Term->Val, *AnchorCtx))
    QueryCtx = AnchorCtx;
  else
    return std::nullopt;

  ++Budget.LVIQueriesUsed;
  LVIBoundsCache[{&Obs, CacheCtx}] = {1, 0};

  ConstantRange CR(Term->Val->getType()->getIntegerBitWidth(), /*full=*/true);
  const DominatorTree *DT =
      Graph.hasLoopInfo() ? &Graph.getDominatorTree() : nullptr;
  if (PP && PP->getSite().isEdge() && QueryCtx == AnchorCtx &&
      isGuaranteedNotToBeUndef(Term->Val, AC, AnchorCtx, DT)) {
    CR = LVI->getConstantRangeOnEdge(
        const_cast<Value *>(Term->Val),
        const_cast<BasicBlock *>(PP->getSite().getEdgeFrom()),
        const_cast<BasicBlock *>(PP->getSite().getEdgeTo()),
        const_cast<Instruction *>(AnchorCtx));
  } else {
    CR = LVI->getConstantRange(const_cast<Value *>(Term->Val),
                               const_cast<Instruction *>(QueryCtx),
                               /*UndefAllowed=*/false);
  }
  if (CR.isEmptySet() || CR.isFullSet())
    return std::nullopt;

  int64_t Lo = 0, Hi = 0;
  if (VariableSizeQuery) {
    APInt MaxU = CR.getUnsignedMax();
    if (MaxU.getActiveBits() > 62)
      return std::nullopt;
    Lo = BaseDelta;
    if (AddOverflow(BaseDelta, static_cast<int64_t>(MaxU.getZExtValue()), Hi))
      return std::nullopt;
  } else {
    int64_t LoIdx = 0, HiIdx = 0;
    if (Term->ZeroExtended) {
      APInt MinU = CR.getUnsignedMin();
      APInt MaxU = CR.getUnsignedMax();
      if (MaxU.getActiveBits() > 62)
        return std::nullopt;
      LoIdx = static_cast<int64_t>(MinU.getZExtValue());
      HiIdx = static_cast<int64_t>(MaxU.getZExtValue());
    } else {
      std::optional<int64_t> MinS = CR.getSignedMin().trySExtValue();
      std::optional<int64_t> MaxS = CR.getSignedMax().trySExtValue();
      if (!MinS || !MaxS || *MinS > *MaxS)
        return std::nullopt;
      LoIdx = *MinS;
      HiIdx = *MaxS;
    }

    int64_t MinScaled = 0, MaxScaled = 0, Mid = 0;
    if (MulOverflow(LoIdx, Term->Scale, MinScaled) ||
        MulOverflow(HiIdx, Term->Scale, MaxScaled) ||
        AddOverflow(BaseDelta, MinScaled, Lo) ||
        AddOverflow(BaseDelta, MaxScaled, Mid) ||
        AddOverflow(Mid, static_cast<int64_t>(ConstWidth), Hi))
      return std::nullopt;
  }

  if (IndexBits < 64) {
    const int64_t MinPtrOff = -(int64_t(1) << (IndexBits - 1));
    const int64_t MaxPtrOff = (int64_t(1) << (IndexBits - 1)) - 1;
    if (Lo < MinPtrOff || Hi > MaxPtrOff + 1)
      return std::nullopt;
  }

  LVIBoundsCache[{&Obs, CacheCtx}] = {Lo, Hi};
  return std::make_pair(Lo, Hi);
}

namespace {
DualConstraintContext &getOrBuildDomConstraints(
    MAIRGraph &Graph, const DataLayout &DL, AssumptionCache *AC,
    LazyValueInfo *LVI, SymbolicQueryBudget *Budget, const BasicBlock &CtxBB,
    DenseMap<const BasicBlock *, std::unique_ptr<DualConstraintContext>> &Map) {
  auto &Slot = Map[&CtxBB];
  if (Slot)
    return *Slot;

  const DominatorTree *DT =
      Graph.hasLoopInfo() ? &Graph.getDominatorTree() : nullptr;
  auto EntryIt = CtxBB.getFirstNonPHIOrDbgOrAlloca();
  const Instruction *EntryCtx =
      EntryIt != CtxBB.end() ? &*EntryIt : CtxBB.getTerminator();
  Slot = std::make_unique<DualConstraintContext>(DL, AC, DT, &Graph, LVI,
                                                 EntryCtx, Budget);
  if (!DT)
    return *Slot;

  // Walk the idom chain top-down from root to CtxBB so outer bounds (such as
  // %len >= 4) enter UnsignedCS before inner wrapping idioms (%len - 4).
  SmallVector<const BasicBlock *, 16> Chain;
  for (const DomTreeNode *N = DT->getNode(&CtxBB); N; N = N->getIDom())
    Chain.push_back(N->getBlock());
  std::reverse(Chain.begin(), Chain.end());

  for (size_t I = 0; I + 1 < Chain.size(); ++I) {
    const BasicBlock *DomBB = Chain[I];
    const auto *BI = dyn_cast<BranchInst>(DomBB->getTerminator());
    if (!BI || !BI->isConditional())
      continue;
    BasicBlock *Succ0 = BI->getSuccessor(0);
    BasicBlock *Succ1 = BI->getSuccessor(1);
    if (Succ0 == Succ1)
      continue;
    if (DT->dominates(BasicBlockEdge(DomBB, Succ0), &CtxBB))
      Slot->addConditionFacts(*BI->getCondition(), /*IsTrue=*/true);
    else if (DT->dominates(BasicBlockEdge(DomBB, Succ1), &CtxBB))
      Slot->addConditionFacts(*BI->getCondition(), /*IsTrue=*/false);
  }

  if (AC) {
    for (auto &AssumeVH : AC->assumptions()) {
      if (!AssumeVH)
        continue;
      if (const auto *Assume = dyn_cast<AssumeInst>(AssumeVH))
        if (isValidAssumeForContext(Assume, EntryCtx, DT))
          Slot->addConditionFacts(*Assume->getArgOperand(0), /*IsTrue=*/true);
    }
  }
  return *Slot;
}
} // namespace

bool SymbolicRangeOracle::isContainedInConcrete(const Observation &Obs,
                                                uint64_t Begin, uint64_t End,
                                                const Instruction *Ctx) {
  MAIRGraph &Graph = *GraphPtr;
  if (Begin > End || End > static_cast<uint64_t>(INT64_MAX))
    return false;
  const SymbolicRange &PreR = getRange(Obs);
  if (PreR.HasConstSize && PreR.getConstSize() > End - Begin)
    return false;

  const Loop *ContextLoop =
      (SolverEnabled && Ctx && Graph.hasLoopInfo())
          ? Graph.getLoopInfo().getLoopFor(Ctx->getParent())
          : nullptr;
  if (auto Outer = getFastOuterBounds(Obs, ContextLoop)) {
    if (Outer->first >= static_cast<int64_t>(Begin) &&
        Outer->second <= static_cast<int64_t>(End))
      return true;
  }
  if (auto LVIOuter = getLVIOuterBounds(Obs, Ctx)) {
    if (LVIOuter->first >= static_cast<int64_t>(Begin) &&
        LVIOuter->second <= static_cast<int64_t>(End))
      return true;
  }

  if (!SolverEnabled || !Ctx || !Budget.canQueryPredicate())
    return false;

  const AbstractAccess *Access = getObservationBounds(Obs);
  if (!Access || !Access->getBase() || !DL)
    return false;

  // 1. Tier-2 contextual SCEV check.
  SymbolicRange &R = RangeCache[&Obs];
  populateTier2(Obs, R);
  if (SE && R.OffsetSCEV && R.SizeSCEV) {
    ++Budget.PredicateQueriesUsed;
    auto [WideTy, OffW, SizeW] =
        widenOffsetAndSizeSCEV(*SE, *R.Base, *R.OffsetSCEV, *R.SizeSCEV);
    const SCEV *BeginS = SE->getConstant(WideTy, Begin);
    const SCEV *EndS = SE->getConstant(WideTy, End);
    LoopGuardsMap *Guards = DomCache ? &DomCache->LoopGuards : nullptr;
    if (proveSCEVNonNegative(*SE, SE->getMinusSCEV(OffW, BeginS), Ctx,
                             ContextLoop, Guards) &&
        proveSCEVNonNegative(
            *SE, SE->getMinusSCEV(EndS, SE->getAddExpr(OffW, SizeW)), Ctx,
            ContextLoop, Guards))
      return true;
  }

  // 2. Tier-3 ConstraintSystem check across dominating branches/diamonds.
  if (!Budget.canQueryPredicate())
    return false;
  ++Budget.PredicateQueriesUsed;
  unsigned IndexBits = DL->getIndexTypeSizeInBits(Access->getBase()->getType());
  DualConstraintContext &DCC = getOrBuildDomConstraints(
      Graph, *DL, AC, LVI, &Budget, *Ctx->getParent(), DomCache->Blocks);
  for (bool IsSigned : {false, true}) {
    auto LStart = DCC.liftAccessStart(Obs, *Access, IsSigned);
    auto LSize = DCC.liftAccessSize(*Access, IndexBits, IsSigned);
    if (!LStart || !LSize)
      continue;
    LinearMapExpr LowCheck{static_cast<int64_t>(Begin), {}};
    if (!LowCheck.addScaled(*LStart, -1))
      continue;
    LinearMapExpr HighCheck = *LStart;
    if (!HighCheck.addScaled(*LSize, 1))
      continue;
    if (SubOverflow(HighCheck.Const, static_cast<int64_t>(End),
                    HighCheck.Const))
      continue;
    const ConstraintSystem &CS = IsSigned ? DCC.SignedCS : DCC.UnsignedCS;
    unsigned NVars = IsSigned ? DCC.NumCSSignedVars : DCC.NumCSUnsignedVars;
    if (DualConstraintContext::impliesLeZero(CS, NVars, LowCheck) &&
        DualConstraintContext::impliesLeZero(CS, NVars, HighCheck))
      return true;
  }
  return false;
}

RangeRelation SymbolicRangeOracle::relate(const Observation &A,
                                          const Observation &B,
                                          const Instruction *Ctx) {
  MAIRGraph &Graph = *GraphPtr;
  if (A.getBase() != B.getBase() || !A.getBase())
    return RangeRelation::Unknown;

  const SymbolicRange &RA = getRange(A);
  const SymbolicRange &RB = getRange(B);
  if (!RA.HasKnownSize || !RB.HasKnownSize)
    return RangeRelation::Unknown;

  auto ClassifyExactEndpoints = [](int64_t ABegin, int64_t AEnd, int64_t BBegin,
                                   int64_t BEnd) -> RangeRelation {
    if (ABegin == BBegin && AEnd == BEnd)
      return RangeRelation::Equal;
    if (ABegin <= BBegin && BEnd <= AEnd)
      return RangeRelation::AContainsB;
    if (BBegin <= ABegin && AEnd <= BEnd)
      return RangeRelation::BContainsA;
    if (AEnd == BBegin)
      return RangeRelation::LeftAbutsRight;
    if (BEnd == ABegin)
      return RangeRelation::RightAbutsLeft;
    if (AEnd < BBegin || BEnd < ABegin)
      return RangeRelation::Disjoint;
    return RangeRelation::OverlapsContiguous;
  };

  // 1. Tier-1 anchor-equality fast checks (O(1), no SCEV needed).
  if (!RA.StartAnchor.isOpaque() && RA.StartAnchor == RB.StartAnchor &&
      RA.HasConstSize && RB.HasConstSize) {
    return ClassifyExactEndpoints(RA.StartDelta, RA.EndDelta, RB.StartDelta,
                                  RB.EndDelta);
  }
  if (!RA.StartAnchor.isOpaque() && !RA.EndAnchor.isOpaque() &&
      RA.StartAnchor == RB.StartAnchor && RA.EndAnchor == RB.EndAnchor &&
      RA.StartDelta == RB.StartDelta && RA.EndDelta == RB.EndDelta)
    return RangeRelation::Equal;
  if (!RA.EndAnchor.isOpaque() && RA.EndAnchor == RB.StartAnchor &&
      RA.EndDelta == RB.StartDelta)
    return RangeRelation::LeftAbutsRight;
  if (!RB.EndAnchor.isOpaque() && RB.EndAnchor == RA.StartAnchor &&
      RB.EndDelta == RA.StartDelta)
    return RangeRelation::RightAbutsLeft;

  // Concrete vs Symbolic asymmetric containment via fast outer bounds.
  if (RA.StartAnchor.isZero() && RA.HasConstSize && RA.StartDelta >= 0 &&
      isContainedInConcrete(B, static_cast<uint64_t>(RA.StartDelta),
                            static_cast<uint64_t>(RA.EndDelta), Ctx))
    return RangeRelation::AContainsB;
  if (RB.StartAnchor.isZero() && RB.HasConstSize && RB.StartDelta >= 0 &&
      isContainedInConcrete(A, static_cast<uint64_t>(RB.StartDelta),
                            static_cast<uint64_t>(RB.EndDelta), Ctx))
    return RangeRelation::BContainsA;

  if (!SolverEnabled)
    return RangeRelation::Unknown;

  const BasicBlock *CtxBB = Ctx ? Ctx->getParent() : nullptr;
  RelationMemoKey MemoKey{{&A, &B}, Ctx};
  auto MemoIt = RelationMemo.find(MemoKey);
  if (MemoIt != RelationMemo.end())
    return MemoIt->second;

  auto Remember = [&](RangeRelation Rel) {
    if (RelationMemo.size() < 4096)
      RelationMemo[MemoKey] = Rel;
    return Rel;
  };

  // 2. Tier-2 SCEV difference & Theorem A (M = max(W, w1, w2) + 2) prover.
  SymbolicRange &MutRA = RangeCache[&A];
  SymbolicRange &MutRB = RangeCache[&B];
  populateTier2(A, MutRA);
  populateTier2(B, MutRB);
  if (!MutRA.StartAnchor.isOpaque() && MutRA.StartAnchor == MutRB.StartAnchor &&
      MutRA.HasConstSize && MutRB.HasConstSize) {
    return Remember(ClassifyExactEndpoints(MutRA.StartDelta, MutRA.EndDelta,
                                           MutRB.StartDelta, MutRB.EndDelta));
  }

  const Loop *ContextLoop = (CtxBB && Graph.hasLoopInfo())
                                ? Graph.getLoopInfo().getLoopFor(CtxBB)
                                : nullptr;

  if (SE && MutRA.OffsetSCEV && MutRB.OffsetSCEV && MutRA.SizeSCEV &&
      MutRB.SizeSCEV && Budget.canQueryPredicate()) {
    ++Budget.PredicateQueriesUsed;
    unsigned IndexBits =
        SE->getTypeSizeInBits(SE->getEffectiveSCEVType(A.getBase()->getType()));
    unsigned WA = SE->getTypeSizeInBits(MutRA.SizeSCEV->getType());
    unsigned WB = SE->getTypeSizeInBits(MutRB.SizeSCEV->getType());
    unsigned WideBits = std::max({IndexBits, WA, WB}) + 2;
    Type *WideTy = IntegerType::get(SE->getContext(), WideBits);

    const SCEV *DeltaIdx = SE->getMinusSCEV(MutRB.OffsetSCEV, MutRA.OffsetSCEV);
    if (!isa<SCEVCouldNotCompute>(DeltaIdx)) {
      const SCEV *Delta = SE->getNoopOrSignExtend(DeltaIdx, WideTy);
      const SCEV *SizeA = SE->getNoopOrZeroExtend(MutRA.SizeSCEV, WideTy);
      const SCEV *SizeB = SE->getNoopOrZeroExtend(MutRB.SizeSCEV, WideTy);

      if (Delta->isZero() && SizeA == SizeB)
        return Remember(RangeRelation::Equal);
      if (SE->getMinusSCEV(Delta, SizeA)->isZero())
        return Remember(RangeRelation::LeftAbutsRight);
      if (SE->getAddExpr(Delta, SizeB)->isZero())
        return Remember(RangeRelation::RightAbutsLeft);

      LoopGuardsMap *Guards = DomCache ? &DomCache->LoopGuards : nullptr;
      auto FitsInUptr = [&](const SCEV *Sz, unsigned OrigBits) {
        if (OrigBits <= IndexBits)
          return true;
        APInt MaxUptr = APInt::getMaxValue(IndexBits).zext(WideBits);
        if (SE->getUnsignedRangeMax(Sz).ule(MaxUptr))
          return true;
        return ContextLoop &&
               SE->getUnsignedRangeMax(
                     applyCachedLoopGuards(*SE, Sz, ContextLoop, Guards))
                   .ule(MaxUptr);
      };

      // Test AContainsB: 0 <= Delta && Delta + SizeB <= SizeA.
      if (FitsInUptr(SizeA, WA) &&
          proveSCEVNonNegative(*SE, Delta, Ctx, ContextLoop, Guards) &&
          proveSCEVNonNegative(
              *SE, SE->getMinusSCEV(SizeA, SE->getAddExpr(Delta, SizeB)), Ctx,
              ContextLoop, Guards))
        return Remember(RangeRelation::AContainsB);

      // Test BContainsA: 0 <= -Delta && -Delta + SizeA <= SizeB.
      const SCEV *NegDelta = SE->getNegativeSCEV(Delta);
      if (FitsInUptr(SizeB, WB) &&
          proveSCEVNonNegative(*SE, NegDelta, Ctx, ContextLoop, Guards) &&
          proveSCEVNonNegative(
              *SE, SE->getMinusSCEV(SizeB, SE->getAddExpr(NegDelta, SizeA)),
              Ctx, ContextLoop, Guards))
        return Remember(RangeRelation::BContainsA);
    }
  }

  // 3. Tier-3 ConstraintSystem relational inequality solver (Theorem B).
  if (CtxBB && DL && Budget.canQueryPredicate()) {
    const AbstractAccess *AccA = getObservationBounds(A);
    const AbstractAccess *AccB = getObservationBounds(B);
    if (AccA && AccB) {
      ++Budget.PredicateQueriesUsed;
      unsigned IndexBits = DL->getIndexTypeSizeInBits(A.getBase()->getType());
      DualConstraintContext &DCC = getOrBuildDomConstraints(
          Graph, *DL, AC, LVI, &Budget, *CtxBB, DomCache->Blocks);
      for (bool IsSigned : {false, true}) {
        auto LA = DCC.liftAccessStart(A, *AccA, IsSigned);
        auto LB = DCC.liftAccessStart(B, *AccB, IsSigned);
        auto SA = DCC.liftAccessSize(*AccA, IndexBits, IsSigned);
        auto SB = DCC.liftAccessSize(*AccB, IndexBits, IsSigned);
        if (!LA || !LB || !SA || !SB)
          continue;

        LinearMapExpr EndA = *LA;
        LinearMapExpr EndB = *LB;
        if (!EndA.addScaled(*SA, 1) || !EndB.addScaled(*SB, 1))
          continue;

        const ConstraintSystem &CS = IsSigned ? DCC.SignedCS : DCC.UnsignedCS;
        unsigned NVars = IsSigned ? DCC.NumCSSignedVars : DCC.NumCSUnsignedVars;
        auto ImpliesLe = [&](const LinearMapExpr &L, const LinearMapExpr &R) {
          LinearMapExpr Diff = L;
          return Diff.addScaled(R, -1) &&
                 DualConstraintContext::impliesLeZero(CS, NVars, Diff);
        };

        std::optional<bool> LA_le_LB, LB_le_LA, EndA_le_EndB, EndB_le_EndA;
        auto GetLA_le_LB = [&] {
          return LA_le_LB ? *LA_le_LB : *(LA_le_LB = ImpliesLe(*LA, *LB));
        };
        auto GetLB_le_LA = [&] {
          return LB_le_LA ? *LB_le_LA : *(LB_le_LA = ImpliesLe(*LB, *LA));
        };
        auto GetEndA_le_EndB = [&] {
          return EndA_le_EndB ? *EndA_le_EndB
                              : *(EndA_le_EndB = ImpliesLe(EndA, EndB));
        };
        auto GetEndB_le_EndA = [&] {
          return EndB_le_EndA ? *EndB_le_EndA
                              : *(EndB_le_EndA = ImpliesLe(EndB, EndA));
        };

        if (GetLA_le_LB() && GetLB_le_LA() && GetEndA_le_EndB() &&
            GetEndB_le_EndA())
          return Remember(RangeRelation::Equal);
        if (GetLA_le_LB() && GetEndB_le_EndA())
          return Remember(RangeRelation::AContainsB);
        if (GetLB_le_LA() && GetEndA_le_EndB())
          return Remember(RangeRelation::BContainsA);
        if (ImpliesLe(EndA, *LB) && ImpliesLe(*LB, EndA))
          return Remember(RangeRelation::LeftAbutsRight);
        if (ImpliesLe(EndB, *LA) && ImpliesLe(*LA, EndB))
          return Remember(RangeRelation::RightAbutsLeft);
      }
    }
  }

  return Remember(RangeRelation::Unknown);
}

bool SymbolicRangeOracle::covers(const Observation &Witness,
                                 const Observation &Target,
                                 const Instruction *Ctx) {
  MAIRGraph &Graph = *GraphPtr;
  if (Witness.getBase() != Target.getBase() || !Target.isDeletable() ||
      Witness.getLevel() < Target.getLevel())
    return false;
  if (Witness.isAtomic() != Target.isAtomic() &&
      (!Witness.isMergeable() || !Target.isMergeable()))
    return false;
  if (Witness.isVolatile() != Target.isVolatile() &&
      Graph.getOptimizationConfig().distinguishesVolatile())
    return false;

  if (Witness.isContiguous()) {
    if (!Target.isContiguous() && !Target.isMasked())
      return false;
    RangeRelation Rel = relate(Witness, Target, Ctx);
    if (Rel == RangeRelation::Equal || Rel == RangeRelation::AContainsB)
      return true;
    if (!SolverEnabled) {
      if (Rel != RangeRelation::Unknown)
        return false;
      if (Witness.hasConcreteRange() != Target.hasConcreteRange())
        return false;
      return Witness.covers(Target, SE).isFull();
    }
    return Witness.covers(Target, SE).isFull();
  }
  return Witness.covers(Target, SE).isFull();
}

std::optional<AbstractAccess> SymbolicRangeOracle::tryMergeContiguous(
    const Observation &A, const Observation &B, const Instruction *Ctx) {
  MAIRGraph &Graph = *GraphPtr;
  if (!A.isMergeable() || !B.isMergeable() || A.getBase() != B.getBase() ||
      A.getLevel() != B.getLevel() || !DL)
    return std::nullopt;
  const AbstractAccess *AccA = A.getContiguousRegion();
  const AbstractAccess *AccB = B.getContiguousRegion();
  if (!AccA || !AccB || !AccA->getBase() ||
      !AccA->getBase()->getType()->isPointerTy())
    return std::nullopt;

  // 1. Check Tier-1 / cached SymbolicRangeOracle relation first so shared
  // constant-sized anchors (e.g. multi-dim GEP struct fields p[i].f0 + p[i].f1)
  // merge in O(1) without constructing ScalarEvolution expressions.
  RangeRelation Rel = relate(A, B, Ctx);
  if (Rel == RangeRelation::Equal || Rel == RangeRelation::AContainsB) {
    AbstractAccess Out = *AccA;
    if (Rel == RangeRelation::Equal)
      Out.setAlign(std::max(AccA->getAlign(), AccB->getAlign()));
    return Out;
  }
  if (Rel == RangeRelation::BContainsA)
    return *AccB;

  const SymbolicRange &RA = getRange(A);
  const SymbolicRange &RB = getRange(B);
  if ((Rel == RangeRelation::LeftAbutsRight ||
       Rel == RangeRelation::RightAbutsLeft ||
       Rel == RangeRelation::OverlapsContiguous) &&
      !RA.StartAnchor.isOpaque() && RA.StartAnchor == RB.StartAnchor &&
      RA.HasConstSize && RB.HasConstSize) {
    const int64_t UnionBegin = std::min(RA.StartDelta, RB.StartDelta);
    const int64_t UnionEnd = std::max(RA.EndDelta, RB.EndDelta);
    int64_t UnionWidth = 0;
    if (!SubOverflow(UnionEnd, UnionBegin, UnionWidth) && UnionWidth >= 0) {
      if (RA.StartAnchor.isZero() && UnionBegin >= 0) {
        Align OutAlign = std::max(
            commonAlignment(AccA->getAlign(),
                            static_cast<uint64_t>(RA.StartDelta - UnionBegin)),
            commonAlignment(AccB->getAlign(),
                            static_cast<uint64_t>(RB.StartDelta - UnionBegin)));
        return AbstractAccess(
            AccA->getBase(),
            AbstractValue::constant(static_cast<uint64_t>(UnionBegin)),
            AbstractValue::constant(static_cast<uint64_t>(UnionWidth)),
            OutAlign);
      }
      const bool AFirst = RA.StartDelta <= RB.StartDelta;
      const AbstractAccess &First = AFirst ? *AccA : *AccB;
      const AbstractAccess &Second = AFirst ? *AccB : *AccA;
      const uint64_t Dist =
          static_cast<uint64_t>(AFirst ? (RB.StartDelta - RA.StartDelta)
                                       : (RA.StartDelta - RB.StartDelta));
      Align OutAlign =
          std::max(First.getAlign(), commonAlignment(Second.getAlign(), Dist));
      return AbstractAccess(
          First.getBase(), First.getOffset(),
          AbstractValue::constant(static_cast<uint64_t>(UnionWidth)), OutAlign);
    }
  }

  // 2. Fallback to AbstractAccess::merge (e.g. expression-sized same-length
  // ranges or non-anchored constant SCEV address differences).
  if (auto Direct = AbstractAccess::merge(*AccA, *AccB, DL, SE, &Graph))
    return Direct;

  // 3. Symbolic-length + constant-length endpoint abutment ([Start, Start+Len)
  // + [Start+Len, Start+Len+ConstBytes) or [Start-ConstBytes, Start) +
  // [Start, Start+Len)).
  auto TryAbut = [&](const AbstractAccess &VarAcc,
                     const AbstractAccess &ConstAcc,
                     bool ConstAtEnd) -> std::optional<AbstractAccess> {
    if (!ConstAcc.getSize().isConstant())
      return std::nullopt;
    uint64_t ExtraBytes = ConstAcc.getSize().getConstant();
    if (ExtraBytes == 0)
      return VarAcc;
    unsigned IndexBits =
        DL->getIndexTypeSizeInBits(VarAcc.getBase()->getType());
    if (IndexBits > 64)
      return std::nullopt;

    // Build or retrieve the variable size expression and prove that
    // VarSize + ExtraBytes cannot wrap or truncate when lowered to IntptrTy!
    MAIRScalarExpr BaseSizeExpr;
    ConstantRange VarRange(IndexBits, /*full=*/true);
    if (VarAcc.hasSizeExpr()) {
      BaseSizeExpr = VarAcc.getSizeExpr();
      VarRange = BaseSizeExpr.computeConstantRange(DL);
    } else if (VarAcc.getSize().isSymbol() &&
               VarAcc.getSize().getSymbol()->getType()->isIntegerTy()) {
      const Value &Sym = *VarAcc.getSize().getSymbol();
      BaseSizeExpr = Graph.createValueExpr(Sym);
      const DominatorTree *DT = (SolverEnabled && Graph.hasLoopInfo())
                                    ? &Graph.getDominatorTree()
                                    : nullptr;
      AssumptionCache *QueryAC = SolverEnabled ? AC : nullptr;
      SimplifyQuery SQ(*DL, DT, QueryAC, SolverEnabled ? Ctx : nullptr);
      VarRange =
          computeConstantRangeIncludingKnownBits(&Sym, /*ForSigned=*/false, SQ);
      if (LVI && Ctx && Budget.canQueryLVI() &&
          canQueryLVIAt(Graph, Sym, *Ctx)) {
        ++Budget.LVIQueriesUsed;
        ConstantRange LVIRange = LVI->getConstantRange(
            const_cast<Value *>(&Sym), const_cast<Instruction *>(Ctx),
            /*UndefAllowed=*/false);
        if (!LVIRange.isEmptySet() && !LVIRange.isFullSet())
          VarRange = VarRange.intersectWith(LVIRange, ConstantRange::Unsigned);
      }
    } else {
      return std::nullopt;
    }

    Type *SizeTy = BaseSizeExpr.getType();
    if (!SizeTy || !SizeTy->isIntegerTy())
      return std::nullopt;
    unsigned ExprBits = SizeTy->getIntegerBitWidth();
    unsigned ScratchBits = std::max({ExprBits, IndexBits, 64u}) + 2;
    APInt MaxVar = VarRange.getUnsignedMax().zext(ScratchBits);
    if (SolverEnabled && SE) {
      if (const SCEV *SzS = getSCEVOf(BaseSizeExpr, *SE)) {
        APInt ScevMax = SE->getUnsignedRangeMax(SzS).zext(ScratchBits);
        if (ScevMax.ult(MaxVar))
          MaxVar = ScevMax;
      }
    }
    APInt ExtraAP(ScratchBits, ExtraBytes);
    APInt MaxMerged = MaxVar + ExtraAP;
    // Reject if VarSize could be interpreted as a negative GEP index (>= 2^63)
    // or if VarSize + ExtraBytes could exceed uptr (2^IndexBits - 1) and
    // truncate in CreateZExtOrTrunc(..., IntptrTy)!
    APInt MaxSignedIndex =
        APInt::getSignedMaxValue(IndexBits).zext(ScratchBits);
    APInt MaxUptr = APInt::getMaxValue(IndexBits).zext(ScratchBits);
    if (MaxVar.ugt(MaxSignedIndex) || MaxMerged.ugt(MaxUptr))
      return std::nullopt;

    unsigned MergedBits = std::max(ExprBits, MaxMerged.getActiveBits());
    if (MergedBits > IntegerType::MAX_INT_BITS)
      return std::nullopt;
    if (MergedBits > ExprBits) {
      SizeTy = IntegerType::get(SizeTy->getContext(), MergedBits);
      BaseSizeExpr = Graph.createUnaryExpr(MAIRScalarExpr::Kind::ZeroExtend,
                                           *SizeTy, BaseSizeExpr);
    }
    MAIRScalarExpr ExtraExpr =
        Graph.createConstantExpr(*SizeTy, APInt(MergedBits, ExtraBytes));
    MAIRScalarExpr MergedExpr = Graph.createBinaryExpr(
        MAIRScalarExpr::Kind::Add, *SizeTy, BaseSizeExpr, ExtraExpr);

    const AbstractAccess &Left = ConstAtEnd ? VarAcc : ConstAcc;
    Align OutAlign = Left.getAlign();
    if (!ConstAtEnd)
      OutAlign =
          std::max(OutAlign, commonAlignment(VarAcc.getAlign(), ExtraBytes));
    AbstractAccess Out(Left.getBase(), Left.getOffset(), AbstractValue(),
                       OutAlign);
    Out.setSizeExpr(MergedExpr);
    return Out;
  };

  if (Rel == RangeRelation::LeftAbutsRight) {
    if (auto M = TryAbut(*AccA, *AccB, /*ConstAtEnd=*/true))
      return M;
    return TryAbut(*AccB, *AccA, /*ConstAtEnd=*/false);
  }
  if (Rel == RangeRelation::RightAbutsLeft) {
    if (auto M = TryAbut(*AccB, *AccA, /*ConstAtEnd=*/true))
      return M;
    return TryAbut(*AccA, *AccB, /*ConstAtEnd=*/false);
  }
  return std::nullopt;
}

} // namespace mair
