// RUN: %clang_cc1 -x c++ -triple x86_64-unknown-linux-gnu -O2 -fexceptions -fcxx-exceptions -fclangir -emit-cir %s -o %t.cir
// RUN: cir-opt %t.cir --cir-emit-summary='output=%t.json' -o /dev/null
// RUN: FileCheck %s --input-file=%t.json

// C++ safety facts: dynamic static-local initialization is guarded state and
// exception handling is marked so the global index can refuse to clone it.

int foo();
int &get_guarded() {
  static int x = foo();
  return x;
}

int eh(int x) {
  try {
    if (x)
      throw x;
    return 1;
  } catch (int) {
    return 2;
  }
}

// CHECK: "name": "_Z11get_guardedv"
// CHECK: "uses_local_state": true
// CHECK: "uses_tls": false
// CHECK: "uses_guarded_static": true
// CHECK: "uses_eh": false
// CHECK: "body_fingerprint": "

// CHECK: "name": "_Z2ehi"
// CHECK: "uses_local_state": false
// CHECK: "uses_eh": true
// CHECK: "body_fingerprint": "

// CHECK: "has_dynamic_init_guard": true
