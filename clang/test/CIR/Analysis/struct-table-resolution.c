// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - \
// RUN:   | cir-opt --cir-emit-summary -o /dev/null | FileCheck %s
// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - \
// RUN:   | cir-opt --cir-bottleneck-report -o /dev/null | FileCheck %s --check-prefix=REPORT

// A function-pointer array nested in a record loads through
// get_element(get_member(@table)); both analyses must follow that chain.

typedef int (*op_t)(int, int);

int add(int a, int b);
int sub(int a, int b);

struct table {
  int count;
  op_t ops[2];
};

static struct table t = {2, {add, sub}};

int dispatch(int i, int a, int b) { return t.ops[i](a, b); }

// CHECK: "caller": "dispatch"
// CHECK: "resolved": true
// CHECK: "targets_complete": true
// CHECK: "targets_exact": true
// CHECK: "targets": [
// CHECK-NEXT: "add"
// CHECK-NEXT: "sub"

// REPORT: "name": "dispatch"
// REPORT: "resolved_indirect_calls": 1
// REPORT: "unresolved_indirect_calls": 0
// REPORT: "indirect_targets": [
// REPORT-NEXT: "add"
// REPORT-NEXT: "sub"
