; RUN: opt -S -passes=loop-vectorize -force-vector-width=4 -force-vector-interleave=1 < %s | FileCheck %s

target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"

declare void @may_write()

; Positive 1: Strided store to `pos[4*i + 0..2]` followed by runtime-checked
; disjoint write to `quats[i]` and reload of `pos[4*i + 0..2]` forwards the
; stored values directly inside the vector loop, eliminating the redundant
; reloads while keeping the scalar fallback loop intact.
define void @forward_across_checked_write(ptr %pos, ptr %quats, ptr %out, i64 %n) {
; CHECK-LABEL: define void @forward_across_checked_write(
; CHECK:       vector.memcheck:
; CHECK:       vector.body:
; CHECK:         %[[P0:.*]] = getelementptr inbounds float, ptr %pos
; CHECK:         %[[OLD:.*]] = load float, ptr %[[P0]]
; CHECK:         store float {{.*}}, ptr %[[P0]]
; CHECK:         store float {{.*}}, ptr %{{.*}}
; CHECK-NOT:     load float, ptr %[[P0]]
; CHECK:         store float {{.*}}, ptr %{{.*}}
; CHECK:       scalar.ph:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %idx4 = shl nuw nsw i64 %i, 2
  %p0 = getelementptr inbounds float, ptr %pos, i64 %idx4
  %old = load float, ptr %p0, align 4
  %upd = fadd float %old, 1.000000e+00
  store float %upd, ptr %p0, align 4
  %qp = getelementptr inbounds float, ptr %quats, i64 %i
  store float 2.000000e+00, ptr %qp, align 4
  %reload = load float, ptr %p0, align 4
  %op = getelementptr inbounds float, ptr %out, i64 %i
  %res = fmul float %reload, 3.000000e+00
  store float %res, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Positive 2: Same underlying array with strided disjoint fields (`4*i + 0` vs
; `4*i + 1`) proves modular disjointness and forwards `4*i + 0` across the
; intervening store to `4*i + 1`.
define void @forward_same_array_disjoint_fields(ptr noalias %arr, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @forward_same_array_disjoint_fields(
; CHECK:       vector.body:
; CHECK-NOT:     load float, ptr %{{.*}}
; CHECK:         store <4 x float>
; CHECK:       middle.block:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %idx4 = shl nuw nsw i64 %i, 2
  %p0 = getelementptr inbounds float, ptr %arr, i64 %idx4
  %idx1 = or disjoint i64 %idx4, 1
  %p1 = getelementptr inbounds float, ptr %arr, i64 %idx1
  %v0 = uitofp i64 %i to float
  store float %v0, ptr %p0, align 4
  store float 5.000000e+00, ptr %p1, align 4
  %r0 = load float, ptr %p0, align 4
  %op = getelementptr inbounds float, ptr %out, i64 %i
  store float %r0, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Positive 3: Forwarding a loop-invariant stored scalar value across a checked write.
define void @forward_uniform_stored_val(ptr %a, ptr %b, ptr %out, float %val, i64 %n) {
; CHECK-LABEL: define void @forward_uniform_stored_val(
; CHECK:       vector.body:
; CHECK-NOT:     load <4 x float>
; CHECK:         store <4 x float>
; CHECK:         store <4 x float>
; CHECK:         store <4 x float>
; CHECK:       middle.block:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %ap = getelementptr inbounds float, ptr %a, i64 %i
  %bp = getelementptr inbounds float, ptr %b, i64 %i
  %op = getelementptr inbounds float, ptr %out, i64 %i
  store float %val, ptr %ap, align 4
  store float 7.000000e+00, ptr %bp, align 4
  %r = load float, ptr %ap, align 4
  store float %r, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Negative 1: Intervening overlapping store to the same array (`a[i]` then
; `a[i]` overwritten with different value before reload) MUST NOT forward the
; stale value (1.0) — the reload must either keep the load or see 9.0.
define void @neg_overwrite_same_element(ptr noalias %a, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @neg_overwrite_same_element(
; CHECK:       vector.body:
; CHECK:         store <4 x float> splat (float 1.000000e+00), ptr %{{.*}}
; CHECK:         store <4 x float> splat (float 9.000000e+00), ptr %{{.*}}
; CHECK-NOT:     store <4 x float> splat (float 1.000000e+00)
; CHECK:         %[[LOAD:.*]] = load <4 x float>, ptr %{{.*}}
; CHECK:         store <4 x float> %[[LOAD]], ptr %{{.*}}
; CHECK:       middle.block:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %ap = getelementptr inbounds float, ptr %a, i64 %i
  %op = getelementptr inbounds float, ptr %out, i64 %i
  store float 1.000000e+00, ptr %ap, align 4
  store float 9.000000e+00, ptr %ap, align 4
  %r = load float, ptr %ap, align 4
  store float %r, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Negative 2: Type mismatch between stored value (`i32`) and loaded value
; (`float`) MUST NOT forward.
define void @neg_type_mismatch(ptr noalias %a, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @neg_type_mismatch(
; CHECK:       vector.body:
; CHECK:         store <4 x i32>
; CHECK:         load <4 x float>
; CHECK:         store <4 x float>
; CHECK:       middle.block:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %ap = getelementptr inbounds i32, ptr %a, i64 %i
  %op = getelementptr inbounds float, ptr %out, i64 %i
  %vi = trunc i64 %i to i32
  store i32 %vi, ptr %ap, align 4
  %r = load float, ptr %ap, align 4
  store float %r, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Negative 3: Partial overlap in same array (`arr[4*i + 0]` i64 store followed
; by `arr[4*i + 1]` i32 store overlaps bytes 4..7) MUST NOT forward!
define void @neg_partial_overlap_same_array(ptr noalias %arr, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @neg_partial_overlap_same_array(
; CHECK:         store i64
; CHECK:         store i32 42
; CHECK:         %r = load i64, ptr %p0
; CHECK:         store i64 %r
; CHECK:       exit:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %idx4 = shl nuw nsw i64 %i, 2
  %p0 = getelementptr inbounds i32, ptr %arr, i64 %idx4
  %idx1 = or disjoint i64 %idx4, 1
  %p1 = getelementptr inbounds i32, ptr %arr, i64 %idx1
  store i64 %i, ptr %p0, align 8
  store i32 42, ptr %p1, align 4
  %r = load i64, ptr %p0, align 8
  %op = getelementptr inbounds i64, ptr %out, i64 %i
  store i64 %r, ptr %op, align 8
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}

; Negative 4: Non-power-of-2 stride (12 bytes = 3 floats) where 2^64 == 4 (mod 12),
; so Diff = +4 (positive) and Diff - 2^64 == 0 (mod 12) (negative) disagree on
; disjointness; MUST conservatively NOT forward across the second store.
define void @neg_non_pow2_stride_mod_ambiguity(ptr noalias %arr, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @neg_non_pow2_stride_mod_ambiguity(
; CHECK:       vector.body:
; CHECK:         load float, ptr %{{.*}}
; CHECK:       middle.block:
;
entry:
  %cmp0 = icmp sgt i64 %n, 0
  br i1 %cmp0, label %loop, label %exit

loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %idx3 = mul nuw nsw i64 %i, 3
  %p0 = getelementptr float, ptr %arr, i64 %idx3
  %idx1 = add nuw nsw i64 %idx3, 1
  %p1 = getelementptr float, ptr %arr, i64 %idx1
  %v0 = uitofp i64 %i to float
  store float %v0, ptr %p0, align 4
  store float 5.000000e+00, ptr %p1, align 4
  %r0 = load float, ptr %p0, align 4
  %op = getelementptr inbounds float, ptr %out, i64 %i
  store float %r0, ptr %op, align 4
  %inc = add nuw nsw i64 %i, 1
  %cond = icmp eq i64 %inc, %n
  br i1 %cond, label %exit, label %loop

exit:
  ret void
}
