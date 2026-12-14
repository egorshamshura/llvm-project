#include "dispatch.h"

uint32_t run_ops(const Op *const *ops, uint32_t iterations, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;

  for (uint32_t index = 0; index < iterations; ++index) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;

    const Op &op = *ops[(uint32_t)(state >> 32) & 3u];
    uint32_t a = (uint32_t)state;
    uint32_t b = (uint32_t)(state >> 21) ^ index;
    checksum ^= op.apply(a, b);
    checksum = (checksum << 5) | (checksum >> 27);
  }

  return checksum;
}
