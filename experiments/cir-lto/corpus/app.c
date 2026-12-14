#include "corpus.h"

/* 25. Call through a table declared in this TU, defined in tables.c. */
int app_table_dispatch(int i, int a, int b) { return exported_table[i](a, b); }

/* 26. Cross-module direct call to a small definition. */
int app_call_small(int x) { return foo_small(x); }

/* 27. Cross-module direct call to a large definition. */
int app_call_large(int x) { return foo_large(x); }

/*
 * 28. The address of foo_addr is taken here, so the direct call must not be
 *     offered as an inline candidate; the indirect call resolves to foo_addr.
 */
int app_addr_taken(int x) {
  int (*p)(int) = foo_addr;
  return p(x) + foo_addr(x);
}

/*
 * 29. The function pointer comes back from a call, so neither the per-TU
 *     summary nor the index can resolve the indirect call.
 */
int app_make_unary(int x) {
  unary_fn f = make_unary(1);
  return f(x);
}

/* 30. Direct cross-module call that passes a function pointer as an argument. */
int app_apply_unary(int x) { return apply_unary(neg, x); }
