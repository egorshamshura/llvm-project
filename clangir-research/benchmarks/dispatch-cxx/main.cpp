#include "dispatch.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
  uint32_t iterations = 200000000u;
  uint64_t seed = 0x9e3779b97f4a7c15ull;
  if (argc > 1)
    iterations = (uint32_t)strtoul(argv[1], 0, 10);
  if (argc > 2)
    seed = strtoull(argv[2], 0, 16);

  AddOp add;
  MulOp mul;
  XorOp xors;
  RotOp rot;
  const Op *ops[4] = {&add, &mul, &xors, &rot};

  uint32_t checksum = run_ops(ops, iterations, seed);
  printf("%" PRIu32 " %08" PRIx32 "\n", iterations, checksum);
  return 0;
}
