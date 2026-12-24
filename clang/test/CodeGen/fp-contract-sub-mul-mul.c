// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -ffp-contract=on -emit-llvm -o - %s | FileCheck %s --check-prefix=ON
// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -ffp-contract=off -emit-llvm -o - %s | FileCheck %s --check-prefix=OFF
// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -ffp-contract=on -ffp-exception-behavior=strict -emit-llvm -o - %s | FileCheck %s --check-prefix=STRICT

typedef float v4f __attribute__((vector_size(16)));

// Positive 1: `a * b - c * d` under -ffp-contract=on fuses the subtracted RHS
// (`fmuladd(-c, d, a * b)`) so the addend `a * b` stays positive (no negated
// fmul).
// ON-LABEL: define {{.*}}float @sub_mul_mul(
// ON: %[[AB:.*]] = fmul float %{{.*}}, %{{.*}}
// ON: %[[NEGC:.*]] = fneg float %{{.*}}
// ON: %[[RES:.*]] = call float @llvm.fmuladd.f32(float %[[NEGC]], float %{{.*}}, float %[[AB]])
// ON: ret float %[[RES]]
//
// OFF-LABEL: define {{.*}}float @sub_mul_mul(
// OFF-NOT: @llvm.fmuladd
// OFF: fsub float
//
// STRICT-LABEL: define {{.*}}float @sub_mul_mul(
// STRICT: %[[SAB:.*]] = call float @llvm.experimental.constrained.fmul.f32(float %{{.*}}, float %{{.*}}, metadata !"round.tonearest", metadata !"fpexcept.strict")
// STRICT: %[[SNEGC:.*]] = fneg float %{{.*}}
// STRICT: %[[SRES:.*]] = call float @llvm.experimental.constrained.fmuladd.f32(float %[[SNEGC]], float %{{.*}}, float %[[SAB]], metadata !"round.tonearest", metadata !"fpexcept.strict")
// STRICT: ret float %[[SRES]]
float sub_mul_mul(float a, float b, float c, float d) {
  return a * b - c * d;
}

// Positive 2: Vector `a * b - c * d` (e.g. 3D cross product) emits fmul +
// fmuladd(-c, d, a * b) so AArch64 NEON lowers directly to fmul + fmls without
// materializing `-0.0`.
// ON-LABEL: define {{.*}}<4 x float> @sub_mul_mul_vec4(
// ON: %[[AB:.*]] = fmul <4 x float> %{{.*}}, %{{.*}}
// ON: %[[NEGC:.*]] = fneg <4 x float> %{{.*}}
// ON: %[[RES:.*]] = call <4 x float> @llvm.fmuladd.v4f32(<4 x float> %[[NEGC]], <4 x float> %{{.*}}, <4 x float> %[[AB]])
// ON: ret <4 x float> %[[RES]]
v4f sub_mul_mul_vec4(v4f a, v4f b, v4f c, v4f d) {
  return a * b - c * d;
}

// Positive 3: `a * b - (-(c * d))` cancels negation on RHS and keeps addend positive.
// ON-LABEL: define {{.*}}float @sub_mul_neg_mul(
// ON: %[[AB:.*]] = fmul float %{{.*}}, %{{.*}}
// ON-NOT: fneg
// ON: %[[RES:.*]] = call float @llvm.fmuladd.f32(float %{{.*}}, float %{{.*}}, float %[[AB]])
// ON: ret float %[[RES]]
float sub_mul_neg_mul(float a, float b, float c, float d) {
  return a * b - (-(c * d));
}

// Negative 1: When RHS mul has another use in the same expression (`*out = c * d`),
// RHS cannot be erased/fused so it falls back to fusing LHS instead.
// ON-LABEL: define {{.*}}float @rhs_multi_use(
// ON: %[[CD:.*]] = fmul float %{{.*}}, %{{.*}}
// ON: store float %[[CD]], ptr %{{.*}}
// ON: %[[NEGCD:.*]] = fneg float %[[CD]]
// ON: call float @llvm.fmuladd.f32(float %{{.*}}, float %{{.*}}, float %[[NEGCD]])
float rhs_multi_use(float a, float b, float c, float d, float *out) {
  return a * b - (*out = c * d);
}

// Negative 2: When LHS itself is negated (`-(a * b) - c * d`), keep existing
// LHS contraction so `fneg` on LHS is folded.
// ON-LABEL: define {{.*}}float @lhs_negated(
// ON: %[[CD:.*]] = fmul float %{{.*}}, %{{.*}}
// ON: %[[NEGA:.*]] = fneg float %{{.*}}
// ON: %[[NEGCD:.*]] = fneg float %[[CD]]
// ON: call float @llvm.fmuladd.f32(float %[[NEGA]], float %{{.*}}, float %[[NEGCD]])
float lhs_negated(float a, float b, float c, float d) {
  return -(a * b) - c * d;
}

// Negative 3: Explicit `#pragma STDC FP_CONTRACT OFF` disables contraction.
// ON-LABEL: define {{.*}}float @pragma_off(
// ON-NOT: @llvm.fmuladd
// ON: fsub float
float pragma_off(float a, float b, float c, float d) {
#pragma STDC FP_CONTRACT OFF
  return a * b - c * d;
}
