// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -O2 -fclangir -emit-cir %s -o %t.cir
// RUN: cir-opt %t.cir --cir-emit-summary='output=%t.json' -o /dev/null
// RUN: FileCheck %s --input-file=%t.json

// A union initializer only carries the initialized member. The remaining
// members have no ConstRecordAttr entry; the summary must treat those null
// attributes as non-function-pointer slots instead of dereferencing them.

union U {
  long l;
  double d;
};

union U u = {1};
int read_u(void) { return u.l; }

// CHECK: "name": "read_u"
// CHECK: "name": "u"
// CHECK: "constant": false
// CHECK: "has_initializer": true
// CHECK: "initializer_kind": "const_record"
