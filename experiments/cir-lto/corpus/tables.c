#include "corpus.h"

/*
 * External function-pointer table. It is visible from other TUs, and its
 * initializer names `add` and `sub`, both defined in arith.c.
 */
binop_fn exported_table[2] = {add, sub};

/*
 * Struct member table. This is a known gap: the summary resolver only follows
 * `get_element` of a global directly, not `get_member` of a global, so calls
 * through this table stay unresolved.
 */
static struct dispatch_table dt = {2, {mul, sub}};

/* 7. Call through the exported table. Targets are known per TU. */
int dispatch_exported(int i, int a, int b) { return exported_table[i](a, b); }

/* 8. Call through a struct member table: expected to stay unresolved. */
int dispatch_struct(int i, int a, int b) { return dt.ops[i](a, b); }

/* 9. Copy the table element into a local slot, then call through the slot. */
int dispatch_via_local_copy(int i, int a, int b) {
  binop_fn f = exported_table[i];
  return f(a, b);
}

/* 10. Return a function pointer from the exported table (no indirect call). */
binop_fn pick_op(int i) { return exported_table[i]; }

/* 11. Function-pointer table with internal linkage. */
int dispatch_local_static(int i, int a, int b) {
  static binop_fn local_ops[2] = {mul, add};
  return local_ops[i](a, b);
}

/* 12. Four direct calls, all resolved inside this TU. */
int tables_driver(int i, int a, int b) {
  return dispatch_exported(i, a, b) + dispatch_struct(i, a, b) +
         dispatch_via_local_copy(i, a, b) + dispatch_local_static(i, a, b);
}
