// RUN: split-file %s %t
// RUN: %clang -O2 -fclangir-lto -c %t/dep.c -o %t/dep.o
// RUN: %clang -O2 -fclangir-lto -c %t/main.c -o %t/main.o
// RUN: %clang -O2 -fclangir-lto -fclangir-lto-import -fclangir-lto-out-dir=%t/out -fclangir-lto-report=%t/report.json %t/dep.o %t/main.o -o %t/prog
// RUN: %t/prog | FileCheck %s --check-prefix=OUTPUT
// RUN: FileCheck %s --check-prefix=REPORT --input-file=%t/report.json
// RUN: FileCheck %s --check-prefix=IMPORTED --input-file=%t/out/main/import/main.json
// RUN: %clang -O0 -fclangir-lto=thin -fclangir-lto-import %t/dep.c %t/main.c -o %t/prog2
// RUN: %t/prog2 | FileCheck %s --check-prefix=OUTPUT

// OUTPUT: 5
// REPORT: "schema": "cir-lto-driver"
// REPORT: "import_enabled": true
// REPORT: "modules":
// IMPORTED: "redirected_calls": 1

//--- dep.c
int add(int a, int b) { return a + b; }

//--- main.c
extern int add(int, int);
extern int printf(const char *, ...);

int main(void) {
  printf("%d\n", add(2, 3));
  return 0;
}
