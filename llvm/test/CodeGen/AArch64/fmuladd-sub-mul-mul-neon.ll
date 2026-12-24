; RUN: llc -mtriple=aarch64-unknown-linux-gnu < %s | FileCheck %s

; Verify that `fmul(a, b)` + `fmuladd(-c, d, a * b)` (emitted by Clang for
; `a * b - c * d` under -ffp-contract=on) lowers on AArch64 NEON directly to
; `fmul.4s` + `fmls.4s` with zero `movi` / `-0.0` materialization.
define <4 x float> @sub_mul_mul_v4f32(<4 x float> %a, <4 x float> %b, <4 x float> %c, <4 x float> %d) {
; CHECK-LABEL: sub_mul_mul_v4f32:
; CHECK-NOT:   movi
; CHECK-NOT:   fneg
; CHECK:       fmul v0.4s, v0.4s, v1.4s
; CHECK-NEXT:  fmls v0.4s, v{{[23]}}.4s, v{{[23]}}.4s
; CHECK-NEXT:  ret
entry:
  %ab = fmul <4 x float> %a, %b
  %negc = fneg <4 x float> %c
  %res = call <4 x float> @llvm.fmuladd.v4f32(<4 x float> %negc, <4 x float> %d, <4 x float> %ab)
  ret <4 x float> %res
}

declare <4 x float> @llvm.fmuladd.v4f32(<4 x float>, <4 x float>, <4 x float>)
