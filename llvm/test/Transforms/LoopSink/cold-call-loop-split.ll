; RUN: opt -passes='loop-sink,verify<domtree>,verify<loops>,verify' -S %s | FileCheck %s
; RUN: opt -aa-pipeline=scev-aa,basic-aa -passes='loop-sink,verify<domtree>,verify<loops>,verify' -S %s | FileCheck %s
; RUN: opt -passes='require<assumptions>,loop-sink,print<assumptions>' -disable-output %s 2>&1 | FileCheck %s --check-prefix=ASSUME
; RUN: opt -passes='loop-sink,verify<domtree>,verify<loops>,verify' -enable-cold-call-loop-split=false -S %s | FileCheck %s --check-prefix=DISABLED

; DISABLED-NOT: .outer.hdr
; DISABLED-NOT: .coldtail

@tls_var = thread_local global i64 0, align 8

declare void @cold_grow(ptr, i32)
declare void @conv_sync() convergent
declare i32 @my_setjmp(ptr) returns_twice memory(inaccessiblemem: readwrite)
declare void @llvm.trap()
declare void @llvm.assume(i1)
declare ptr @llvm.threadlocal.address.p0(ptr)
declare i8 @llvm.coro.suspend(token, i1)
declare void @llvm.experimental.noalias.scope.decl(metadata)
declare i32 @llvm.cttz.i32(i32, i1 immarg)

; Positive test 1: Innermost loop with a >=64:1 cold growth call, an invariant
; header load (buf_end/buf_begin) clobbered only by the cold call, and a
; header bounds-check trap exit. Verifies:
;  1) Loop is split into an outer restart loop + clobber-free inner loop.
;  2) Invariant loads of buf_begin / buf_end are hoisted into header.outer.hdr.
;  3) Header trap check is hoisted to preheader + tightened via umin/select.
; CHECK-LABEL: define i32 @split_and_narrow_trap(
; CHECK: header.outer.hdr:
; CHECK:   %{{.*}} = load ptr, ptr %buf_begin_ptr
; CHECK:   %{{.*}} = load ptr, ptr %buf_end_ptr
; CHECK:   %trap.start.fr = freeze i64 %i.outer
; CHECK:   %trap.sz.fr = freeze i64 %sz
; CHECK:   %trap.start.ok = icmp ult i64 %trap.start.fr, %trap.sz.fr
; CHECK:   br i1 %trap.start.ok, label %header.outer.hdr.trapok, label %trap
; CHECK: header.outer.hdr.trapok:
; CHECK:   %trap.bound.fr = freeze i64 %n
; CHECK:   %start.lt.bound = icmp ult i64 %trap.start.fr, %trap.bound.fr
; CHECK:   %trap.bound.min = call i64 @llvm.umin.i64(i64 %trap.bound.fr, i64 %trap.sz.fr)
; CHECK:   %trap.limit = select i1 %start.lt.bound, i64 %trap.bound.min, i64 %trap.sz.fr
; CHECK:   br label %header
; CHECK: header:
; CHECK:   %i = phi i64 [ %trap.start.fr, %header.outer.hdr.trapok ], [ %i.next, %latch ]
; CHECK-NEXT: %acc = phi i32 [ %acc.outer, %header.outer.hdr.trapok ], [ %acc.next, %latch ]
; CHECK-NEXT: br label %body
; CHECK: latch:
; CHECK:   %cont.limit = icmp ult i64 %i.next, %trap.limit
; CHECK:   br i1 %cont.limit, label %header, label %latch.trapcheck
; CHECK: latch.trapcheck:
; CHECK:   %hit.normal.exit = icmp eq i64 %trap.limit.lcssa, %trap.bound.fr.lcssa
; CHECK:   br i1 %hit.normal.exit, label %exit, label %trap
; CHECK: latch.coldtail:
; CHECK:   br i1 %{{.*}}, label %exit, label %header.outer.hdr
define i32 @split_and_narrow_trap(ptr %buf_begin_ptr, ptr %buf_end_ptr, ptr %out_vec, i64 %n) {
entry:
  %empty = icmp eq i64 %n, 0
  br i1 %empty, label %ret0, label %preheader

ret0:
  ret i32 0

preheader:
  br label %header

header:
  %i = phi i64 [ 0, %preheader ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %preheader ], [ %acc.next, %latch ]
  %begin = load ptr, ptr %buf_begin_ptr, align 8
  %end = load ptr, ptr %buf_end_ptr, align 8
  %b.int = ptrtoint ptr %begin to i64
  %e.int = ptrtoint ptr %end to i64
  %sz = sub i64 %e.int, %b.int
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %trap

trap:
  call void @llvm.trap()
  unreachable

body:
  %p = getelementptr inbounds i8, ptr %begin, i64 %i
  %byte = load i8, ptr %p, align 1
  %is_mark = icmp eq i8 %byte, 123
  br i1 %is_mark, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %acc.lcssa = phi i32 [ %acc.next, %latch ]
  ret i32 %acc.lcssa
}

; Positive test 2: Split + hoist invariant load WITHOUT a header trap exit.
; Verifies outer.hdr hoist still happens and loop remains valid.
; CHECK-LABEL: define i64 @split_without_trap(
; CHECK: header.outer.hdr:
; CHECK:   %val = load i64, ptr %inv_ptr
; CHECK:   br label %header
; CHECK: header:
; CHECK-NOT: load i64, ptr %inv_ptr
; CHECK: latch.coldtail:
; CHECK:   br i1 %{{.*}}, label %exit, label %header.outer.hdr
define i64 @split_without_trap(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i64 [ %sum1, %header ], [ %sum1, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum.next, %latch ]
  ret i64 %res
}

; Negative test 1: No !prof metadata (branch is not proven >= 64:1 cold).
; CHECK-LABEL: define i64 @neg_no_prof_weights(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_no_prof_weights(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum1, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum1, %latch ]
  ret i64 %res
}

; Negative test 2: Hot path itself may alias/write the invariant load ->
; splitting would NOT allow hoisting, so do not split.
; CHECK-LABEL: define i64 @neg_hot_path_clobbers(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_hot_path_clobbers(ptr %inv_ptr, ptr %may_alias, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum1, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  store i64 %i, ptr %may_alias, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum1, %latch ]
  ret i64 %res
}

; Negative test 3: optsize function must NOT duplicate SharedTailBlocks.
; CHECK-LABEL: define i64 @neg_optsize(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_optsize(ptr %inv_ptr, ptr %out_vec, i64 %n) optsize {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum1, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum1, %latch ]
  ret i64 %res
}

; Negative test 4: Header has a side-effecting store before the trap branch, so
; the split + hoist is allowed, but trap narrowing MUST NOT skip the store.
; CHECK-LABEL: define i32 @neg_header_side_effect_no_trap_narrow(
; CHECK: header.outer.hdr:
; CHECK:   %sz = load i64, ptr %sz_ptr
; CHECK-NOT: trap.limit
; CHECK: header:
; CHECK:   store i64 %i, ptr %log_ptr
; CHECK:   %inbounds = icmp ult i64 %i, %sz
; CHECK:   br i1 %inbounds, label %body, label %trap
define i32 @neg_header_side_effect_no_trap_narrow(ptr %sz_ptr, ptr noalias %log_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %sz = load i64, ptr %sz_ptr, align 8
  store i64 %i, ptr %log_ptr, align 8
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %trap

trap:
  call void @llvm.trap()
  unreachable

body:
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i32 [ %acc.next, %latch ]
  ret i32 %res
}

; Negative test 5: Non-trap exit block (returns instead of trapping) must NOT
; undergo trap narrowing (even though split + hoist runs).
; CHECK-LABEL: define i32 @neg_non_trap_exit(
; CHECK: header.outer.hdr:
; CHECK:   %sz = load i64, ptr %sz_ptr
; CHECK-NOT: trap.limit
; CHECK: header:
; CHECK:   %inbounds = icmp ult i64 %i, %sz
; CHECK:   br i1 %inbounds, label %body, label %early_ret
define i32 @neg_non_trap_exit(ptr %sz_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sz = load i64, ptr %sz_ptr, align 8
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %early_ret

early_ret:
  ret i32 -1

body:
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  ret i32 0
}

; Negative test 6: Loop-local noalias.scope.decl must not be trusted across
; iterations to prove a hot store doesn't alias the candidate invariant load.
; CHECK-LABEL: define i64 @neg_loop_local_noalias_scope(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_loop_local_noalias_scope(ptr %inv_ptr, ptr %may_alias, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum1, %latch ]
  call void @llvm.experimental.noalias.scope.decl(metadata !1)
  %val = load i64, ptr %inv_ptr, align 8, !noalias !1
  store i64 %i, ptr %may_alias, align 8, !alias.scope !1
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum1, %latch ]
  ret i64 %res
}

; Negative test 7: Loop containing a convergent call must NOT be split.
; CHECK-LABEL: define i64 @neg_convergent_call(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_convergent_call(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum1, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  call void @conv_sync() convergent
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum1, %latch ]
  ret i64 %res
}

; Positive test 3: Inner loop nested inside an outer loop splits cleanly and
; preserves full DomTree, LoopInfo, and LCSSA invariants across the loop nest.
; CHECK-LABEL: define i32 @nested_loop_split_and_narrow(
; CHECK: inner.hdr.outer.hdr:
; CHECK:   %begin = load ptr, ptr %buf_begin_ptr
; CHECK:   %end = load ptr, ptr %buf_end_ptr
; CHECK:   br i1 %trap.start.ok, label %inner.hdr.outer.hdr.trapok, label %trap
; CHECK: inner.latch.trapcheck:
; CHECK:   br i1 %hit.normal.exit, label %outer.latch, label %trap
; CHECK: inner.latch.coldtail:
; CHECK:   br i1 %{{.*}}, label %outer.latch, label %inner.hdr.outer.hdr
define i32 @nested_loop_split_and_narrow(ptr %buf_begin_ptr, ptr %buf_end_ptr, ptr %out_vec, i64 %outer_n, i64 %inner_n) {
entry:
  br label %outer.hdr

outer.hdr:
  %o = phi i64 [ 0, %entry ], [ %o.next, %outer.latch ]
  %total = phi i32 [ 0, %entry ], [ %total.next, %outer.latch ]
  br label %inner.hdr

inner.hdr:
  %i = phi i64 [ 0, %outer.hdr ], [ %i.next, %inner.latch ]
  %acc = phi i32 [ %total, %outer.hdr ], [ %acc.next, %inner.latch ]
  %begin = load ptr, ptr %buf_begin_ptr, align 8
  %end = load ptr, ptr %buf_end_ptr, align 8
  %b.int = ptrtoint ptr %begin to i64
  %e.int = ptrtoint ptr %end to i64
  %sz = sub i64 %e.int, %b.int
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %inner.body, label %trap

trap:
  call void @llvm.trap()
  unreachable

inner.body:
  %p = getelementptr inbounds i8, ptr %begin, i64 %i
  %byte = load i8, ptr %p, align 1
  %is_mark = icmp eq i8 %byte, 42
  br i1 %is_mark, label %inner.cold, label %inner.latch, !prof !0

inner.cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %inner.latch

inner.latch:
  %acc.next = phi i32 [ %acc, %inner.body ], [ %acc.cold, %inner.cold ]
  %i.next = add nuw i64 %i, 1
  %inner.done = icmp eq i64 %i.next, %inner_n
  br i1 %inner.done, label %outer.latch, label %inner.hdr

outer.latch:
  %total.next = phi i32 [ %acc.next, %inner.latch ]
  %o.next = add nuw i64 %o, 1
  %outer.done = icmp eq i64 %o.next, %outer_n
  br i1 %outer.done, label %exit, label %outer.hdr

exit:
  %res = phi i32 [ %total.next, %outer.latch ]
  ret i32 %res
}

; Positive test 4: Multiple cold entries, switch terminator in SharedTailBlocks
; with duplicate edges to exit, and a header-defined value in the exit PHI.
; CHECK-LABEL: define i64 @multi_cold_switch_and_hdr_exit_phi(
; CHECK: header.outer.hdr:
; CHECK:   %val = load i64, ptr %inv_ptr
; CHECK:   br label %header
; CHECK: exit:
; CHECK:   %hdr.lcssa = phi i64 [ %sum1, %latch ], [ %sum1, %latch ], [ %sum1{{[0-9]+}}, %latch.coldtail ], [ %sum1{{[0-9]+}}, %latch.coldtail ]
; CHECK: latch.coldtail:
; CHECK:   switch i64 %{{.*}}, label %header.outer.hdr [
; CHECK:     i64 0, label %exit
; CHECK:     i64 1, label %exit
; CHECK:   ]
define i64 @multi_cold_switch_and_hdr_exit_phi(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %c1 = icmp eq i64 %i, 111
  br i1 %c1, label %cold1, label %mid, !prof !0

cold1:
  call void @cold_grow(ptr %out_vec, i32 1)
  %s1 = add i64 %sum1, 10
  br label %latch

mid:
  %c2 = icmp eq i64 %i, 222
  br i1 %c2, label %cold2, label %latch, !prof !0

cold2:
  call void @cold_grow(ptr %out_vec, i32 2)
  %s2 = add i64 %sum1, 20
  br label %latch

latch:
  %sum.next = phi i64 [ %sum1, %mid ], [ %s1, %cold1 ], [ %s2, %cold2 ]
  %i.next = add nuw i64 %i, 1
  %rem = sub i64 %n, %i.next
  switch i64 %rem, label %header [
    i64 0, label %exit
    i64 1, label %exit
  ]

exit:
  %hdr.lcssa = phi i64 [ %sum1, %latch ], [ %sum1, %latch ]
  %tail.lcssa = phi i64 [ %sum.next, %latch ], [ %sum.next, %latch ]
  %out = add i64 %hdr.lcssa, %tail.lcssa
  ret i64 %out
}

; Positive test 5: PGO function preserves swapped latch !prof weights, emits
; unlikely !prof weights on trap checks, and kills inner-loop #dbg_value in
; TrapBB while allowing regular LoopSink to run afterward.
; CHECK-LABEL: define i32 @pgo_prof_and_trap_dbg_record(
; CHECK: header.outer.hdr:
; CHECK:   br i1 %trap.start.ok, label %header.outer.hdr.trapok, label %trap, !prof ![[PROF_HDR:[0-9]+]]
; CHECK: trap:
; CHECK-NEXT:   #dbg_value(i64 poison,
; CHECK-NEXT:   call void @llvm.trap()
; CHECK: latch:
; CHECK:   br i1 %cont.limit, label %header, label %latch.trapcheck, !prof ![[PROF_LATCH:[0-9]+]]
; CHECK: latch.trapcheck:
; CHECK:   br i1 %hit.normal.exit, label %exit, label %trap, !prof ![[PROF_CHECK:[0-9]+]]
define i32 @pgo_prof_and_trap_dbg_record(ptr %buf_begin_ptr, ptr %buf_end_ptr, ptr %out_vec, i64 %n) !prof !4 !dbg !7 {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %begin = load ptr, ptr %buf_begin_ptr, align 8
  %end = load ptr, ptr %buf_end_ptr, align 8
  %b.int = ptrtoint ptr %begin to i64
  %e.int = ptrtoint ptr %end to i64
  %sz = sub i64 %e.int, %b.int
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %trap, !prof !5

trap:
    #dbg_value(i64 %i, !10, !DIExpression(), !12)
  call void @llvm.trap()
  unreachable

body:
  %p = getelementptr inbounds i8, ptr %begin, i64 %i
  %byte = load i8, ptr %p, align 1
  %is_mark = icmp eq i8 %byte, 123
  br i1 %is_mark, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header, !prof !6

exit:
  %acc.lcssa = phi i32 [ %acc.next, %latch ]
  ret i32 %acc.lcssa
}

; Positive test 6: Conditional speculatable call with UB-implying `noundef`
; return attribute hoisted out of non-header inner-loop block MUST drop
; `noundef` (as well as poison-generating flags) so hoisting above its guard
; cannot introduce UB on poison return.
; CHECK-LABEL: define i32 @hoist_speculative_call_drops_noundef(
; CHECK: header.outer.hdr:
; CHECK:   %val = load i32, ptr %inv_ptr
; CHECK:   %tz = call i32 @llvm.cttz.i32(i32 %x, i1 false)
; CHECK:   br label %header
define i32 @hoist_speculative_call_drops_noundef(ptr %inv_ptr, ptr %out_vec, i32 %x, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i32 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i32, ptr %inv_ptr, align 4
  %nz = icmp ne i32 %x, 0
  br i1 %nz, label %guarded, label %merge

guarded:
  %tz = call noundef i32 @llvm.cttz.i32(i32 %x, i1 true)
  %sum.g = add i32 %sum, %tz
  br label %merge

merge:
  %sum.m = phi i32 [ %sum, %header ], [ %sum.g, %guarded ]
  %sum1 = add i32 %sum.m, %val
  %is_cold = icmp eq i64 %i, 777
  br i1 %is_cold, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i32 [ %sum1, %merge ], [ %sum1, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i32 [ %sum.next, %latch ]
  ret i32 %res
}

; Positive test 7: TrapOnTrue (header branches to trap on true with uge) and
; ExitOnTrue=false (latch branches to header on true with ne) preserve exact
; branch weight polarities on PreBI and NewLatchBI.
; CHECK-LABEL: define i32 @trap_on_true_and_exit_on_false_prof(
; CHECK: header.outer.hdr:
; CHECK:   br i1 %trap.start.ok, label %header.outer.hdr.trapok, label %trap, !prof ![[PROF_HDR2:[0-9]+]]
; CHECK: latch:
; CHECK:   br i1 %cont.limit, label %header, label %latch.trapcheck, !prof ![[PROF_LATCH2:[0-9]+]]
define i32 @trap_on_true_and_exit_on_false_prof(ptr %buf_begin_ptr, ptr %buf_end_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %begin = load ptr, ptr %buf_begin_ptr, align 8
  %end = load ptr, ptr %buf_end_ptr, align 8
  %b.int = ptrtoint ptr %begin to i64
  %e.int = ptrtoint ptr %end to i64
  %sz = sub i64 %e.int, %b.int
  %oob = icmp uge i64 %i, %sz
  br i1 %oob, label %trap, label %body, !prof !15

trap:
  call void @llvm.trap()
  unreachable

body:
  %p = getelementptr inbounds i8, ptr %begin, i64 %i
  %byte = load i8, ptr %p, align 1
  %is_mark = icmp eq i8 %byte, 123
  br i1 %is_mark, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %cont = icmp ne i64 %i.next, %n
  br i1 %cont, label %header, label %exit, !prof !16

exit:
  %acc.lcssa = phi i32 [ %acc.next, %latch ]
  ret i32 %acc.lcssa
}

; Negative test 8: Multi-use HdrCmp with potentially-undef InvSz MUST NOT narrow
; the trap exit (otherwise the surviving HdrCmp could observe unfrozen InvSz
; inconsistently with the frozen preheader/latch bounds).
; CHECK-LABEL: define i32 @neg_multi_use_hdrcmp_no_trap_narrow(
; CHECK: header.outer.hdr:
; CHECK:   %sz = load i64, ptr %sz_ptr
; CHECK-NOT: trap.limit
; CHECK: header:
; CHECK:   %inbounds = icmp ult i64 %i, %sz
; CHECK:   br i1 %inbounds, label %body, label %trap
define i32 @neg_multi_use_hdrcmp_no_trap_narrow(ptr %sz_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %sz = load i64, ptr %sz_ptr, align 8
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %trap

trap:
  call void @llvm.trap()
  unreachable

body:
  %inb32 = zext i1 %inbounds to i32
  %acc.b = add i32 %acc, %inb32
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc.b, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc.b, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i32 [ %acc.next, %latch ]
  ret i32 %res
}

; Negative test 9: Multi-use LatchCmp with potentially-undef InvBound MUST NOT
; narrow the trap exit.
; CHECK-LABEL: define i32 @neg_multi_use_latchcmp_no_trap_narrow(
; CHECK: header.outer.hdr:
; CHECK:   %sz = load i64, ptr %sz_ptr
; CHECK-NOT: trap.limit
; CHECK: header:
; CHECK:   %inbounds = icmp ult i64 %i, %sz
; CHECK:   br i1 %inbounds, label %body, label %trap
define i32 @neg_multi_use_latchcmp_no_trap_narrow(ptr %sz_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %acc = phi i32 [ 0, %entry ], [ %acc.next, %latch ]
  %sz = load i64, ptr %sz_ptr, align 8
  %inbounds = icmp ult i64 %i, %sz
  br i1 %inbounds, label %body, label %trap

trap:
  call void @llvm.trap()
  unreachable

body:
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  %acc.cold = add i32 %acc, 1
  br label %latch

latch:
  %acc.next = phi i32 [ %acc, %body ], [ %acc.cold, %cold ]
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  %done32 = zext i1 %done to i32
  %acc.out = add i32 %acc.next, %done32
  br i1 %done, label %exit, label %header

exit:
  %res = phi i32 [ %acc.out, %latch ]
  ret i32 %res
}

; Negative test 10: Presplit coroutine with llvm.threadlocal.address and
; llvm.coro.suspend (marked inaccessiblemem so hot-path AA would otherwise
; allow splitting) MUST NOT be split or have TLS hoisted across suspend.
; CHECK-LABEL: define i64 @neg_presplit_coroutine(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_presplit_coroutine(ptr %inv_ptr, ptr %out_vec, i64 %n) presplitcoroutine {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %tls = call ptr @llvm.threadlocal.address.p0(ptr @tls_var)
  %tval = load i64, ptr %tls, align 8
  %sum1 = add i64 %sum, %val
  %sum2 = add i64 %sum1, %tval
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i64 [ %sum2, %header ], [ %sum2, %cold ]
  %susp = call i8 @llvm.coro.suspend(token none, i1 false) memory(inaccessiblemem: readwrite)
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum.next, %latch ]
  ret i64 %res
}

; Negative test 11: returns_twice (setjmp, marked inaccessiblemem so hot-path
; AA would otherwise allow splitting) MUST NOT split.
; CHECK-LABEL: define i64 @neg_returns_twice(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_returns_twice(ptr %inv_ptr, ptr %jmpbuf, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i64 [ %sum1, %header ], [ %sum1, %cold ]
  %sj = call i32 @my_setjmp(ptr %jmpbuf) returns_twice
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum.next, %latch ]
  ret i64 %res
}

; Negative test 12: inline asm in SharedTailBlocks (marked memory(none) so
; hot-path AA would otherwise allow splitting) MUST NOT split/duplicate.
; CHECK-LABEL: define i64 @neg_inline_asm_in_tail(
; CHECK-NOT: outer.hdr
; CHECK-NOT: coldtail
define i64 @neg_inline_asm_in_tail(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i64 [ %sum1, %header ], [ %sum1, %cold ]
  call void asm sideeffect "nop", ""() memory(none)
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum.next, %latch ]
  ret i64 %res
}

; Positive test 8: Cloned llvm.assume in SharedTailBlocks registers cleanly in
; AssumptionCache and verifies under both basic-aa and scev-aa.
; CHECK-LABEL: define i64 @split_with_assume_in_tail(
; CHECK: header.outer.hdr:
; CHECK:   %val = load i64, ptr %inv_ptr
; CHECK: latch:
; CHECK:   call void @llvm.assume(i1 %nz)
; CHECK: latch.coldtail:
; CHECK:   call void @llvm.assume(i1 %nz.coldtail)
; ASSUME-LABEL: Cached assumptions for function: split_with_assume_in_tail
; ASSUME-DAG:   %nz = icmp ne i64 %n, 0
; ASSUME-DAG:   %nz.coldtail = icmp ne i64 %n, 0
define i64 @split_with_assume_in_tail(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %header

header:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %sum = phi i64 [ 0, %entry ], [ %sum.next, %latch ]
  %val = load i64, ptr %inv_ptr, align 8
  %sum1 = add i64 %sum, %val
  %cond = icmp eq i64 %i, 777
  br i1 %cond, label %cold, label %latch, !prof !0

cold:
  %i32 = trunc i64 %i to i32
  call void @cold_grow(ptr %out_vec, i32 %i32)
  br label %latch

latch:
  %sum.next = phi i64 [ %sum1, %header ], [ %sum1, %cold ]
  %nz = icmp ne i64 %n, 0
  call void @llvm.assume(i1 %nz)
  %i.next = add nuw i64 %i, 1
  %done = icmp eq i64 %i.next, %n
  br i1 %done, label %exit, label %header

exit:
  %res = phi i64 [ %sum.next, %latch ]
  ret i64 %res
}

; Positive test 9: Function with >4 loops forces LI.getLoopsInPreorder()'s
; SmallVector<Loop *, 4> onto the heap; ensure EnqueueCandidates materializes
; the vector before iterating with llvm::reverse (no dangling temporary UAF).
; CHECK-LABEL: define i64 @many_loops_exceeds_smallvector_inline(
; CHECK: header6.outer.hdr:
; CHECK:   %val6 = load i64, ptr %inv_ptr
define i64 @many_loops_exceeds_smallvector_inline(ptr %inv_ptr, ptr %out_vec, i64 %n) {
entry:
  br label %l1

l1:
  %i1 = phi i64 [ 0, %entry ], [ %i1.n, %l1 ]
  %i1.n = add nuw i64 %i1, 1
  %c1 = icmp eq i64 %i1.n, %n
  br i1 %c1, label %l2.pre, label %l1

l2.pre:
  br label %l2

l2:
  %i2 = phi i64 [ 0, %l2.pre ], [ %i2.n, %l2 ]
  %i2.n = add nuw i64 %i2, 1
  %c2 = icmp eq i64 %i2.n, %n
  br i1 %c2, label %l3.pre, label %l2

l3.pre:
  br label %l3

l3:
  %i3 = phi i64 [ 0, %l3.pre ], [ %i3.n, %l3 ]
  %i3.n = add nuw i64 %i3, 1
  %c3 = icmp eq i64 %i3.n, %n
  br i1 %c3, label %l4.pre, label %l3

l4.pre:
  br label %l4

l4:
  %i4 = phi i64 [ 0, %l4.pre ], [ %i4.n, %l4 ]
  %i4.n = add nuw i64 %i4, 1
  %c4 = icmp eq i64 %i4.n, %n
  br i1 %c4, label %l5.pre, label %l4

l5.pre:
  br label %l5

l5:
  %i5 = phi i64 [ 0, %l5.pre ], [ %i5.n, %l5 ]
  %i5.n = add nuw i64 %i5, 1
  %c5 = icmp eq i64 %i5.n, %n
  br i1 %c5, label %l6.pre, label %l5

l6.pre:
  br label %header6

header6:
  %i6 = phi i64 [ 0, %l6.pre ], [ %i6.n, %latch6 ]
  %sum6 = phi i64 [ 0, %l6.pre ], [ %sum6.n, %latch6 ]
  %val6 = load i64, ptr %inv_ptr, align 8
  %sum6.1 = add i64 %sum6, %val6
  %cond6 = icmp eq i64 %i6, 777
  br i1 %cond6, label %cold6, label %latch6, !prof !0

cold6:
  %i6.32 = trunc i64 %i6 to i32
  call void @cold_grow(ptr %out_vec, i32 %i6.32)
  br label %latch6

latch6:
  %sum6.n = phi i64 [ %sum6.1, %header6 ], [ %sum6.1, %cold6 ]
  %i6.n = add nuw i64 %i6, 1
  %done6 = icmp eq i64 %i6.n, %n
  br i1 %done6, label %exit6, label %header6

exit6:
  %res6 = phi i64 [ %sum6.n, %latch6 ]
  ret i64 %res6
}

; CHECK-DAG: ![[PROF_HDR]] = !{!"branch_weights", i32 5000, i32 1}
; CHECK-DAG: ![[PROF_LATCH]] = !{!"branch_weights", i32 900, i32 10}
; CHECK-DAG: ![[PROF_CHECK]] = !{!"branch_weights", i32 1000, i32 1}
; CHECK-DAG: ![[PROF_HDR2]] = !{!"branch_weights", i32 7000, i32 3}
; CHECK-DAG: ![[PROF_LATCH2]] = !{!"branch_weights", i32 800, i32 20}

!llvm.dbg.cu = !{!13}
!llvm.module.flags = !{!14}

!0 = !{!"branch_weights", i32 1, i32 1000}
!1 = !{!2}
!2 = distinct !{!2, !3, !"loop_local_scope"}
!3 = distinct !{!3, i1 false}
!4 = !{!"function_entry_count", i64 100}
!5 = !{!"branch_weights", i32 5000, i32 1}
!6 = !{!"branch_weights", i32 10, i32 900}
!7 = distinct !DISubprogram(name: "pgo_prof_and_trap_dbg_record", scope: !8, file: !8, line: 1, type: !9, unit: !13)
!8 = !DIFile(filename: "test.c", directory: "/")
!9 = !DISubroutineType(types: !{})
!10 = !DILocalVariable(name: "idx", scope: !7, file: !8, line: 2, type: !11)
!11 = !DIBasicType(name: "i64", size: 64, encoding: DW_ATE_unsigned)
!12 = !DILocation(line: 3, column: 1, scope: !7)
!13 = distinct !DICompileUnit(language: DW_LANG_C11, file: !8, isOptimized: true, runtimeVersion: 0, emissionKind: FullDebug)
!14 = !{i32 2, !"Debug Info Version", i32 3}
!15 = !{!"branch_weights", i32 3, i32 7000}
!16 = !{!"branch_weights", i32 800, i32 20}
