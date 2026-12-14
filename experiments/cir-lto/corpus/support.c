#include "corpus.h"

/* Zero-initialized hidden function pointer; callers cannot recover a target. */
__attribute__((visibility("hidden"))) binop_fn support_slot;

/*
 * Internal global used by foo_small. Importing foo_small into another module
 * must also import and rename this symbol; it is deliberately non-constant to
 * exercise the closure's write/escape facts.
 */
static int small_bias = 1;

/* 19. Small cross-module inline candidate with an internal dependency. */
int foo_small(int x) { return x + small_bias; }

/* 20. Cross-module call target that is deliberately too large to inline. It
 * is hidden but referenced from app.c, so internalization must reject it. */
__attribute__((visibility("hidden"))) int foo_large(int x) {
  int acc = x;
  for (int i = 0; i < 8; ++i) {
    acc = acc * 3 + i;
    acc ^= acc >> 2;
    if (acc & 1)
      acc += 7;
    else
      acc -= 5;
  }
  return acc;
}

/* 21. Address-taken through app_addr_taken; must not become an inline candidate. */
int foo_addr(int x) { return x - 1; }

/* 22. Call through a zero-initialized global slot: unresolved. Hidden, so it
 * is eligible for internalization. */
__attribute__((visibility("hidden"))) int support_dispatch(int a, int b) {
  return support_slot(a, b);
}

/* 23. Direct calls: two intra-TU and one external declaration. */
int support_apply_direct(int x) {
  int s = foo_small(x);
  int l = foo_large(x);
  return ext_clamp(s + l, 0, 100);
}

/* 24. Local slot initialized directly from the address of `add`. */
int support_local_ptr(int a, int b) {
  binop_fn f = add;
  return f(a, b);
}
