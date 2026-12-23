; RUN: llc -mtriple=arm64-apple-darwin %s -o - | FileCheck %s
; RUN: llc -mtriple=arm64-apple-darwin -global-isel %s -o - | FileCheck %s

; Apple Clang emits "probe-stack"="__chkstk_darwin" on arm64 Darwin ThinLTO
; bitcode. Verify AArch64 lowers it cleanly via inline stack probing instead of
; aborting with "Unsupported stack probing method".

declare void @use(ptr)

define void @large_fixed_frame() "probe-stack"="__chkstk_darwin" {
; CHECK-LABEL: _large_fixed_frame:
; CHECK: sub sp, sp, #1, lsl #12
; CHECK: ldr xzr, [sp]
entry:
  %buf = alloca [8192 x i8], align 16
  call void @use(ptr %buf)
  ret void
}

define void @dynamic_frame(i64 %n) "probe-stack"="__chkstk_darwin" {
; CHECK-LABEL: _dynamic_frame:
; CHECK: ldr xzr, [
entry:
  %buf = alloca i8, i64 %n, align 16
  call void @use(ptr %buf)
  ret void
}
