// RUN: %clang_cc1 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - \
// RUN:   | cir-opt --cir-emit-summary -o /dev/null | FileCheck %s

// vtables have a dedicated initializer attribute. The summary records each
// address point's function slots and marks the virtual call site with the
// static class and vtable slot, without claiming the target set is resolved.

class Base {
public:
  virtual int apply(int value) = 0;
};

class Impl : public Base {
public:
  int apply(int value) override;
};

int Impl::apply(int value) { return value + 1; }

int dispatch(Base *base, int value) { return base->apply(value); }

// CHECK: "name": "_ZTV4Impl"
// CHECK: "initializer_kind": "vtable"
// CHECK: "vtable_slots": [
// CHECK: "_ZN4Impl5applyEi"
// CHECK: "caller": "_Z8dispatchP4Basei"
// CHECK: "resolved": false
// CHECK: "virtual": true
// CHECK: "virtual_record": "Base"
// CHECK: "virtual_slot": 0
// CHECK: "virtual_fn_type": "!cir.func<(!cir.ptr<!cir.struct<class \"Base\" {data !cir.vptr}>>, !cir.int<s, 32>) -> !cir.int<s, 32>>"
