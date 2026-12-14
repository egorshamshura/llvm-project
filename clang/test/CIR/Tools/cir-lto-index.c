// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %t/a.c -o %t/a.cir
// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %t/b.c -o %t/b.cir
// RUN: cir-opt %t/a.cir --cir-emit-summary='output=%t/a.summary.json' -o /dev/null
// RUN: cir-opt %t/b.cir --cir-emit-summary='output=%t/b.summary.json' -o /dev/null
// RUN: cir-lto-index %t/a.summary.json %t/b.summary.json | FileCheck %s

// The index must resolve a call through a function-pointer table defined in
// another module, and a direct call whose definition lives in another module.

//--- a.c
typedef int (*op_t)(int, int);

int puts(const char *);

int add(int a, int b) { return a + b; }
int sub(int a, int b) { return a - b; }

op_t table[2] = {add, sub};

int foo(int x) { return x + 1; }
int a_puts(void) { return puts("a-local"); }

//--- b.c
typedef int (*op_t)(int, int);

int puts(const char *);

extern op_t table[2];
extern int foo(int);

int dispatch(int i, int a, int b) { return table[i](a, b); }
int call_foo(int x) { return foo(x); }
int b_puts(void) { return puts("b-local"); }

// CHECK: "schema": "cir-lto-index"
// CHECK: "schema_version": 1
// Private string literals with the same name in different modules must stay
// local instead of being diagnosed as duplicate strong definitions.
// CHECK: "local_globals": [
// CHECK: "name": ".str"
// CHECK: "linkage": "cir_private"
// CHECK: "caller": "call_foo"
// CHECK: "callee": "foo"
// CHECK: "kind": "cross_module_defined"
// CHECK: "caller": "dispatch"
// CHECK: "resolved": true
// CHECK: "newly_resolved": true
// CHECK: "resolution": "cross_module_global"
// CHECK: "name": "add"
// CHECK: "name": "sub"
// CHECK: "global_sources": [
// CHECK-NEXT: "table"
// CHECK: "callee": "foo"
// CHECK: "inline_candidates": [
// CHECK: "callee": "foo"
// CHECK: "import_budget_used":
// CHECK: "import_candidates": [
// CHECK: "callee": "foo"
// CHECK: "linkage": "external"
// CHECK: "type": "!cir.func<
