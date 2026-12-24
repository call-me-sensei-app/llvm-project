// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -O1 -disable-llvm-passes -std=c++20 -emit-llvm -o - %s | FileCheck %s --check-prefix=CHECK
// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -O1 -disable-llvm-passes -std=c++20 -fwhole-program-vtables -flto -fvisibility=hidden -emit-llvm -o - %s | FileCheck %s --check-prefix=WPV
// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -O1 -disable-llvm-passes -std=c++20 -fsanitize=cfi-vcall -flto -fvisibility=hidden -emit-llvm -o - %s | FileCheck %s --check-prefix=CFI
// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -O1 -disable-llvm-passes -std=c++20 -emit-llvm -o - %s | FileCheck %s --check-prefix=MSABI

extern "C" {
int side_effect();
void erase_base(void *);
}

namespace Pos {
struct Base {
  int v = 0;
  virtual ~Base() = default;
  virtual int tick(int x) const = 0;
};

struct Mid : Base {
  int m = 1;
  ~Mid() override = default;
};

struct Derived final : Mid {
  int tick(int x) const override { return x + v + m; }
};

struct OutOfLine final : Base {
  int tick(int x) const override;
};

// Ensure Derived::tick is ODR-used (simulating normal TU where Derived is instantiated).
Derived make_derived() { return Derived{}; }

// Positive 1: Local Base* initialized via &item of final Derived.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Pos15test_ptr_upcastERNS_7DerivedEi(
// CHECK-NOT: getelementptr inbounds ptr
// CHECK: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CFI-LABEL: define {{.*}}i32 @_ZN3Pos15test_ptr_upcastERNS_7DerivedEi(
// CFI: call i1 @llvm.type.test(ptr {{.*}}, metadata !"_ZTSN3Pos4BaseE")
// MSABI-LABEL: define {{.*}}i32 @"?test_ptr_upcast@Pos@@YAHAEAUDerived@1@H@Z"(
// MSABI: call noundef i32 @"?tick@Derived@Pos@@UEBAHH@Z"(
int test_ptr_upcast(Derived &item, int x) {
  Base *base = &item;
  return base->tick(x);
}

// Positive 2: Local Base& initialized via Derived glvalue.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Pos15test_ref_upcastERNS_7DerivedEi(
// CHECK-NOT: getelementptr inbounds ptr
// CHECK: call noundef i32 @_ZNK3Pos7Derived4tickEi(
int test_ref_upcast(Derived &item, int x) {
  Base &ref = item;
  return ref.tick(x);
}

// Positive 3: Local Base* initialized via __builtin_addressof(item).
// CHECK-LABEL: define {{.*}}i32 @_ZN3Pos21test_addressof_upcastERNS_7DerivedEi(
// CHECK-NOT: getelementptr inbounds ptr
// CHECK: call noundef i32 @_ZNK3Pos7Derived4tickEi(
int test_addressof_upcast(Derived &item, int x) {
  Base *base = __builtin_addressof(item);
  return base->tick(x);
}

// Positive 4: Out-of-line method cannot be directly devirtualized without a body,
// but narrows llvm.type.test to OutOfLine under -fwhole-program-vtables.
// WPV-LABEL: define {{.*}}i32 @_ZN3Pos22test_out_of_line_vcallERNS_9OutOfLineEi(
// WPV: call i1 @llvm.type.test(ptr {{.*}}, metadata !"_ZTSN3Pos9OutOfLineE")
// CFI-LABEL: define {{.*}}i32 @_ZN3Pos22test_out_of_line_vcallERNS_9OutOfLineEi(
// CFI: call i1 @llvm.type.test(ptr {{.*}}, metadata !"_ZTSN3Pos4BaseE")
int test_out_of_line_vcall(OutOfLine &item, int x) {
  Base *base = &item;
  return base->tick(x);
}

// Positive 5: No speculative vtable load or type.test assumption emitted at
// the upcast itself when no virtual call occurs (C++20 [basic.life]p7).
// CHECK-LABEL: define {{.*}}void @_ZN3Pos24test_no_speculative_loadERNS_7DerivedE(
// CHECK-NOT: @llvm.type.test
// CHECK: call void @erase_base(
// WPV-LABEL: define {{.*}}void @_ZN3Pos24test_no_speculative_loadERNS_7DerivedE(
// WPV-NOT: @llvm.type.test
// WPV: call void @erase_base(
void test_no_speculative_load(Derived &item) {
  Base *base = &item;
  erase_base(base);
}
} // namespace Pos

namespace Neg {
// Negative 1: Base has user-provided constructor that could call a helper while
// dynamic type is Base (C++ [class.cdtor]p4).
struct BaseUserCtor;
struct DerivedUserCtor;
int helper_user_ctor(DerivedUserCtor *d);

struct BaseUserCtor {
  int val;
  BaseUserCtor(DerivedUserCtor *d) : val(helper_user_ctor(d)) {}
  virtual ~BaseUserCtor() = default;
  virtual int f() const { return 1; }
};
struct DerivedUserCtor final : BaseUserCtor {
  DerivedUserCtor() : BaseUserCtor(this) {}
  int f() const override { return 2; }
};
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg16helper_user_ctorEPNS_15DerivedUserCtorE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg15DerivedUserCtor1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int helper_user_ctor(DerivedUserCtor *d) {
  BaseUserCtor *b = &(*d);
  return b->f();
}

// Negative 2: Base has constructor template.
struct BaseCtorTmpl {
  template <typename T> BaseCtorTmpl(T *p);
  BaseCtorTmpl() = default;
  virtual ~BaseCtorTmpl() = default;
  virtual int f() const { return 1; }
};
struct DerivedCtorTmpl final : BaseCtorTmpl {
  int f() const override { return 2; }
};
DerivedCtorTmpl make_ct() { return DerivedCtorTmpl{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg23test_base_ctor_templateERNS_15DerivedCtorTmplE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg15DerivedCtorTmpl1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_base_ctor_template(DerivedCtorTmpl &d) {
  BaseCtorTmpl *b = &d;
  return b->f();
}

// Negative 3: Base has user-provided destructor.
struct BaseUserDtor {
  virtual ~BaseUserDtor() { side_effect(); }
  virtual int f() const { return 1; }
};
struct DerivedUserDtor final : BaseUserDtor {
  int f() const override { return 2; }
};
DerivedUserDtor make_ud() { return DerivedUserDtor{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg19test_base_user_dtorERNS_15DerivedUserDtorE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg15DerivedUserDtor1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_base_user_dtor(DerivedUserDtor &d) {
  BaseUserDtor *b = &d;
  return b->f();
}

// Negative 4: Base has non-trivial member.
struct NonTrivial {
  NonTrivial();
  ~NonTrivial();
};
struct BaseNonTrivialField {
  NonTrivial nt;
  virtual ~BaseNonTrivialField() = default;
  virtual int f() const { return 1; }
};
struct DerivedNonTrivialField final : BaseNonTrivialField {
  int f() const override { return 2; }
};
DerivedNonTrivialField make_ntf() { return DerivedNonTrivialField{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg26test_base_nontrivial_fieldERNS_22DerivedNonTrivialFieldE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg22DerivedNonTrivialField1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_base_nontrivial_field(DerivedNonTrivialField &d) {
  BaseNonTrivialField *b = &d;
  return b->f();
}

// Negative 5: Base has non-constant in-class member initializer.
struct BaseNonConstInit {
  int k = side_effect();
  virtual ~BaseNonConstInit() = default;
  virtual int f() const { return k; }
};
struct DerivedNonConstInit final : BaseNonConstInit {
  int f() const override { return 2; }
};
DerivedNonConstInit make_nci() { return DerivedNonConstInit{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg23test_base_nonconst_initERNS_19DerivedNonConstInitE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg19DerivedNonConstInit1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_base_nonconst_init(DerivedNonConstInit &d) {
  BaseNonConstInit *b = &d;
  return b->f();
}

// Negative 6: Reassigned pointer variable.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg19test_reassigned_ptrERN3Pos7DerivedEPNS0_4BaseEb(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_reassigned_ptr(Pos::Derived &item, Pos::Base *other, bool cond) {
  Pos::Base *base = &item;
  if (cond)
    base = other;
  return base->tick(1);
}

// Negative 7: Address of local pointer taken.
void mutate_ptr(Pos::Base **pp);
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg19test_addr_taken_ptrERN3Pos7DerivedE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_addr_taken_ptr(Pos::Derived &item) {
  Pos::Base *base = &item;
  mutate_ptr(&base);
  return base->tick(1);
}

// Negative 8: Local pointer bound to reference.
void mutate_ref(Pos::Base *&rp);
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg18test_ref_bound_ptrERN3Pos7DerivedE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_ref_bound_ptr(Pos::Derived &item) {
  Pos::Base *base = &item;
  mutate_ref(base);
  return base->tick(1);
}

// Negative 9: Local pointer captured by reference in lambda.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg19test_lambda_captureERN3Pos7DerivedEPNS0_4BaseE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_lambda_capture(Pos::Derived &item, Pos::Base *other) {
  Pos::Base *base = &item;
  auto fn = [&]() { base = other; };
  fn();
  return base->tick(1);
}

// Negative 10: Unsafe cast origins (reinterpret_cast, static_cast downcast, subscript).
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg21test_reinterpret_castEPN3Pos4BaseE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_reinterpret_cast(Pos::Base *bp) {
  Pos::Base *base = &(*reinterpret_cast<Pos::Derived *>(bp));
  return base->tick(1);
}

// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg24test_static_cast_subscptEPN3Pos4BaseE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_static_cast_subscpt(Pos::Base *bp) {
  Pos::Base *base = &static_cast<Pos::Derived *>(bp)[0];
  return base->tick(1);
}

// Negative 11: Non-zero offset secondary base (multiple inheritance).
struct OtherBase {
  int pad = 0;
  virtual ~OtherBase() = default;
  virtual int other() const { return pad; }
};
struct MultiDerived final : OtherBase, Pos::Base {
  int tick(int x) const override { return x + pad; }
};
MultiDerived make_md() { return MultiDerived{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg19test_secondary_baseERNS_12MultiDerivedE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg12MultiDerived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_secondary_base(MultiDerived &md) {
  Pos::Base *base = &md;
  return base->tick(1);
}

// Negative 12: Virtual inheritance.
struct VirtDerived final : virtual Pos::Base {
  int tick(int x) const override { return x + 7; }
};
VirtDerived make_vd() { return VirtDerived{}; }
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg17test_virtual_baseERNS_11VirtDerivedE(
// CHECK-NOT: call noundef i32 @_ZNK3Neg11VirtDerived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_virtual_base(VirtDerived &vd) {
  Pos::Base *base = &vd;
  return base->tick(1);
}

// Negative 13: __builtin_launder suppresses local tracking.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg12test_launderERN3Pos7DerivedE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_launder(Pos::Derived &item) {
  Pos::Base *base = &item;
  return __builtin_launder(base)->tick(1);
}

// Negative 14: Inside Derived constructor/destructor.
struct SelfCtor final : Pos::Base {
  int res;
  SelfCtor();
  ~SelfCtor() override;
  int tick(int x) const override { return x + 3; }
};
// CHECK-LABEL: define {{.*}}void @_ZN3Neg8SelfCtorC2Ev(
// CHECK-NOT: call noundef i32 @_ZNK3Neg8SelfCtor4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
SelfCtor::SelfCtor() {
  Pos::Base *base = &(*this);
  res = base->tick(1);
}
// CHECK-LABEL: define {{.*}}void @_ZN3Neg8SelfCtorD2Ev(
// CHECK-NOT: call noundef i32 @_ZNK3Neg8SelfCtor4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
SelfCtor::~SelfCtor() {
  Pos::Base *base = &(*this);
  res = base->tick(2);
}

// Negative 15: Reassignment hidden inside structured-binding ArrayInitLoopExpr
// (OpaqueValueExpr source expression skipped by Stmt::children()).
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg28test_structured_binding_copyERN3Pos7DerivedEPNS0_4BaseE(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
// WPV-LABEL: define {{.*}}i32 @_ZN3Neg28test_structured_binding_copyERN3Pos7DerivedEPNS0_4BaseE(
// WPV-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// WPV: call i1 @llvm.type.test(ptr {{.*}}, metadata !"_ZTSN3Pos4BaseE")
// MSABI-LABEL: define {{.*}}i32 @"?test_structured_binding_copy@Neg@@YAHAEAUDerived@Pos@@PEAUBase@3@@Z"(
// MSABI-NOT: call noundef i32 @"?tick@Derived@Pos@@UEBAHH@Z"(
// MSABI: call noundef i32 %{{.*}}(ptr
int test_structured_binding_copy(Pos::Derived &item, Pos::Base *other) {
  Pos::Base *base = &item;
  int arr[1] = {0};
  auto [x] = (base = other, arr);
  return base->tick(1) + x;
}

// Negative 16: Reassignment hidden inside a pointer-to-VLA bound expression.
// CHECK-LABEL: define {{.*}}i32 @_ZN3Neg22test_vla_pointer_boundERN3Pos7DerivedEPNS0_4BaseEi(
// CHECK-NOT: call noundef i32 @_ZNK3Pos7Derived4tickEi(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_vla_pointer_bound(Pos::Derived &item, Pos::Base *other, int n) {
  Pos::Base *base = &item;
  int (*row)[(base = other, n)] = nullptr;
  (void)row;
  return base->tick(1);
}
} // namespace Neg
