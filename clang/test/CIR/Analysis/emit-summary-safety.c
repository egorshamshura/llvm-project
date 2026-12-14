// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -O2 -fclangir -emit-cir %s -o %t.cir
// RUN: cir-opt %t.cir --cir-emit-summary='output=%t.json' -o /dev/null
// RUN: FileCheck %s --input-file=%t.json

// Clone-safety facts: mutable module-local state is transitive through local
// helpers, read-only static tables are safe, TLS and noinline are reported,
// and every body has a stable structural fingerprint for ODR checks.

static int counter;
int bump(void) { return ++counter; }

static const int table[2] = {1, 2};
int read_table(void) { return table[0]; }

_Thread_local int tls_value;
int read_tls(void) { return tls_value; }

static int helper(void) { return ++counter; }
int via_helper(void) { return helper(); }

__attribute__((noinline)) int noinline_fn(int x) { return x + 5; }

int vararg_fn(int x, ...) { return x; }

// CHECK: "name": "bump"
// CHECK: "uses_local_state": true
// CHECK: "uses_tls": false
// CHECK: "uses_guarded_static": false
// CHECK: "uses_eh": false
// CHECK: "body_fingerprint": "

// CHECK: "name": "noinline_fn"
// CHECK: "inline_kind": "no_inline"
// CHECK: "uses_local_state": false
// CHECK: "body_fingerprint": "

// CHECK: "name": "read_table"
// CHECK: "uses_local_state": false
// CHECK: "body_fingerprint": "

// CHECK: "name": "read_tls"
// CHECK: "uses_tls": true
// CHECK: "body_fingerprint": "

// CHECK: "name": "vararg_fn"
// CHECK: "uses_varargs": true
// CHECK: "body_fingerprint": "

// CHECK: "name": "via_helper"
// CHECK: "uses_local_state": true

// CHECK: "name": "table"
// CHECK: "constant": true
// CHECK: "is_tls": false
// CHECK: "has_dynamic_init_guard": false

// CHECK: "name": "tls_value"
// CHECK: "is_tls": true
