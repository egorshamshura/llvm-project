#include <stdint.h>

uint32_t run_logical(uint32_t iterations, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;

  for (uint32_t i = 0; i < iterations; ++i) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;

    uint32_t x = (uint32_t)state;
    uint32_t y = (uint32_t)(state >> 32);
    uint32_t bucket = (x ^ y) % 100u;
    uint32_t result;
    if (bucket < 90u || (bucket < 97u && (bucket & 1u)))
      result = bucket * 3u + x;
    else
      result = bucket * 5u + y;
    checksum = (checksum ^ result) * 0x9e3779b1u + i;
    checksum = (checksum << 5) | (checksum >> 27);
  }

  return checksum;
}
