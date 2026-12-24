; RUN: opt -S -passes=dse -verify-memoryssa < %s | FileCheck %s
; RUN: opt -S -passes='require<memoryssa>,loop-sink' -verify-memoryssa < %s | FileCheck %s

declare void @llvm.lifetime.start.p0(ptr nocapture)
declare void @llvm.lifetime.end.p0(ptr nocapture)
declare void @slow_path(ptr)
declare void @may_read()
declare void @use_i32(i32)

; Positive 1: Cascading lambda-capture alloca stores (like libc++
; std::vector::push_back slow path) sink cleanly into the single-predecessor
; cold block in original order when all allocas end lifetime on the fast path.
define void @cascading_lambda_capture_sinks(ptr %vec, ptr %end_val, i32 %val, i1 %need_grow) {
; CHECK-LABEL: define void @cascading_lambda_capture_sinks(
; CHECK-NEXT:  entry:
; CHECK-NEXT:    [[ARG:%.*]] = alloca i32, align 4
; CHECK-NEXT:    [[ENDP:%.*]] = alloca ptr, align 8
; CHECK-NEXT:    [[LAMBDA:%.*]] = alloca [3 x ptr], align 8
; CHECK-NEXT:    call void @llvm.lifetime.start.p0(ptr [[ARG]])
; CHECK-NEXT:    call void @llvm.lifetime.start.p0(ptr [[ENDP]])
; CHECK-NEXT:    call void @llvm.lifetime.start.p0(ptr [[LAMBDA]])
; CHECK-NEXT:    [[L1:%.*]] = getelementptr inbounds ptr, ptr [[LAMBDA]], i64 1
; CHECK-NEXT:    [[L2:%.*]] = getelementptr inbounds ptr, ptr [[LAMBDA]], i64 2
; CHECK-NEXT:    br i1 [[NEED_GROW:%.*]], label [[SLOW:%.*]], label [[FAST:%.*]]
; CHECK:       slow:
; CHECK-NEXT:    store i32 [[VAL:%.*]], ptr [[ARG]], align 4
; CHECK-NEXT:    store ptr [[END_VAL:%.*]], ptr [[ENDP]], align 8
; CHECK-NEXT:    store ptr [[VEC:%.*]], ptr [[LAMBDA]], align 8
; CHECK-NEXT:    store ptr [[ENDP]], ptr [[L1]], align 8
; CHECK-NEXT:    store ptr [[ARG]], ptr [[L2]], align 8
; CHECK-NEXT:    call void @slow_path(ptr [[LAMBDA]])
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[LAMBDA]])
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[ENDP]])
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[ARG]])
; CHECK-NEXT:    ret void
; CHECK:       fast:
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[LAMBDA]])
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[ENDP]])
; CHECK-NEXT:    call void @llvm.lifetime.end.p0(ptr [[ARG]])
; CHECK-NEXT:    ret void
;
entry:
  %arg = alloca i32, align 4
  %endp = alloca ptr, align 8
  %lambda = alloca [3 x ptr], align 8
  call void @llvm.lifetime.start.p0(ptr %arg)
  call void @llvm.lifetime.start.p0(ptr %endp)
  call void @llvm.lifetime.start.p0(ptr %lambda)
  store i32 %val, ptr %arg, align 4
  store ptr %end_val, ptr %endp, align 8
  store ptr %vec, ptr %lambda, align 8
  %l1 = getelementptr inbounds ptr, ptr %lambda, i64 1
  store ptr %endp, ptr %l1, align 8
  %l2 = getelementptr inbounds ptr, ptr %lambda, i64 2
  store ptr %arg, ptr %l2, align 8
  br i1 %need_grow, label %slow, label %fast

slow:
  call void @slow_path(ptr %lambda)
  call void @llvm.lifetime.end.p0(ptr %lambda)
  call void @llvm.lifetime.end.p0(ptr %endp)
  call void @llvm.lifetime.end.p0(ptr %arg)
  ret void

fast:
  call void @llvm.lifetime.end.p0(ptr %lambda)
  call void @llvm.lifetime.end.p0(ptr %endp)
  call void @llvm.lifetime.end.p0(ptr %arg)
  ret void
}

; Positive 2: Non-loop diamond where fast path exits the function directly.
define void @diamond_ret_sinks(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @diamond_ret_sinks(
; CHECK-NEXT:  entry:
; CHECK-NEXT:    [[TMP:%.*]] = alloca i32, align 4
; CHECK-NEXT:    br i1 [[COND:%.*]], label [[COLD:%.*]], label [[FAST:%.*]]
; CHECK:       cold:
; CHECK-NEXT:    store i32 [[X:%.*]], ptr [[TMP]], align 4
; CHECK-NEXT:    call void @slow_path(ptr [[TMP]])
; CHECK-NEXT:    ret void
; CHECK:       fast:
; CHECK-NEXT:    ret void
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 1: Loop-carried array store where the other successor loops back to
; BB without ending %arr's lifetime MUST NOT be sunk into exit.
define void @neg_loop_carried_array_store(i64 %n) {
; CHECK-LABEL: define void @neg_loop_carried_array_store(
; CHECK:       loop:
; CHECK:         store i32 {{.*}}, ptr %gep, align 4
; CHECK:         br i1 {{.*}}, label %exit, label %loop
; CHECK:       exit:
; CHECK-NOT:     store i32
; CHECK:         call void @slow_path(ptr %arr)
;
entry:
  %arr = alloca [16 x i32], align 4
  br label %loop

loop:
  %iv = phi i64 [ 0, %entry ], [ %next, %loop ]
  %gep = getelementptr inbounds [16 x i32], ptr %arr, i64 0, i64 %iv
  %v = trunc i64 %iv to i32
  store i32 %v, ptr %gep, align 4
  %next = add nuw nsw i64 %iv, 1
  %done = icmp eq i64 %next, %n
  br i1 %done, label %exit, label %loop

exit:
  call void @slow_path(ptr %arr)
  ret void
}

; Negative 2: Alloca escaped in cold block and other successor calls a function
; that may read memory before lifetime.end MUST NOT sink (e.g. if called in a
; loop where prior iteration escaped %tmp).
define void @neg_escaped_read_on_other_succ(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_escaped_read_on_other_succ(
; CHECK:       entry:
; CHECK:         store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    br i1 %cond, label %cold, label %other
; CHECK:       cold:
; CHECK-NOT:     store i32
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  br i1 %cond, label %cold, label %other

cold:
  call void @slow_path(ptr %tmp)
  ret void

other:
  call void @may_read()
  ret void
}

; Negative 3: Intervening aliasing load in BB between store and branch.
define i32 @neg_intervening_aliasing_load(i32 %x, i1 %cond) {
; CHECK-LABEL: define i32 @neg_intervening_aliasing_load(
; CHECK:       entry:
; CHECK:         store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    %v = load i32, ptr %tmp, align 4
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store i32
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  %v = load i32, ptr %tmp, align 4
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret i32 %v

fast:
  ret i32 %v
}

; Negative 4: Intervening call between store and branch stops backward scan.
define void @neg_intervening_call(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_intervening_call(
; CHECK:       entry:
; CHECK:         store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    call void @use_i32(i32 %x)
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store i32
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  call void @use_i32(i32 %x)
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 5: Multi-predecessor target block (critical edge) MUST NOT sink.
define void @neg_multi_pred_target(i32 %x, i1 %c1, i1 %c2) {
; CHECK-LABEL: define void @neg_multi_pred_target(
; CHECK:       bb1:
; CHECK-NEXT:    store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    br i1 %c2, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store i32
;
entry:
  %tmp = alloca i32, align 4
  br i1 %c1, label %bb1, label %cold

bb1:
  store i32 %x, ptr %tmp, align 4
  br i1 %c2, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 6: Alloca read in join block (not dominated by single successor).
define void @neg_used_in_join(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_used_in_join(
; CHECK:       entry:
; CHECK:         store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    br i1 %cond, label %left, label %right
; CHECK:       left:
; CHECK-NOT:     store i32
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  br i1 %cond, label %left, label %right

left:
  br label %join

right:
  br label %join

join:
  call void @slow_path(ptr %tmp)
  ret void
}

; Negative 7: Volatile store MUST NOT sink.
define void @neg_volatile_store(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_volatile_store(
; CHECK:       entry:
; CHECK:         store volatile i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store
;
entry:
  %tmp = alloca i32, align 4
  store volatile i32 %x, ptr %tmp, align 4
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 8: Atomic store MUST NOT sink.
define void @neg_atomic_store(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_atomic_store(
; CHECK:       entry:
; CHECK:         store atomic i32 %x, ptr %tmp release, align 4
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store
;
entry:
  %tmp = alloca i32, align 4
  store atomic i32 %x, ptr %tmp release, align 4
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 9: Intervening fence stops backward scan.
define void @neg_intervening_fence(i32 %x, i1 %cond) {
; CHECK-LABEL: define void @neg_intervening_fence(
; CHECK:       entry:
; CHECK:         store i32 %x, ptr %tmp, align 4
; CHECK-NEXT:    fence seq_cst
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store
;
entry:
  %tmp = alloca i32, align 4
  store i32 %x, ptr %tmp, align 4
  fence seq_cst
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}

; Negative 10: Self-referential store of %tmp's address into %tmp itself MUST NOT sink.
define void @neg_self_address_store(i1 %cond) {
; CHECK-LABEL: define void @neg_self_address_store(
; CHECK:       entry:
; CHECK:         store ptr %tmp, ptr %tmp, align 8
; CHECK-NEXT:    br i1 %cond, label %cold, label %fast
; CHECK:       cold:
; CHECK-NOT:     store
;
entry:
  %tmp = alloca ptr, align 8
  store ptr %tmp, ptr %tmp, align 8
  br i1 %cond, label %cold, label %fast

cold:
  call void @slow_path(ptr %tmp)
  ret void

fast:
  ret void
}
