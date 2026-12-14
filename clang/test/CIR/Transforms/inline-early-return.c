// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -O2 -fclangir -emit-cir %s -o %t.cir
// RUN: cir-opt %t.cir --cir-flatten-cfg -inline -o - | FileCheck %s

// The generic MLIR inliner only rewrites terminators of top-level blocks.
// A callee with an early return nested in cir.if must be flattened before
// inlining; otherwise the nested cir.return survives inside the caller and
// fails verification.

int early(int x) {
  if (x < 2)
    return 0;
  return 1;
}

int caller(int x) { return early(x + 1); }

// CHECK-LABEL: cir.func {{.*}}@caller(
// CHECK-NOT: cir.call @early
// CHECK: cir.return
