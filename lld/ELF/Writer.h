//===- Writer.h -------------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_ELF_WRITER_H
#define LLD_ELF_WRITER_H

#include "Config.h"
#include "lld/Common/MmapBuffer.h"

namespace lld::elf {
class InputSection;
class OutputSection;
template <class ELFT> void writeResult(Ctx &ctx);

void addReservedSymbols(Ctx &ctx);
bool includeInSymtab(Ctx &, const Symbol &);
unsigned getSectionRank(Ctx &, OutputSection &osec);

struct OutputBufferState {
  const uint8_t *buf;
  uint64_t fileOff;
  size_t size;
};
OutputBufferState swapThreadLocalOutputBuffer(OutputBufferState next);
struct ScopedOutputBuffer {
  OutputBufferState prev;
  ScopedOutputBuffer(const uint8_t *buf, uint64_t fileOff, size_t size)
      : prev(swapThreadLocalOutputBuffer({buf, fileOff, size})) {}
  ~ScopedOutputBuffer() { swapThreadLocalOutputBuffer(prev); }
};

struct StreamedTextCache {
  const InputFile *file = nullptr;
  lld::MmapRegion buf;
};

template <class ELFT>
void writeOutputSectionRange(Ctx &ctx, OutputSection &osec, uint8_t *buf,
                             uint64_t runStart, uint64_t runEnd,
                             llvm::ArrayRef<InputSection *> sections,
                             size_t begin, size_t end,
                             StreamedTextCache *textCache = nullptr);

} // namespace lld::elf

#endif
