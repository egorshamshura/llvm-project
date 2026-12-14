// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-llvm %s -o - \
// RUN:   | FileCheck %s

// Nested conditional operators must preserve the native branch/select shape:
// the two outer conditions become branches, only the cheap innermost arm is a
// select. Lowering every ternary to a select produces a dependent cmov chain
// and can regress branchy code by tens of percent.

extern "C" unsigned f(unsigned long long state) {
  unsigned bucket = (unsigned)(state >> 32) % 100u;
  unsigned slot =
      bucket < 90u ? 0u : (bucket < 97u ? 1u : (bucket < 99u ? 2u : 3u));
  return slot;
}

// CHECK-LABEL: define {{.*}}@f(
// CHECK: br i1
// CHECK: br i1
// CHECK: select i1
// CHECK-NOT: select i1
// CHECK: ret i32
