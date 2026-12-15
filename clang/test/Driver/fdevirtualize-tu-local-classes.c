// Test that -fno-devirtualize-tu-local-classes is forwarded to cc1, and that
// nothing is forwarded by default (the optimization is on by default).
// RUN: %clang -### %s 2>&1 | FileCheck -check-prefix=CHECK-DEFAULT %s
// RUN: %clang -fdevirtualize-tu-local-classes -### %s 2>&1 | FileCheck -check-prefix=CHECK-DEFAULT %s
// RUN: %clang -fno-devirtualize-tu-local-classes -### %s 2>&1 | FileCheck -check-prefix=CHECK-NO %s
// RUN: %clang -fno-devirtualize-tu-local-classes -fdevirtualize-tu-local-classes -### %s 2>&1 | FileCheck -check-prefix=CHECK-DEFAULT %s

// CHECK-DEFAULT-NOT: "-fno-devirtualize-tu-local-classes"
// CHECK-NO: "-fno-devirtualize-tu-local-classes"
