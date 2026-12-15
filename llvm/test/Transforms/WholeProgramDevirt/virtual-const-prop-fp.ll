; RUN: opt -S -passes=wholeprogramdevirt -whole-program-visibility %s | FileCheck %s

target datalayout = "e-p:64:64"

; Signed zeros must have distinct representations in the vtable data.
; CHECK: private constant {{.*}}[8 x i8] zeroinitializer, [3 x ptr] [ptr @positive,
; CHECK: private constant {{.*}}[8 x i8] c"\00\00\00\00\00\00\00\80", [3 x ptr] [ptr @negative,
@a = constant [3 x ptr] [ptr @positive, ptr @nan1, ptr @computed], !type !0
@b = constant [3 x ptr] [ptr @negative, ptr @nan2, ptr @negative], !type !0

define float @positive(ptr %this) {
  ret float 0.0
}

define float @negative(ptr %this) {
  ret float -0.0
}

define double @nan1(ptr %this) {
  ret double +nan(0x123)
}

define double @nan2(ptr %this) {
  ret double +nan(0x123)
}

define float @computed(ptr %this) {
  %x = fadd float 1.0, 1.0
  ret float %x
}

define float @signed_zero(ptr %obj) {
; CHECK-LABEL: define float @signed_zero(
; CHECK: [[ADDR:%.*]] = getelementptr i8, ptr %vt, i64 -4
; CHECK-NEXT: [[VALUE:%.*]] = load float, ptr [[ADDR]], align 4
; CHECK-NEXT: ret float [[VALUE]]
  %vt = load ptr, ptr %obj
  %ok = call i1 @llvm.type.test(ptr %vt, metadata !"T")
  call void @llvm.assume(i1 %ok)
  %fn = load ptr, ptr %vt
  %r = call float %fn(ptr %obj)
  ret float %r
}

define double @uniform_nan(ptr %obj) {
; CHECK-LABEL: define double @uniform_nan(
; CHECK: ret double +nan(0x123)
  %vt = load ptr, ptr %obj
  %ok = call i1 @llvm.type.test(ptr %vt, metadata !"T")
  call void @llvm.assume(i1 %ok)
  %slot = getelementptr i8, ptr %vt, i64 8
  %fn = load ptr, ptr %slot
  %r = call double %fn(ptr %obj)
  ret double %r
}

; Do not evaluate floating-point operations.
define float @non_literal(ptr %obj) {
; CHECK-LABEL: define float @non_literal(
; CHECK: %r = call float %fn(ptr %obj)
  %vt = load ptr, ptr %obj
  %ok = call i1 @llvm.type.test(ptr %vt, metadata !"T")
  call void @llvm.assume(i1 %ok)
  %slot = getelementptr i8, ptr %vt, i64 16
  %fn = load ptr, ptr %slot
  %r = call float %fn(ptr %obj)
  ret float %r
}

; An unsplit address point cannot be used to access the new bytes.
@c = constant [2 x ptr] [ptr null, ptr @positive], !type !1
@d = constant [2 x ptr] [ptr null, ptr @negative], !type !1
@address_point = global ptr getelementptr inbounds inrange(-8, 8) (i8, ptr @c, i64 8)

define float @unsplit(ptr %obj) {
; CHECK-LABEL: define float @unsplit(
; CHECK: %r = call float %fn(ptr %obj)
  %vt = load ptr, ptr %obj
  %ok = call i1 @llvm.type.test(ptr %vt, metadata !"U")
  call void @llvm.assume(i1 %ok)
  %fn = load ptr, ptr %vt
  %r = call float %fn(ptr %obj)
  ret float %r
}

!0 = !{i32 0, !"T"}
!1 = !{i32 8, !"U"}

; A signature mismatch must not introduce a zext to a floating-point type.
@e = constant [1 x ptr] [ptr @yes], !type !2
@f = constant [1 x ptr] [ptr @no], !type !2

define i1 @yes(ptr %this) {
  ret i1 true
}

define i1 @no(ptr %this) {
  ret i1 false
}

define float @mismatch(ptr %obj) {
; CHECK-LABEL: define float @mismatch(
; CHECK: [[CMP:%.*]] = icmp eq ptr %vt, @e
; CHECK-NEXT: [[BITS:%.*]] = zext i1 [[CMP]] to i32
; CHECK-NEXT: [[FP:%.*]] = bitcast i32 [[BITS]] to float
; CHECK-NEXT: ret float [[FP]]
  %vt = load ptr, ptr %obj
  %ok = call i1 @llvm.type.test(ptr %vt, metadata !"V")
  call void @llvm.assume(i1 %ok)
  %fn = load ptr, ptr %vt
  %r = call float %fn(ptr %obj)
  ret float %r
}

!2 = !{i32 0, !"V"}
