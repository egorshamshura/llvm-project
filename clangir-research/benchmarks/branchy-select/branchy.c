#include "branchy.h"

uint32_t run_branchy(uint32_t iterations, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;

  for (uint32_t i = 0; i < iterations; ++i) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;

    uint32_t bucket = (uint32_t)(state >> 32) % 100u;
    uint32_t slot =
        bucket < 90u ? 0u : (bucket < 97u ? 1u : (bucket < 99u ? 2u : 3u));
    checksum = (checksum ^ slot) * 0x9e3779b1u + (uint32_t)state;
    checksum = (checksum << 5) | (checksum >> 27);
  }

  return checksum;
}
