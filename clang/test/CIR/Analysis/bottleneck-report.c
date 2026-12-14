// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - \
// RUN:   | cir-opt --cir-bottleneck-report -o /dev/null | FileCheck %s

// The report must resolve indirect calls through typed function-pointer
// tables: this is information LLVM IR no longer has with opaque pointers.

typedef int (*op_t)(int, int);

static int add(int a, int b) { return a + b; }
static int sub(int a, int b) { return a - b; }

static op_t table[2] = {add, sub};

int dispatch(int i, int a, int b) { return table[i](a, b); }

// CHECK: "name": "dispatch"
// CHECK: "indirect_calls": 1
// CHECK: "resolved_indirect_calls": 1
// CHECK: "unresolved_indirect_calls": 0
// CHECK: "indirect_targets": [
// CHECK-NEXT: "add"
// CHECK-NEXT: "sub"
