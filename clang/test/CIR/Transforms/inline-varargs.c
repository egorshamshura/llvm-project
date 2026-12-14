// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -O2 -fclangir -emit-cir %s -o %t.cir
// RUN: cir-opt %t.cir --cir-flatten-cfg -inline -o - | FileCheck %s

// A vararg callee must not be inlined: va_start would end up in a non-vararg
// caller and ABI lowering would reject the module.

#include <stdarg.h>

int sum(int n, ...) {
  va_list ap;
  va_start(ap, n);
  int total = 0;
  for (int i = 0; i < n; ++i)
    total += va_arg(ap, int);
  va_end(ap);
  return total;
}

int caller(int x) { return sum(1, x); }

// CHECK-LABEL: cir.func {{.*}}@sum(
// CHECK: cir.va_start
// CHECK-LABEL: cir.func {{.*}}@caller(
// CHECK: cir.call @sum(
