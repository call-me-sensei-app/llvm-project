# REQUIRES: x86
# Regression test: ELF executables >= 64 KiB use Writer::writeOutputStreaming()
# after ctx.symtab->releaseLookupMaps() has freed sharded symbol lookup maps.
# Ensure writeOutputStreaming() uses cachedEntrySym so _start is preserved
# without "cannot find entry symbol _start" warnings or e_entry == 0x0.

# RUN: llvm-mc -filetype=obj -triple=x86_64-unknown-linux %s -o %t.o
# RUN: ld.lld --fatal-warnings %t.o -o %t.out
# RUN: llvm-readobj --file-headers %t.out | FileCheck %s

# CHECK-NOT: Entry: 0x0{{$}}
# CHECK: Entry: 0x{{[1-9A-Fa-f][0-9A-Fa-f]*}}

.text
.globl _start
_start:
  ret

.data
.globl pad
pad:
  .space 80000
