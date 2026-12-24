// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -O1 -disable-llvm-passes -std=c++20 -fopenmp -emit-llvm -o - %s | FileCheck %s
// RUN: %clang_cc1 -triple aarch64-unknown-linux-gnu -O1 -disable-llvm-passes -std=c++20 -fopenmp-simd -emit-llvm -o - %s | FileCheck %s --check-prefix=SIMD

struct Base {
  virtual ~Base() = default;
  virtual int f() const { return 1; }
};

struct Derived final : Base {
  int f() const override { return 2; }
};

// OpenMP privatization of a Base& creates a sliced Base copy in the same
// CodeGenFunction while AST references still point to the original VarDecl;
// local final-upcast devirtualization MUST NOT fire under -fopenmp or
// -fopenmp-simd.
// CHECK-LABEL: define {{.*}}i32 @_Z20test_omp_private_refR7Derived(
// CHECK-NOT: call noundef i32 @_ZNK7Derived1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
// SIMD-LABEL: define {{.*}}i32 @_Z20test_omp_private_refR7Derived(
// SIMD-NOT: call noundef i32 @_ZNK7Derived1fEv(
// SIMD: call noundef i32 %{{.*}}(ptr
int test_omp_private_ref(Derived &d) {
  Base &ref = d;
  int r = 0;
#pragma omp single private(ref)
  {
    r = ref.f();
  }
  return r;
}

// CHECK-LABEL: define {{.*}}i32 @_Z24test_omp_for_private_refR7Derived(
// CHECK-NOT: call noundef i32 @_ZNK7Derived1fEv(
// CHECK: call noundef i32 %{{.*}}(ptr
int test_omp_for_private_ref(Derived &d) {
  Base &ref = d;
  int r = 0;
#pragma omp for private(ref)
  for (int i = 0; i < 4; ++i) {
    r += ref.f();
  }
  return r;
}
