#ifndef CIR_EXPERIMENT_CORPUS_H
#define CIR_EXPERIMENT_CORPUS_H

/*
 * Shared declarations for the 30-function CIR cross-module experiment corpus.
 *
 * The corpus deliberately uses only plain C constructs so that it compiles with
 * `clang -cc1 -fclangir -emit-cir` without pulling in system headers.
 */

typedef int (*binop_fn)(int, int);
typedef int (*unary_fn)(int);

struct point {
  int x;
  int y;
};

struct op_entry {
  const char *name;
  binop_fn fn;
};

struct dispatch_table {
  int count;
  binop_fn ops[2];
};

struct node {
  int value;
  struct node *next;
};

/* Defined in arith.c. `mul` is a weak definition. */
int add(int a, int b);
int sub(int a, int b);
__attribute__((weak)) int mul(int a, int b);

/* Defined in callbacks.c. */
int id(int x);
int neg(int x);
int apply_unary(unary_fn f, int x);
unary_fn make_unary(int which);

/* Defined in support.c. */
int foo_small(int x);
int foo_large(int x);
int foo_addr(int x);

/* Defined in tables.c, consumed from app.c. */
extern binop_fn exported_table[2];
binop_fn pick_op(int i);
int dispatch_exported(int i, int a, int b);
int dispatch_struct(int i, int a, int b);
int dispatch_via_local_copy(int i, int a, int b);
int dispatch_local_static(int i, int a, int b);
int tables_driver(int i, int a, int b);

/* Defined in arith.c. */
int local_table_dispatch(int i, int a, int b);
int chooser_dispatch(int use_sub, int a, int b);
int arith_wrapper(int a, int b);

/* Defined in callbacks.c. */
int local_callback(int use_neg, int x);
int callback_table_local(int i, int x);

/* Defined in app.c. */
int app_table_dispatch(int i, int a, int b);
int app_call_small(int x);
int app_call_large(int x);
int app_addr_taken(int x);
int app_make_unary(int x);
int app_apply_unary(int x);

/* Defined in support.c. */
int support_apply_direct(int x);
int support_local_ptr(int a, int b);

/* Defined in support.c as a zero-initialized hidden function pointer. */
extern __attribute__((visibility("hidden"))) binop_fn support_slot;

/* External library-like function: never defined anywhere in the corpus. */
extern int ext_clamp(int value, int lo, int hi);

#endif /* CIR_EXPERIMENT_CORPUS_H */
