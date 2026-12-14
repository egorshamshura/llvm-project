// RUN: split-file %s %t
// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %t/dep.c -o %t/dep.cir
// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %t/main.c -o %t/main.cir
// RUN: cir-lto %t/dep.cir %t/main.cir --out-dir %t/out -o %t/bin --import \
// RUN:   --link-arg -no-pie --jobs 2 --cache-dir %t/cache --report %t/first.json
// RUN: %t/bin | FileCheck %s --check-prefix=OUTPUT
// RUN: cir-lto %t/dep.cir %t/main.cir --out-dir %t/out2 -o %t/bin2 --import \
// RUN:   --link-arg -no-pie --jobs 2 --cache-dir %t/cache --report %t/second.json
// RUN: %t/bin2 | FileCheck %s --check-prefix=OUTPUT
// RUN: FileCheck %s --input-file=%t/second.json

// The driver builds an index over both CIR modules, imports `add` into main,
// inlines it, lowers both modules and links. A second run with the same cache
// must reuse all summaries and both objects.

// OUTPUT: 5
// CHECK: "import_enabled": true
// CHECK: "jobs": 2
// CHECK: "summary_misses": 0
// CHECK: "object_hits": 2
// CHECK: "object_misses": 0

//--- dep.c
int add(int a, int b) { return a + b; }

//--- main.c
extern int add(int, int);
extern int printf(const char *, ...);

int main(void) {
  printf("%d\n", add(2, 3));
  return 0;
}
