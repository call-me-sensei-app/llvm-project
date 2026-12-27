; Regression test for 3+3 FP geometry store-chain split when MinVF >= 4.
; Previously markSliceVectorized(0, 3) called markRangeVectorized(), which
; marked lanes 3..5 as LocallyUnvectorizable (UINT_MAX) because 3 > 6 - 4,
; causing markSliceVectorized(3, 3) to crash indexing RangeSizesByIdx[UINT_MAX].
; RUN: opt -S -passes=slp-vectorizer -mtriple=aarch64-none-linux-android29 -slp-min-reg-size=128 < %s | FileCheck %s

define void @store_chain_3plus3_minvf4(ptr noalias %other, ptr noalias %out) optsize {
; CHECK-LABEL: @store_chain_3plus3_minvf4(
; CHECK: store <3 x float>
; CHECK: store <3 x float>
; CHECK: ret void
entry:
  %m0 = load float, ptr %out, align 4
  %p1 = getelementptr inbounds float, ptr %out, i64 1
  %m1 = load float, ptr %p1, align 4
  %p2 = getelementptr inbounds float, ptr %out, i64 2
  %m2 = load float, ptr %p2, align 4
  %p3 = getelementptr inbounds float, ptr %out, i64 3
  %x0 = load float, ptr %p3, align 4
  %p4 = getelementptr inbounds float, ptr %out, i64 4
  %x1 = load float, ptr %p4, align 4
  %p5 = getelementptr inbounds float, ptr %out, i64 5
  %x2 = load float, ptr %p5, align 4

  %o0 = load float, ptr %other, align 4
  %o1p = getelementptr inbounds float, ptr %other, i64 1
  %o1 = load float, ptr %o1p, align 4
  %o2p = getelementptr inbounds float, ptr %other, i64 2
  %o2 = load float, ptr %o2p, align 4

  %a0 = fadd float %o0, 1.000000e+00
  %a1 = fadd float %o1, 2.000000e+00
  %a2 = fadd float %o2, 3.000000e+00

  %cmin0 = fcmp ole float %m0, %a0
  %smin0 = select i1 %cmin0, float %m0, float %a0
  %cmin1 = fcmp ole float %m1, %a1
  %smin1 = select i1 %cmin1, float %m1, float %a1
  %cmin2 = fcmp ole float %m2, %a2
  %smin2 = select i1 %cmin2, float %m2, float %a2

  %cmax0 = fcmp oge float %x0, %a0
  %smax0 = select i1 %cmax0, float %x0, float %a0
  %cmax1 = fcmp oge float %x1, %a1
  %smax1 = select i1 %cmax1, float %x1, float %a1
  %cmax2 = fcmp oge float %x2, %a2
  %smax2 = select i1 %cmax2, float %x2, float %a2

  store float %smin0, ptr %out, align 4
  store float %smin1, ptr %p1, align 4
  store float %smin2, ptr %p2, align 4
  store float %smax0, ptr %p3, align 4
  store float %smax1, ptr %p4, align 4
  store float %smax2, ptr %p5, align 4
  ret void
}

define void @overlapping_store_chains(ptr %out, float %x, float %y, float %z) optsize {
; CHECK-LABEL: @overlapping_store_chains(
; CHECK: store <3 x float>
; CHECK: store <3 x float>
; CHECK: ret void
entry:
  %p5 = getelementptr float, ptr %out, i64 5
  store float 0.0, ptr %p5, align 4
  %c0 = fcmp ole float 0.0, %x
  %s0 = select i1 %c0, float 0.0, float %x
  store float %s0, ptr %out, align 4
  %c1 = fcmp ole float 0.0, %y
  %s1 = select i1 %c1, float 0.0, float %y
  %p1 = getelementptr float, ptr %out, i64 1
  store float %s1, ptr %p1, align 4
  %c2 = fcmp ole float 0.0, %z
  %s2 = select i1 %c2, float 0.0, float %z
  %p2 = getelementptr float, ptr %out, i64 2
  store float %s2, ptr %p2, align 4
  %c3 = fcmp oge float 0.0, %x
  %s3 = select i1 %c3, float 0.0, float %x
  %p3 = getelementptr float, ptr %out, i64 3
  store float %s3, ptr %p3, align 4
  %c4 = fcmp oge float 0.0, %y
  %s4 = select i1 %c4, float 0.0, float %y
  %p4 = getelementptr float, ptr %out, i64 4
  store float %s4, ptr %p4, align 4
  %c5 = fcmp oge float 0.0, %z
  %s5 = select i1 %c5, float 0.0, float %z
  store float %s5, ptr %p5, align 4
  ret void
}
