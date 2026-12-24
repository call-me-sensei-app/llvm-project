//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_DEADSTOREELIMINATION_H
#define LLVM_TRANSFORMS_SCALAR_DEADSTOREELIMINATION_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class AAResults;
class DominatorTree;
class Function;
class MemorySSA;

class DSEPass : public OptionalPassInfoMixin<DSEPass> {
public:
  LLVM_ABI PreservedAnalyses run(Function &F, FunctionAnalysisManager &FAM);
};

/// Quick pre-check for whether \p F has any conditional branch with a
/// single-predecessor successor and a candidate store to a local alloca.
LLVM_ABI bool hasColdAllocaStoreSinkCandidate(const Function &F);

/// Sink simple stores to local allocas across conditional branches into a
/// single-predecessor successor when the alloca is only read/escaped under
/// that successor and provably dead along the other successor.
LLVM_ABI bool sinkColdAllocaStores(Function &F, AAResults &AA, MemorySSA *MSSA,
                                   DominatorTree &DT);

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_DEADSTOREELIMINATION_H
