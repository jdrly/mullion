#include "fold_sign_guards.hpp"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/KnownBits.h"

namespace llvm::air {
using namespace PatternMatch;

static bool
ComparesWithZero(Value *Condition, FCmpInst::Predicate Wanted, Value *&X) {
  FCmpInst::Predicate Pred;
  return match(Condition, m_FCmp(Pred, m_Value(X), m_AnyZeroFP())) && Pred == Wanted;
}

// whether `S` is the float of an integer that is only 1, 0 or -1, as InstCombine leaves it. `Negative` is where it is
// -1 (null: nowhere), and `X` a value that is 0 only where `S` is too (null: none)
static bool
MatchSign(Value *S, const DataLayout &Layout, Value *&X, Value *&Negative) {
  auto Call = dyn_cast<CallInst>(S);
  auto Callee = Call ? Call->getCalledFunction() : nullptr;
  if (!Callee || !Callee->getName().startswith("air.convert.f.") || !Callee->getName().contains(".s."))
    return false;
  auto Integer = Call->getArgOperand(0);
  Value *Positive, *Other;
  Negative = nullptr;
  if (computeKnownBits(Integer, Layout).getMaxValue().ule(1)) {
    if (!match(Integer, m_ZExt(m_Value(Positive))) || !ComparesWithZero(Positive, FCmpInst::FCMP_OGT, X))
      X = nullptr;
    return true;
  }
  return match(Integer, m_c_Add(m_ZExt(m_Value(Positive)), m_SExt(m_Value(Negative)))) &&
         ComparesWithZero(Positive, FCmpInst::FCMP_OGT, X) && ComparesWithZero(Negative, FCmpInst::FCMP_OLT, Other) &&
         X == Other;
}

PreservedAnalyses
FoldSignGuardsPass::run(Function &F, FunctionAnalysisManager &AM) {
  bool Changed = false;
  auto &Layout = F.getParent()->getDataLayout();
  for (auto &BB : F)
    for (auto &I : BB) {
      FCmpInst::Predicate Pred;
      Value *Guarded, *NonZero, *Zero, *X, *Negative;
      if (!match(&I, m_Select(m_FCmp(Pred, m_Value(Guarded), m_AnyZeroFP()), m_Value(NonZero), m_Value(Zero))))
        continue;
      if (Pred == FCmpInst::FCMP_OEQ)
        std::swap(NonZero, Zero);
      else if (Pred != FCmpInst::FCMP_UNE)
        continue;
      Value *Folded = nullptr;
      const APFloat *C;
      // 1 and -1 times a constant are the constant and its negative, but for a denormal, which the GPU's multiplication
      // flushes
      if (match(Zero, m_APFloat(C)) && !C->isDenormal() && MatchSign(Guarded, Layout, X, Negative) &&
          match(NonZero, m_c_FMul(m_Specific(Guarded), m_Specific(Zero))))
        Folded = Negative ? IRBuilder<>(&I).CreateSelect(Negative, ConstantFP::get(I.getType(), -*C), Zero) : Zero;
      else if (match(Zero, m_PosZeroFP()) && MatchSign(NonZero, Layout, X, Negative) && X == Guarded)
        Folded = NonZero;
      if (!Folded)
        continue;
      I.replaceAllUsesWith(Folded);
      Changed = true;
    }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
