; RUN: opt -passes='simplifycfg<sink-common-insts>' -S < %s | FileCheck %s

; Fold two-arm diamonds whose single-predecessor arms both branch to a common
; successor (including multi-predecessor loop latches) and store to the exact
; same pointers in the same order into branchless selects + stores.

; CHECK-LABEL: define void @diamond_two_stores_multi_pred(
; CHECK:       both_hit:
; CHECK-NEXT:    [[CMP:%.*]] = fcmp olt float %d0, %d1
; CHECK-NEXT:    [[SEL1:%.*]] = select i1 [[CMP]], i32 %c1, i32 %c0
; CHECK-NEXT:    store i32 [[SEL1]], ptr %p0, align 4
; CHECK-NEXT:    [[SEL2:%.*]] = select i1 [[CMP]], i32 %c0, i32 %c1
; CHECK-NEXT:    store i32 [[SEL2]], ptr %p1, align 4
; CHECK-NEXT:    br label %latch
define void @diamond_two_stores_multi_pred(i1 %both, float %d0, float %d1, ptr %p0, ptr %p1, i32 %c0, i32 %c1) {
entry:
  br i1 %both, label %both_hit, label %other

other:
  store i32 0, ptr %p0, align 4
  br label %latch

both_hit:
  %cmp = fcmp olt float %d0, %d1
  br i1 %cmp, label %t_arm, label %f_arm

t_arm:
  store i32 %c1, ptr %p0, align 4
  store i32 %c0, ptr %p1, align 4
  br label %latch

f_arm:
  store i32 %c0, ptr %p0, align 4
  store i32 %c1, ptr %p1, align 4
  br label %latch

latch:
  ret void
}

; Preserve the minimum alignment when combining stores from the two arms.
; CHECK-LABEL: define void @diamond_store_min_align(
; CHECK:       check:
; CHECK-NEXT:    [[SEL:%.*]] = select i1 %c, i32 %a, i32 %b
; CHECK-NEXT:    store i32 [[SEL]], ptr %p, align 2
; CHECK-NEXT:    br label %join
define void @diamond_store_min_align(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p, align 4
  br label %join

check:
  br i1 %c, label %t, label %f

t:
  store i32 %a, ptr %p, align 8
  br label %join

f:
  store i32 %b, ptr %p, align 2
  br label %join

join:
  ret void
}

; Negative test: do not fold when the arms store to different pointers.
; CHECK-LABEL: define void @no_fold_different_ptrs(
; CHECK:       br i1 %c, label %t, label %f
define void @no_fold_different_ptrs(i1 %both, i1 %c, ptr %p0, ptr %p1, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p0, align 4
  br label %latch

check:
  br i1 %c, label %t, label %f

t:
  store i32 %a, ptr %p0, align 4
  br label %latch

f:
  store i32 %b, ptr %p1, align 4
  br label %latch

latch:
  ret void
}

; Negative test: do not fold volatile stores.
; CHECK-LABEL: define void @no_fold_volatile(
; CHECK:       br i1 %c, label %t, label %f
define void @no_fold_volatile(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p, align 4
  br label %latch

check:
  br i1 %c, label %t, label %f

t:
  store volatile i32 %a, ptr %p, align 4
  br label %latch

f:
  store volatile i32 %b, ptr %p, align 4
  br label %latch

latch:
  ret void
}

; Negative test: do not fold atomic stores.
; CHECK-LABEL: define void @no_fold_atomic(
; CHECK:       br i1 %c, label %t, label %f
define void @no_fold_atomic(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p, align 4
  br label %latch

check:
  br i1 %c, label %t, label %f

t:
  store atomic i32 %a, ptr %p release, align 4
  br label %latch

f:
  store atomic i32 %b, ptr %p release, align 4
  br label %latch

latch:
  ret void
}

; Join block with PHIs (including FP PHI FMF propagation).
; CHECK-LABEL: define float @diamond_stores_with_phis(
; CHECK:       check:
; CHECK-NEXT:    [[SEL_S:%.*]] = select i1 %c, i32 %a, i32 %b
; CHECK-NEXT:    store i32 [[SEL_S]], ptr %p, align 4
; CHECK-NEXT:    [[SEL_P:%.*]] = select nnan i1 %c, float %x, float %y
; CHECK-NEXT:    br label %join
; CHECK:       join:
; CHECK-NEXT:    [[PHI:%.*]] = phi nnan float [ 0.000000e+00, %other ], [ [[SEL_P]], %check ]
; CHECK-NEXT:    ret float [[PHI]]
define float @diamond_stores_with_phis(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b, float %x, float %y) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p, align 4
  br label %join

check:
  br i1 %c, label %t, label %f

t:
  store i32 %a, ptr %p, align 4
  br label %join

f:
  store i32 %b, ptr %p, align 4
  br label %join

join:
  %r = phi nnan float [ 0.0, %other ], [ %x, %t ], [ %y, %f ]
  ret float %r
}

; Preserve identical !llvm.loop metadata when folding two latches of a loop.
; CHECK-LABEL: define void @diamond_preserve_loop_md(
; CHECK:       body:
; CHECK-NEXT:    [[SEL:%.*]] = select i1 %c, i32 %a, i32 %b
; CHECK-NEXT:    store i32 [[SEL]], ptr %p, align 4
; CHECK-NEXT:    br label %header, !llvm.loop [[LOOP_MD:![0-9]+]]
define void @diamond_preserve_loop_md(i1 %cond, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br label %header

header:
  br i1 %cond, label %body, label %exit

body:
  br i1 %c, label %t, label %f

t:
  store i32 %a, ptr %p, align 4
  br label %header, !llvm.loop !0

f:
  store i32 %b, ptr %p, align 4
  br label %header, !llvm.loop !0

exit:
  ret void
}

declare void @side_effect()

; Negative test: do not fold when branch weights indicate a predictable branch.
; CHECK-LABEL: define void @no_fold_predictable_branch(
; CHECK:       br i1 %c, label %t, label %f, !prof
define void @no_fold_predictable_branch(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  call void @side_effect()
  br label %latch

check:
  br i1 %c, label %t, label %f, !prof !1

t:
  store i32 %a, ptr %p, align 4
  br label %latch

f:
  store i32 %b, ptr %p, align 4
  br label %latch

latch:
  ret void
}

; Fold predictable-weighted branch when explicitly marked !unpredictable, and
; propagate !prof metadata onto the replacement select.
; CHECK-LABEL: define void @fold_unpredictable_md(
; CHECK:       check:
; CHECK-NEXT:    [[SEL:%.*]] = select i1 %c, i32 %a, i32 %b, !prof {{![0-9]+}}
; CHECK-NEXT:    store i32 [[SEL]], ptr %p, align 4
; CHECK-NEXT:    br label %latch
define void @fold_unpredictable_md(i1 %both, i1 %c, ptr %p, i32 %a, i32 %b) {
entry:
  br i1 %both, label %check, label %other

other:
  call void @side_effect()
  br label %latch

check:
  br i1 %c, label %t, label %f, !prof !1, !unpredictable !2

t:
  store i32 %a, ptr %p, align 4
  br label %latch

f:
  store i32 %b, ptr %p, align 4
  br label %latch

latch:
  ret void
}

; Negative test: do not fold stores of mismatched value types.
; CHECK-LABEL: define void @no_fold_mismatched_types(
; CHECK:       br i1 %c, label %t, label %f
define void @no_fold_mismatched_types(i1 %both, i1 %c, ptr %p, i32 %a, float %b) {
entry:
  br i1 %both, label %check, label %other

other:
  store i32 0, ptr %p, align 4
  br label %latch

check:
  br i1 %c, label %t, label %f

t:
  store i32 %a, ptr %p, align 4
  br label %latch

f:
  store float %b, ptr %p, align 4
  br label %latch

latch:
  ret void
}

!0 = distinct !{!0, !{!"llvm.loop.mustprogress"}}
!1 = !{!"branch_weights", i32 999, i32 1}
!2 = !{}
