//===- LinkerOptimizationHints.h ------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_MACHO_LINKER_OPTIMIZATION_HINTS_H
#define LLD_MACHO_LINKER_OPTIMIZATION_HINTS_H

#include "InputFiles.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

namespace lld::macho {
struct ResolvedLOH {
  const ConcatInputSection *isec;
  uint32_t off[3];
  uint8_t kind;
};

void applyOptimizationHints(uint8_t *outBuf, const ObjFile &obj);
void collectOptimizationHints(const ObjFile &obj,
                              llvm::SmallVectorImpl<ResolvedLOH> &out);
void applyResolvedOptimizationHints(uint8_t *secBuf,
                                    const ConcatInputSection *isec,
                                    llvm::ArrayRef<ResolvedLOH> hints);
void applyResolvedOptimizationHintsChunk(uint8_t *chunkBuf, uint64_t chunkStart,
                                         llvm::ArrayRef<ResolvedLOH> hints);
} // namespace lld::macho
#endif
