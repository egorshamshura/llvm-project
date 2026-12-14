#ifndef DISPATCH_H
#define DISPATCH_H

#include <stdint.h>

struct dispatch_event {
  uint32_t kind;
  uint32_t a;
  uint32_t b;
  uint32_t salt;
};

typedef uint32_t (*dispatch_fn)(const struct dispatch_event *event);

#define DISPATCH_KINDS 8

extern const dispatch_fn dispatch_table[DISPATCH_KINDS];

uint32_t dispatch_add(const struct dispatch_event *event);
uint32_t dispatch_mul(const struct dispatch_event *event);
uint32_t dispatch_xor(const struct dispatch_event *event);
uint32_t dispatch_rot(const struct dispatch_event *event);
uint32_t dispatch_mix(const struct dispatch_event *event);
uint32_t dispatch_avg(const struct dispatch_event *event);
uint32_t dispatch_pick(const struct dispatch_event *event);
uint32_t dispatch_hash(const struct dispatch_event *event);

uint32_t dispatch_run(uint64_t iterations, uint64_t seed);

#endif
