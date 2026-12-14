#include "corpus.h"

/* 13 */
int id(int x) { return x; }

/* 14 */
int neg(int x) { return -x; }

/*
 * 15. Call through a function-pointer parameter. Semantically the callee is
 *     unknown inside this function: a negative control.
 */
int apply_unary(unary_fn f, int x) { return f(x); }

/*
 * 16. Local slot assigned both `neg` and `id`; the union is resolved.
 */
int local_callback(int use_neg, int x) {
  unary_fn f;
  if (use_neg)
    f = neg;
  else
    f = id;
  return f(x);
}

/* 17. Static table dispatch inside one TU. */
int callback_table_local(int i, int x) {
  static unary_fn table[2] = {id, neg};
  return table[i](x);
}

/*
 * 18. Return a function pointer chosen from two known functions. Callers in
 *     other TUs cannot resolve a call through the returned value.
 */
unary_fn make_unary(int which) { return which ? neg : id; }
