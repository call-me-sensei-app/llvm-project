; RUN: opt -passes=loop-vectorize -mtriple=arm64-apple-macosx -mcpu=apple-m1 -S %s | FileCheck %s
; RUN: opt -passes=loop-vectorize -mtriple=arm64-apple-macosx -mcpu=apple-m1 -max-interleave-group-factor=4 -force-vector-width=4 -S %s | FileCheck %s --check-prefix=MAX4
; RUN: opt -passes=loop-vectorize -mtriple=aarch64-unknown-linux-gnu -mattr=+sve -aarch64-sve-vector-bits-min=256 -S %s | FileCheck %s --check-prefix=SVEFIXED
; RUN: opt -passes=loop-vectorize -mtriple=aarch64-unknown-linux-gnu -force-vector-width=4 -S %s | FileCheck %s --check-prefix=NONEON
; RUN: opt -passes=loop-vectorize -mtriple=aarch64-unknown-linux-gnu -mattr=+sve,+sme -enable-fixedwidth-autovec-in-streaming-mode -force-vector-width=4 -S %s | FileCheck %s --check-prefix=SME

; SVEFIXED-NOT: trn.lo01
; SVEFIXED-NOT: trn.row0

; Positive: Stride-16 full float store (4x4 matrix) lowers to 4 independent
; 4x4 transposes and 16 aligned <4 x float> stores (preserving row align 16
; and exact byte offsets for all 4 chunks x 4 lanes) instead of 64 scalar
; stores or a giant <64 x float> shuffle.
define void @stride16_mat4_store(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride16_mat4_store(
; CHECK:       vector.body:
; CHECK-NOT:     store <64 x float>
; CHECK:         %trn.lo01 = shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 4, i32 1, i32 5>
; CHECK-NEXT:    %trn.hi01 = shufflevector <4 x float> {{.*}}, <4 x i32> <i32 2, i32 6, i32 3, i32 7>
; CHECK-NEXT:    %trn.lo23 = shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 4, i32 1, i32 5>
; CHECK-NEXT:    %trn.hi23 = shufflevector <4 x float> {{.*}}, <4 x i32> <i32 2, i32 6, i32 3, i32 7>
; CHECK-NEXT:    %trn.row0 = shufflevector <4 x float> %trn.lo01, <4 x float> %trn.lo23, <4 x i32> <i32 0, i32 1, i32 4, i32 5>
; CHECK-NEXT:    %trn.row1 = shufflevector <4 x float> %trn.lo01, <4 x float> %trn.lo23, <4 x i32> <i32 2, i32 3, i32 6, i32 7>
; CHECK-NEXT:    %trn.row2 = shufflevector <4 x float> %trn.hi01, <4 x float> %trn.hi23, <4 x i32> <i32 0, i32 1, i32 4, i32 5>
; CHECK-NEXT:    %trn.row3 = shufflevector <4 x float> %trn.hi01, <4 x float> %trn.hi23, <4 x i32> <i32 2, i32 3, i32 6, i32 7>
; CHECK-NEXT:    store <4 x float> %trn.row0, ptr [[BASE:%[^,]+]], align 16
; CHECK-NEXT:    [[P64:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 64
; CHECK-NEXT:    store <4 x float> %trn.row1, ptr [[P64]], align 16
; CHECK-NEXT:    [[P128:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 128
; CHECK-NEXT:    store <4 x float> %trn.row2, ptr [[P128]], align 16
; CHECK-NEXT:    [[P192:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 192
; CHECK-NEXT:    store <4 x float> %trn.row3, ptr [[P192]], align 16
; CHECK:         [[P16:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 16
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P16]], align 16
; CHECK-NEXT:    [[P80:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 80
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P80]], align 16
; CHECK-NEXT:    [[P144:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 144
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P144]], align 16
; CHECK-NEXT:    [[P208:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 208
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P208]], align 16
; CHECK:         [[P32:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 32
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P32]], align 16
; CHECK-NEXT:    [[P96:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 96
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P96]], align 16
; CHECK-NEXT:    [[P160:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 160
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P160]], align 16
; CHECK-NEXT:    [[P224:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 224
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P224]], align 16
; CHECK:         [[P48:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 48
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P48]], align 16
; CHECK-NEXT:    [[P112:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 112
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P112]], align 16
; CHECK-NEXT:    [[P176:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 176
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P176]], align 16
; CHECK-NEXT:    [[P240:%[^ ]+]] = getelementptr i8, ptr [[BASE]], i64 240
; CHECK-NEXT:    store <4 x float> {{.*}}, ptr [[P240]], align 16
; CHECK-NOT:     store float
; CHECK:       middle.block:
;
; MAX4-LABEL: define void @stride16_mat4_store(
; MAX4:       vector.body:
; MAX4-NOT:     store <4 x float>
; MAX4:         store float
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %v1 = fadd float %v, 1.0
  %v2 = fadd float %v, 2.0
  %v3 = fadd float %v, 3.0
  %v4 = fadd float %v, 4.0
  %v5 = fadd float %v, 5.0
  %v6 = fadd float %v, 6.0
  %v7 = fadd float %v, 7.0
  %v8 = fadd float %v, 8.0
  %v9 = fadd float %v, 9.0
  %v10 = fadd float %v, 10.0
  %v11 = fadd float %v, 11.0
  %v12 = fadd float %v, 12.0
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  store float %v1, ptr %g1, align 4
  store float %v2, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v3, ptr %g4, align 16
  store float %v4, ptr %g5, align 4
  store float %v5, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v6, ptr %g8, align 16
  store float %v7, ptr %g9, align 4
  store float %v8, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v9, ptr %g12, align 16
  store float %v10, ptr %g13, align 4
  store float %v11, ptr %g14, align 8
  store float %v12, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Positive: Stride-8 full double store (VF=2, 128-bit <2 x double>) lowers to
; 4 independent 2x2 transposes and 8 <2 x double> stores.
define void @stride8_double_store(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride8_double_store(
; CHECK:       vector.body:
; CHECK-NOT:     store <16 x double>
; CHECK:         shufflevector <2 x double> {{.*}}, <2 x i32> <i32 0, i32 2>
; CHECK:         shufflevector <2 x double> {{.*}}, <2 x i32> <i32 1, i32 3>
; CHECK:         store <2 x double> {{.*}}, ptr {{.*}}, align 16
; CHECK:       middle.block:
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds double, ptr %src, i64 %i
  %v = load double, ptr %p, align 8
  %v1 = fadd double %v, 1.0
  %v2 = fadd double %v, 2.0
  %v3 = fadd double %v, 3.0
  %v4 = fadd double %v, 4.0
  %v5 = fadd double %v, 5.0
  %v6 = fadd double %v, 6.0
  %v7 = fadd double %v, 7.0
  %base = getelementptr inbounds [8 x double], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 8
  %g2 = getelementptr inbounds i8, ptr %base, i64 16
  %g3 = getelementptr inbounds i8, ptr %base, i64 24
  %g4 = getelementptr inbounds i8, ptr %base, i64 32
  %g5 = getelementptr inbounds i8, ptr %base, i64 40
  %g6 = getelementptr inbounds i8, ptr %base, i64 48
  %g7 = getelementptr inbounds i8, ptr %base, i64 56
  store double %v, ptr %base, align 16
  store double %v1, ptr %g1, align 8
  store double %v2, ptr %g2, align 16
  store double %v3, ptr %g3, align 8
  store double %v4, ptr %g4, align 16
  store double %v5, ptr %g5, align 8
  store double %v6, ptr %g6, align 16
  store double %v7, ptr %g7, align 8
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Positive: Reverse stride-16 full float store handles vector reversal safely.
define void @stride16_mat4_store_reverse(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride16_mat4_store_reverse(
; CHECK:       vector.body:
; CHECK-NOT:     store <64 x float>
; CHECK:         shufflevector <4 x float> {{.*}}, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
; CHECK:         shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 4, i32 1, i32 5>
; CHECK:         store <4 x float> {{.*}}, ptr {{.*}}, align 16
; CHECK:       middle.block:
entry:
  br label %loop

loop:
  %i = phi i64 [ %n, %entry ], [ %i.next, %loop ]
  %i.next = add nsw i64 %i, -1
  %p = getelementptr inbounds float, ptr %src, i64 %i.next
  %v = load float, ptr %p, align 4
  %v1 = fadd float %v, 1.0
  %v2 = fadd float %v, 2.0
  %v3 = fadd float %v, 3.0
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i.next
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  store float %v1, ptr %g1, align 4
  store float %v2, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v3, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v1, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v2, ptr %g8, align 16
  store float %v3, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v1, ptr %g12, align 16
  store float %v2, ptr %g13, align 4
  store float %v3, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  %done = icmp eq i64 %i.next, 0
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: Stride-16 store with a gap (field 15 NOT written) must NOT form
; an extended interleave store group or speculatively write field 15.
define void @stride16_with_gap_no_interleave(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride16_with_gap_no_interleave(
; CHECK-NOT:     store <4 x float>
; CHECK-NOT:     store <64 x float>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  store float %v, ptr %base, align 16
  store float %v, ptr %g1, align 4
  store float %v, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v, ptr %g8, align 16
  store float %v, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v, ptr %g12, align 16
  store float %v, ptr %g13, align 4
  store float %v, ptr %g14, align 8
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Positive: Stride-12 full float store (3x4 transform matrix) lowers to 3
; independent 4x4 transposes and 12 aligned <4 x float> stores.
define void @stride12_mat3x4_store(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride12_mat3x4_store(
; CHECK:       vector.body:
; CHECK-NOT:     store <48 x float>
; CHECK:         shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 4, i32 1, i32 5>
; CHECK:         shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 1, i32 4, i32 5>
; CHECK:         store <4 x float> {{.*}}, ptr {{.*}}, align 16
; CHECK-NOT:     store float
; CHECK:       middle.block:
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %v1 = fadd float %v, 1.0
  %v2 = fadd float %v, 2.0
  %v3 = fadd float %v, 3.0
  %base = getelementptr inbounds [12 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  store float %v, ptr %base, align 16
  store float %v1, ptr %g1, align 4
  store float %v2, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v3, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v1, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v2, ptr %g8, align 16
  store float %v3, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 1.0, ptr %g11, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Positive control for stride16_raw_dep_no_reorder: identical loop shape with
; the intervening i32 load reading from a separate noalias pointer (%other)
; instead of %base, confirming LAA accepts it and lowers the stride-16 stores
; to transposed <4 x float> stores.
define void @stride16_no_raw_dep_control(ptr noalias align 16 %dst, ptr noalias readonly %src, ptr noalias readonly %other, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @stride16_no_raw_dep_control(
; CHECK:       vector.body:
; CHECK:         shufflevector <4 x float> {{.*}}, <4 x i32> <i32 0, i32 4, i32 1, i32 5>
; CHECK:         store <4 x float> {{.*}}, ptr {{.*}}, align 16
; CHECK-NOT:     store float
; CHECK:       middle.block:
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  %otherp = getelementptr inbounds [16 x float], ptr %other, i64 %i
  %reloaded = load i32, ptr %otherp, align 16
  %outp = getelementptr inbounds i32, ptr %out, i64 %i
  store i32 %reloaded, ptr %outp, align 4
  store float %v, ptr %g1, align 4
  store float %v, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v, ptr %g8, align 16
  store float %v, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v, ptr %g12, align 16
  store float %v, ptr %g13, align 4
  store float %v, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: RAW dependence between store to field 0 and load from field 0
; before remaining 15 stores MUST prevent sinking field 0 past the load into
; an extended stride-16 store group.
define void @stride16_raw_dep_no_reorder(ptr noalias align 16 %dst, ptr noalias readonly %src, ptr noalias %out, i64 %n) {
; CHECK-LABEL: define void @stride16_raw_dep_no_reorder(
; CHECK-NOT:     trn.lo01
; CHECK-NOT:     store <4 x float>
; CHECK-NOT:     store <64 x float>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  %reloaded = load i32, ptr %base, align 16
  %outp = getelementptr inbounds i32, ptr %out, i64 %i
  store i32 %reloaded, ptr %outp, align 4
  store float %v, ptr %g1, align 4
  store float %v, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v, ptr %g8, align 16
  store float %v, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v, ptr %g12, align 16
  store float %v, ptr %g13, align 4
  store float %v, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: Non-byte-sized integer type (i28: AllocSize == StoreSize == 4,
; TypeSizeInBits == 28 != 32) must NOT be lowered as bit-packed <4 x i28> store.
define void @stride16_irregular_i28_no_interleave(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) {
; CHECK-LABEL: define void @stride16_irregular_i28_no_interleave(
; CHECK-NOT:     store <4 x i28>
; CHECK-NOT:     store <64 x i28>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds i32, ptr %src, i64 %i
  %v32 = load i32, ptr %p, align 4
  %v = trunc i32 %v32 to i28
  %base = getelementptr inbounds [16 x i28], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store i28 %v, ptr %base, align 16
  store i28 %v, ptr %g1, align 4
  store i28 %v, ptr %g2, align 8
  store i28 0, ptr %g3, align 4
  store i28 %v, ptr %g4, align 16
  store i28 %v, ptr %g5, align 4
  store i28 %v, ptr %g6, align 8
  store i28 0, ptr %g7, align 4
  store i28 %v, ptr %g8, align 16
  store i28 %v, ptr %g9, align 4
  store i28 %v, ptr %g10, align 8
  store i28 0, ptr %g11, align 4
  store i28 %v, ptr %g12, align 16
  store i28 %v, ptr %g13, align 4
  store i28 %v, ptr %g14, align 8
  store i28 1, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: Predicated (conditionally executed) stride-16 store group must NOT
; form an extended transposed store group.
define void @stride16_predicated_no_interleave(ptr noalias align 16 %dst, ptr noalias readonly %src, ptr noalias readonly %condp, i64 %n) {
; CHECK-LABEL: define void @stride16_predicated_no_interleave(
; CHECK-NOT:     trn.lo01
; CHECK-NOT:     store <4 x float>
; CHECK-NOT:     store <64 x float>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %cp = getelementptr inbounds i8, ptr %condp, i64 %i
  %c = load i8, ptr %cp, align 1
  %do_store = icmp ne i8 %c, 0
  br i1 %do_store, label %then, label %latch

then:
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  store float %v, ptr %g1, align 4
  store float %v, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v, ptr %g8, align 16
  store float %v, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v, ptr %g12, align 16
  store float %v, ptr %g13, align 4
  store float %v, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  br label %latch

latch:
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: When NEON is disabled (-neon), preferTransposedInterleavedStore
; MUST remain off even when VF=4 is forced.
define void @stride16_mat4_store_no_neon(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) #0 {
; CHECK-LABEL: define void @stride16_mat4_store_no_neon(
; CHECK-NOT:     trn.lo01
; CHECK-NOT:     trn.row0
; CHECK-NOT:     store <4 x float>
; NONEON-LABEL: define void @stride16_mat4_store_no_neon(
; NONEON-NOT:     trn.lo01
; NONEON-NOT:     trn.row0
; NONEON-NOT:     store <4 x float>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %v1 = fadd float %v, 1.0
  %v2 = fadd float %v, 2.0
  %v3 = fadd float %v, 3.0
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  store float %v1, ptr %g1, align 4
  store float %v2, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v3, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v1, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v2, ptr %g8, align 16
  store float %v3, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v1, ptr %g12, align 16
  store float %v2, ptr %g13, align 4
  store float %v3, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

; Negative: Streaming SVE mode (+sme, aarch64_pstate_sm_enabled) disables NEON,
; so preferTransposedInterleavedStore MUST remain off even when fixed-width
; autovectorization is forced in streaming mode.
define void @stride16_mat4_store_streaming_sme(ptr noalias align 16 %dst, ptr noalias readonly %src, i64 %n) #1 {
; CHECK-LABEL: define void @stride16_mat4_store_streaming_sme(
; CHECK-NOT:     trn.lo01
; CHECK-NOT:     trn.row0
; CHECK-NOT:     store <4 x float>
; SME-LABEL: define void @stride16_mat4_store_streaming_sme(
; SME-NOT:     trn.lo01
; SME-NOT:     trn.row0
; SME-NOT:     store <4 x float>
; SME-NOT:     store <64 x float>
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = getelementptr inbounds float, ptr %src, i64 %i
  %v = load float, ptr %p, align 4
  %v1 = fadd float %v, 1.0
  %v2 = fadd float %v, 2.0
  %v3 = fadd float %v, 3.0
  %base = getelementptr inbounds [16 x float], ptr %dst, i64 %i
  %g1 = getelementptr inbounds i8, ptr %base, i64 4
  %g2 = getelementptr inbounds i8, ptr %base, i64 8
  %g3 = getelementptr inbounds i8, ptr %base, i64 12
  %g4 = getelementptr inbounds i8, ptr %base, i64 16
  %g5 = getelementptr inbounds i8, ptr %base, i64 20
  %g6 = getelementptr inbounds i8, ptr %base, i64 24
  %g7 = getelementptr inbounds i8, ptr %base, i64 28
  %g8 = getelementptr inbounds i8, ptr %base, i64 32
  %g9 = getelementptr inbounds i8, ptr %base, i64 36
  %g10 = getelementptr inbounds i8, ptr %base, i64 40
  %g11 = getelementptr inbounds i8, ptr %base, i64 44
  %g12 = getelementptr inbounds i8, ptr %base, i64 48
  %g13 = getelementptr inbounds i8, ptr %base, i64 52
  %g14 = getelementptr inbounds i8, ptr %base, i64 56
  %g15 = getelementptr inbounds i8, ptr %base, i64 60
  store float %v, ptr %base, align 16
  store float %v1, ptr %g1, align 4
  store float %v2, ptr %g2, align 8
  store float 0.0, ptr %g3, align 4
  store float %v3, ptr %g4, align 16
  store float %v, ptr %g5, align 4
  store float %v1, ptr %g6, align 8
  store float 0.0, ptr %g7, align 4
  store float %v2, ptr %g8, align 16
  store float %v3, ptr %g9, align 4
  store float %v, ptr %g10, align 8
  store float 0.0, ptr %g11, align 4
  store float %v1, ptr %g12, align 16
  store float %v2, ptr %g13, align 4
  store float %v3, ptr %g14, align 8
  store float 1.0, ptr %g15, align 4
  %i.next = add nuw nsw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

attributes #0 = { "target-features"="-neon" }
attributes #1 = { "target-features"="+sve,+sme" "aarch64_pstate_sm_enabled" }
