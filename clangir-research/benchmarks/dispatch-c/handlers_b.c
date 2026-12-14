#include "dispatch.h"

uint32_t dispatch_mix(const struct dispatch_event *event) {
  uint32_t value = event->a * 0x9e3779b1u;
  value += event->b ^ (event->b >> 16);
  return value ^ event->salt;
}

uint32_t dispatch_avg(const struct dispatch_event *event) {
  uint32_t value = (event->a & event->b) + ((event->a ^ event->b) >> 1);
  return value + event->salt;
}

uint32_t dispatch_pick(const struct dispatch_event *event) {
  uint32_t value = event->a < event->b ? event->a : event->b;
  value ^= event->salt;
  return value + (value >> 7);
}

uint32_t dispatch_hash(const struct dispatch_event *event) {
  uint32_t value = event->a ^ (event->salt + 0x85ebca6bu);
  value ^= value >> 16;
  value *= 0x7feb352du;
  value ^= value >> 15;
  value *= 0x846ca68bu;
  return value ^ event->b;
}
