// RUN: %clang -### -O2 -fclangir-lto -c %s 2>&1 | FileCheck %s --check-prefix=COMPILE
// RUN: %clang -### -O2 -fclangir-lto %s -o %t 2>&1 | FileCheck %s --check-prefix=LINK
// RUN: %clang -### -O2 -fclangir-lto=thin -fclangir-lto-import -Xclangir-lto --import-mode=all -fclangir-lto-out-dir=%t/out -fclangir-lto-report=%t/report.json %s -o %t 2>&1 | FileCheck %s --check-prefix=LINK
// RUN: not %clang -fclangir-lto=full -c %s 2>&1 | FileCheck %s --check-prefix=INVALID

// COMPILE: "-cc1"
// COMPILE-SAME: "-fclangir"
// COMPILE-SAME: "-emit-cir-bc"
// COMPILE-SAME: "-x" "c"

// LINK: cir-lto
// LINK-SAME: "--emit-objects-only"
// LINK-SAME: "--clang-flag" "--target=
// LINK-SAME: "--clang-flag" "-O2"
// LINK: "--object-output"
// LINK-SAME: "{{.*}}.o"
// LINK: "/usr/bin/ld"{{.*}} "-o" "{{.*}}"

// INVALID: error: invalid value 'full' in '-fclangir-lto=full'

int f(int x) { return x + 1; }
