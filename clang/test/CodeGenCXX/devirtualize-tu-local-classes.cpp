// Type metadata is emitted for classes that are local to the translation unit
// when optimizing without LTO, and is used to devirtualize calls on them.

// RUN: %clang_cc1 -triple x86_64-unknown-linux -O1 -emit-llvm -mllvm -enable-tu-local-devirt=false -o - %s | FileCheck %s --check-prefix=MD
// RUN: %clang_cc1 -triple arm64-apple-macosx -O1 -emit-llvm -mllvm -enable-tu-local-devirt=false -o - %s | FileCheck %s --check-prefix=MD
// RUN: %clang_cc1 -triple x86_64-unknown-linux -O2 -emit-llvm -o - %s | FileCheck %s --check-prefix=OPT
// RUN: %clang_cc1 -triple x86_64-unknown-linux -O2 -fno-devirtualize-tu-local-classes -emit-llvm -mllvm -enable-tu-local-devirt=false -o - %s | FileCheck %s --check-prefix=NOMD
// RUN: %clang_cc1 -triple x86_64-unknown-linux -O0 -emit-llvm -o - %s | FileCheck %s --check-prefix=NOMD
// RUN: %clang_cc1 -triple x86_64-unknown-linux -O2 -disable-llvm-passes -emit-llvm -o - %s | FileCheck %s --check-prefix=NOMD
// RUN: %clang_cc1 -triple x86_64-unknown-linux -O2 -flto=thin -disable-llvm-passes -emit-llvm -o - %s | FileCheck %s --check-prefix=NOMD
// RUN: %clang_cc1 -triple x86_64-pc-windows-msvc -O1 -emit-llvm -mllvm -enable-tu-local-devirt=false -o - %s | FileCheck %s --check-prefix=NOMD

// NOMD-NOT: !type
// NOMD-NOT: llvm.type.test

struct External {
  virtual int f();
};

namespace {
struct Base {
  virtual int f() = 0;
  virtual int g();
};
struct D1 final : Base {
  int f() override;
};
struct D2 final : Base {
  int f() override;
  int g() override;
};
// A local class with an external base: only its own address point gets type
// metadata.
struct LocalDerived final : External {
  int f() override;
};
} // namespace

int Base::g() { return 1; }
int D1::f() { return 2; }
int D2::f() { return 3; }
int D2::g() { return 4; }
int LocalDerived::f() { return 5; }

External *ext = new LocalDerived;

// MD-DAG: @_ZTVN12_GLOBAL__N_12D1E = {{.*}}, !type [[D1_TYPE:![0-9]+]], !type [[BASE_TYPE:![0-9]+]]{{$}}
// MD-DAG: @_ZTVN12_GLOBAL__N_12D2E = {{.*}}, !type [[D2_TYPE:![0-9]+]], !type [[BASE_TYPE]]{{$}}
// MD-DAG: @_ZTVN12_GLOBAL__N_112LocalDerivedE = {{.*}}, !type [[LD_TYPE:![0-9]+]]{{$}}

// Calls through an external class cannot be devirtualized.
// MD-LABEL: define {{.*}} @_Z8call_extP8External(
// MD-NOT: llvm.type.test
// MD: call noundef i32 %
// OPT-LABEL: define {{.*}} @_Z8call_extP8External(
// OPT: call noundef i32 %
int call_ext(External *e) { return e->f(); }

// MD-LABEL: define {{.*}} @_ZL6call_fPN12_GLOBAL__N_14BaseE(
// MD: [[VT:%.*]] = load ptr, ptr
// MD: [[TT:%.*]] = tail call i1 @llvm.type.test(ptr [[VT]], metadata [[BASE_ID:![0-9]+]])
// MD: tail call void @llvm.assume(i1 [[TT]])
//
// OPT-LABEL: define {{.*}} @_ZL6call_fPN12_GLOBAL__N_14BaseE(
// OPT: [[VT:%.*]] = load ptr, ptr
// OPT: [[CMP:%.*]] = icmp eq ptr [[VT]], getelementptr inbounds {{.*}}@_ZTVN12_GLOBAL__N_12D{{[12]}}E
// OPT: select i1 [[CMP]], i32 {{[23]}}, i32 {{[23]}}
[[gnu::noinline]] static int call_f(Base *b) { return b->f(); }

// The function called through most virtual tables is called unconditionally.
// OPT-LABEL: define {{.*}} @_ZL6call_gPN12_GLOBAL__N_14BaseE(
// OPT: [[VT:%.*]] = load ptr, ptr
// OPT: [[CMP:%.*]] = icmp eq ptr [[VT]], getelementptr inbounds {{.*}}@_ZTVN12_GLOBAL__N_12D2E
// OPT: select i1 [[CMP]], i32 4, i32 1
[[gnu::noinline]] static int call_g(Base *b) { return b->g(); }

int test(int i) {
  Base *b = i ? static_cast<Base *>(new D1) : static_cast<Base *>(new D2);
  return call_f(b) + call_g(b);
}

// MD-DAG: [[BASE_TYPE]] = !{i64 16, [[BASE_ID]]}
// MD-DAG: [[BASE_ID]] = distinct !{}
// MD-DAG: [[D1_TYPE]] = !{i64 16, [[D1_ID:![0-9]+]]}
// MD-DAG: [[D1_ID]] = distinct !{}
// MD-DAG: [[D2_TYPE]] = !{i64 16, [[D2_ID:![0-9]+]]}
// MD-DAG: [[D2_ID]] = distinct !{}
// MD-DAG: [[LD_TYPE]] = !{i64 16, [[LD_ID:![0-9]+]]}
// MD-DAG: [[LD_ID]] = distinct !{}
