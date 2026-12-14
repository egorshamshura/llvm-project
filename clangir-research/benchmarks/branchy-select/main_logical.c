#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

uint32_t run_logical(uint32_t iterations, uint64_t seed);

int main(int argc, char **argv) {
  uint32_t iterations = 1000000000u;
  uint64_t seed = 0x9e3779b97f4a7c15ull;
  if (argc > 1)
    iterations = (uint32_t)strtoul(argv[1], 0, 10);
  if (argc > 2)
    seed = strtoull(argv[2], 0, 16);

  printf("%" PRIu32 " %08" PRIx32 "\n", iterations,
         run_logical(iterations, seed));
  return 0;
}
