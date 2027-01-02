#pragma once
#include "llvm/IR/PassManager.h"

// HLSL's sign(x) is an integer, (x > 0) - (x < 0), converted to a float, and LLVM knows nothing about AIR's conversion.
// so what a shader puts around it stays: `sign(x) != 0 ? sign(x) * c : c` keeps a divisor or the base of a power away
// from 0, and is c, or -c where x < 0; `x == 0 ? 0 : sign(x)` is sign(x). this pass makes them that, bit for bit
namespace llvm::air {
class FoldSignGuardsPass : public PassInfoMixin<FoldSignGuardsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
