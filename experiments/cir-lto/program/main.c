/*
 * Deterministic driver for the 30-function corpus. It is compiled with the
 * native pipeline for the baseline and linked against CIR-derived objects for
 * the optimized build. Both executables must print the same checksum.
 *
 * support_dispatch() is deliberately not called: it dispatches through the
 * zero-initialized support_slot and would call a null pointer.
 */

#include <stdio.h>

#include "corpus.h"

/* The corpus only declares ext_clamp; the driver provides its definition so
 * the executables can link without a library. */
int ext_clamp(int value, int lo, int hi) {
  if (value < lo)
    return lo;
  if (value > hi)
    return hi;
  return value;
}

static unsigned mix(unsigned hash, int value) {
  return hash * 31u + (unsigned)value;
}

int main(void) {
  unsigned h = 0;

  h = mix(h, local_table_dispatch(0, 5, 7));
  h = mix(h, local_table_dispatch(1, 5, 7));
  h = mix(h, local_table_dispatch(2, 5, 7));
  h = mix(h, chooser_dispatch(0, 5, 7));
  h = mix(h, chooser_dispatch(1, 5, 7));
  h = mix(h, arith_wrapper(5, 7));

  h = mix(h, dispatch_exported(0, 5, 7));
  h = mix(h, dispatch_exported(1, 5, 7));
  h = mix(h, dispatch_struct(0, 5, 7));
  h = mix(h, dispatch_struct(1, 5, 7));
  h = mix(h, dispatch_via_local_copy(0, 5, 7));
  h = mix(h, dispatch_via_local_copy(1, 5, 7));
  h = mix(h, dispatch_local_static(0, 5, 7));
  h = mix(h, dispatch_local_static(1, 5, 7));
  h = mix(h, tables_driver(0, 5, 7));
  h = mix(h, pick_op(0)(5, 7));

  h = mix(h, local_callback(0, 5));
  h = mix(h, local_callback(1, 5));
  h = mix(h, callback_table_local(0, 5));
  h = mix(h, callback_table_local(1, 5));
  h = mix(h, app_apply_unary(5));

  h = mix(h, app_call_small(5));
  h = mix(h, app_call_large(5));
  h = mix(h, app_addr_taken(5));
  h = mix(h, app_make_unary(5));
  h = mix(h, app_table_dispatch(0, 5, 7));
  h = mix(h, app_table_dispatch(1, 5, 7));

  h = mix(h, support_local_ptr(5, 7));
  h = mix(h, support_apply_direct(5));

  printf("%u\n", h);
  return 0;
}
