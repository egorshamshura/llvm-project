#include "stages.h"
uint32_t run_pipeline(uint32_t iters, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;
  for (uint32_t i = 0; i < iters; ++i) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    uint32_t x = stage1((uint32_t)state);
    x = stage2(x); x = stage3(x); x = stage4(x);
    checksum = (checksum ^ x) * 0x9e3779b1u + i;
    checksum = (checksum << 5) | (checksum >> 27);
  }
  return checksum;
}
