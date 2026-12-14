#include "skew.h"

uint32_t run_skew(const Op *const *ops, uint32_t iterations, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;

  for (uint32_t index = 0; index < iterations; ++index) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;

    uint32_t bucket = (uint32_t)(state >> 32) % 100u;
    uint32_t slot;
    if (bucket < 90u)
      slot = 0u;
    else if (bucket < 97u)
      slot = 1u;
    else if (bucket < 99u)
      slot = 2u;
    else
      slot = 3u;
    const Op &op = *ops[slot];
    uint32_t a = (uint32_t)state;
    uint32_t b = (uint32_t)(state >> 21) ^ index;
    checksum ^= op.apply(a, b);
    checksum = (checksum << 5) | (checksum >> 27);
  }

  return checksum;
}
