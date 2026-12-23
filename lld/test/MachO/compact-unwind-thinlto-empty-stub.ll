; REQUIRES: aarch64
; Regression test: ThinLTO emits an empty regular-LTO `lto.o` with a 0-byte
; `__text` section containing `ltmp0` at the same VA as the first real function.
; Verify `__unwind_info` does not emit a duplicate zero-encoding entry at that
; VA or collapse the sentinel end boundary to the function start.

; RUN: opt -module-summary %s -o %t.o
; RUN: %lld -arch arm64 -platform_version macos 13.0 13.0 -lSystem -lc++ %t.o -o %t
; RUN: llvm-objdump --macho --unwind-info %t | FileCheck %s

; CHECK: Top level indices: (count = 2)
; CHECK: Second level indices:
; CHECK: [0]: function offset=[[OFF:0x[0-9a-f]+]], encoding[0]=0x{{[1-9a-f]}}
; CHECK-NOT: [1]: function offset=[[OFF]], encoding[1]=0x00000000

target datalayout = "e-m:o-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-n32:64-S128-Fn32"
target triple = "arm64-apple-macosx13.0.0"

declare i32 @__gxx_personality_v0(...)
declare void @ext_throw()

define i32 @main() personality ptr @__gxx_personality_v0 {
entry:
  invoke void @ext_throw() to label %ok unwind label %lpad
ok:
  ret i32 0
lpad:
  %lp = landingpad { ptr, i32 }
          catch ptr null
  ret i32 0
}
