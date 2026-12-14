// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - \
// RUN:   | cir-opt --cir-emit-summary -o /dev/null | FileCheck %s

// The summary must expose the versioned schema, typed function signatures,
// global initializer targets, the record layout table, and the direct and
// indirect call graph.

struct Pair {
  int x;
  int y;
};

int sum_pair(const struct Pair *p) { return p->x + p->y; }

typedef int (*op_t)(int, int);

static int add(int a, int b) { return a + b; }
static int sub(int a, int b) { return a - b; }

static op_t table[2] = {sub, add};

int dispatch(int i, int a, int b) { return table[i](a, b); }

extern int printf(const char *, ...);
void hello(void) { printf("hi\n"); }

// CHECK: "schema": "cir-summary"
// CHECK: "schema_version": 1
// CHECK: "name": "dispatch"
// CHECK: "type": "!cir.func<
// CHECK: "indirect_calls": 1
// CHECK: "name": "hello"
// CHECK: "external_calls": 1
// CHECK: "name": "table"
// CHECK: "written": false
// CHECK: "escaped": false
// CHECK: "function_targets_exact": true
// CHECK: "function_targets": [
// CHECK-NEXT: "add"
// CHECK-NEXT: "sub"
// CHECK: "function_target_order": [
// CHECK-NEXT: "sub"
// CHECK-NEXT: "add"
// CHECK: "id": "t{{[0-9]+}}"
// CHECK: "display": "struct Pair"
// CHECK: "kind": "struct"
// CHECK: "name": "Pair"
// CHECK: "layout"
// CHECK: "record_align"
// CHECK: "call_graph"
// CHECK: "callee": "printf"
// CHECK: "kind": "declaration"
// CHECK: "caller": "dispatch"
// CHECK: "call_id": 1
// CHECK: "resolved": true
// CHECK: "targets_complete": true
// CHECK: "targets_exact": true
// CHECK: "targets": [
// CHECK-NEXT: "add"
// CHECK-NEXT: "sub"
// CHECK: "global_sources": [
// CHECK-NEXT: "table"
// CHECK: "function_sources": [
// CHECK-NEXT: "add"
// CHECK-NEXT: "sub"
