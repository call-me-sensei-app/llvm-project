; RUN: opt -passes='cgscc(inline)' -S < %s | FileCheck %s

; Do not award LastCallToStaticBonus when force-inlining a guarded sole-call
; local helper would turn an otherwise non-self-recursive caller (that has other
; call sites) into a directly self-recursive function, preventing the caller
; itself from being inlined into hot loops.

declare void @ext(i32)

define internal void @grow(ptr %p, i32 %n) {
entry:
  %c = icmp sgt i32 %n, 0
  br i1 %c, label %loop, label %exit

loop:
  %i = phi i32 [ 0, %entry ], [ %inc, %loop ]
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @ext(i32 %i)
  call void @ext(i32 %n)
  call void @insert(ptr %p, i32 %i)
  %inc = add i32 %i, 1
  %done = icmp eq i32 %inc, %n
  br i1 %done, label %exit, label %loop

exit:
  ret void
}

define internal void @insert(ptr %p, i32 %x) {
entry:
  %need_grow = icmp sgt i32 %x, 100
  br i1 %need_grow, label %do_grow, label %fast

do_grow:
  call void @grow(ptr %p, i32 %x)
  br label %fast

fast:
  store i32 %x, ptr %p, align 4
  ret void
}

; Because @grow was not force-inlined into @insert, @insert remains non-recursive
; and gets inlined directly into @hot_caller.
; CHECK-LABEL: define void @hot_caller(
; CHECK-NOT: call void @insert(
; CHECK: call void @grow(
; CHECK: store i32 %x, ptr %p, align 4
define void @hot_caller(ptr %p, i32 %x) {
entry:
  call void @insert(ptr %p, i32 %x)
  ret void
}

; When a sole-call local helper does NOT call back into its caller,
; LastCallToStaticBonus still applies and allows inlining.
define internal void @non_recursive_helper(ptr %p, i32 %n) {
entry:
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  store i32 %n, ptr %p, align 4
  ret void
}

; CHECK-LABEL: define void @non_recursive_caller(
; CHECK-NOT: call void @non_recursive_helper(
; CHECK: store i32 %n, ptr %p, align 4
define void @non_recursive_caller(ptr %p, i32 %n) {
entry:
  %c = icmp sgt i32 %n, 0
  br i1 %c, label %do_call, label %exit

do_call:
  call void @non_recursive_helper(ptr %p, i32 %n)
  br label %exit

exit:
  ret void
}

; Passing the caller as a callback argument (not calling it as callee) does not
; introduce direct self-recursion, so LastCallToStaticBonus still applies.
declare void @register_cb(ptr)

define internal void @cb_helper(ptr %p, i32 %n) {
entry:
  call void @register_cb(ptr @cb_caller)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  call void @ext(i32 %n)
  store i32 %n, ptr %p, align 4
  ret void
}

; CHECK-LABEL: define void @cb_caller(
; CHECK-NOT: call void @cb_helper(
; CHECK: call void @register_cb(ptr @cb_caller)
define void @cb_caller(ptr %p, i32 %n) {
entry:
  %c = icmp sgt i32 %n, 0
  br i1 %c, label %do_call, label %exit

do_call:
  call void @cb_helper(ptr %p, i32 %n)
  br label %exit

exit:
  ret void
}
