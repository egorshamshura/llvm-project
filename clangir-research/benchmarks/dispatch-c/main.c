#include "dispatch.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
  uint64_t iterations = 200000000ull;
  uint64_t seed = 0x9e3779b97f4a7c15ull;
  if (argc > 1)
    iterations = strtoull(argv[1], 0, 10);
  if (argc > 2)
    seed = strtoull(argv[2], 0, 16);

  uint32_t checksum = dispatch_run(iterations, seed);
  printf("%" PRIu64 " %08" PRIx32 "\n", iterations, checksum);
  return 0;
}
