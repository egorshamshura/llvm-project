#include "dispatch.h"

uint32_t dispatch_run(uint64_t iterations, uint64_t seed) {
  uint64_t state = seed ? seed : 1;
  uint32_t checksum = 0x243f6a88u;

  for (uint64_t index = 0; index < iterations; ++index) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;

    struct dispatch_event event;
    event.kind = (uint32_t)(state >> 32) & (DISPATCH_KINDS - 1u);
    event.a = (uint32_t)state;
    event.b = (uint32_t)(state >> 21) ^ (uint32_t)index;
    event.salt = checksum;

    checksum ^= dispatch_table[event.kind](&event);
    checksum = (checksum << 5) | (checksum >> 27);
  }

  return checksum;
}
