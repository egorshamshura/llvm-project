#include "corpus.h"

/* 1 */
int add(int a, int b) { return a + b; }

/* 2 */
int sub(int a, int b) { return a - b; }

/* 3 */
int mul(int a, int b) { return a * b; }

/*
 * 4. Intra-TU table dispatch. The table is a static global; its initializer
 *    names every target directly.
 */
int local_table_dispatch(int i, int a, int b) {
  static binop_fn table[3] = {add, sub, mul};
  return table[i](a, b);
}

/*
 * 5. Local slot dispatch. Both stores into the alloca are visible, so the
 *    target set is the union {add, sub}.
 */
int chooser_dispatch(int use_sub, int a, int b) {
  binop_fn f;
  if (use_sub)
    f = sub;
  else
    f = add;
  return f(a, b);
}

/* 6. Two plain direct calls, both resolved inside this TU. */
int arith_wrapper(int a, int b) { return add(a, b) + sub(a, b); }
