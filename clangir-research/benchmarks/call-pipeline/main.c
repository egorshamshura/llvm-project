#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
uint32_t run_pipeline(uint32_t, uint64_t);
int main(int argc, char **argv) {
  uint32_t iters = argc > 1 ? (uint32_t)strtoul(argv[1],0,10) : 1000000000u;
  uint64_t seed = argc > 2 ? strtoull(argv[2],0,16) : 0x9e3779b97f4a7c15ull;
  printf("%u %08x\n", iters, run_pipeline(iters, seed));
  return 0;
}
