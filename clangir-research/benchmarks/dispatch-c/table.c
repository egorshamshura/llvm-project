#include "dispatch.h"

const dispatch_fn dispatch_table[DISPATCH_KINDS] = {
    dispatch_add,
    dispatch_mul,
    dispatch_xor,
    dispatch_rot,
    dispatch_mix,
    dispatch_avg,
    dispatch_pick,
    dispatch_hash,
};
