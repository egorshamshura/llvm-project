// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fgnuc-version=4.2.1 -fclangir -emit-cir %s -o - | FileCheck %s --check-prefix=GNUC
// RUN: %clang_cc1 -O2 -triple x86_64-unknown-linux-gnu -fclangir -emit-cir %s -o - | FileCheck %s --check-prefix=NOGNUC

// The driver normally passes -fgnuc-version. Without it __GNUC__ is not
// defined, so GNU-gated always_inline macros expand to plain static inline.
// lz4 depends on this distinction for LZ4_FORCE_INLINE.

#ifdef __GNUC__
#define FORCE_INLINE static inline __attribute__((always_inline))
#else
#define FORCE_INLINE static inline
#endif

FORCE_INLINE int add(int a, int b) { return a + b; }

int call_add(int a, int b) { return add(a, b); }

// GNUC: cir.func always_inline
// GNUC-SAME: @add(
// NOGNUC: cir.func inline_hint
// NOGNUC-SAME: @add(
