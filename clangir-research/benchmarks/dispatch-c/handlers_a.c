#include "dispatch.h"

uint32_t dispatch_add(const struct dispatch_event *event) {
  uint32_t value = event->a + event->b + event->salt;
  return value ^ (value >> 3);
}

uint32_t dispatch_mul(const struct dispatch_event *event) {
  uint32_t value = event->a * (event->b | 1u) + event->salt;
  return value ^ (event->b >> 5);
}

uint32_t dispatch_xor(const struct dispatch_event *event) {
  uint32_t value = (event->a ^ event->b) + event->salt;
  return value + (value << 1);
}

uint32_t dispatch_rot(const struct dispatch_event *event) {
  uint32_t shift = event->b & 31u;
  uint32_t value = event->a + event->salt;
  return ((value << shift) | (value >> ((32u - shift) & 31u))) ^ event->b;
}
