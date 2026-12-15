//===- TULocalDevirt.h - Devirtualize calls on module-local types -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass devirtualizes virtual calls on type identifiers that are local to
// the module (distinct metadata nodes, which frontends use for types that are
// not visible outside of the translation unit). The set of virtual tables
// compatible with such a type identifier is fully known within the module, so
// the possible callees of such calls are known without whole program
// visibility. See TULocalDevirt.cpp for details.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_IPO_TULOCALDEVIRT_H
#define LLVM_TRANSFORMS_IPO_TULOCALDEVIRT_H

#include "llvm/IR/PassManager.h"
#include "llvm/Support/Compiler.h"

namespace llvm {

class Module;

class TULocalDevirtPass : public OptionalPassInfoMixin<TULocalDevirtPass> {
public:
  LLVM_ABI PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);
};

} // namespace llvm

#endif // LLVM_TRANSFORMS_IPO_TULOCALDEVIRT_H
