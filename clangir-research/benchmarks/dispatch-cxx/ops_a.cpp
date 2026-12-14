#include "dispatch.h"

uint32_t Op::apply(uint32_t a, uint32_t b) const { return a ^ b; }

uint32_t AddOp::apply(uint32_t a, uint32_t b) const {
  uint32_t value = a + b + 0x9e3779b9u;
  return value ^ (value >> 3);
}

uint32_t MulOp::apply(uint32_t a, uint32_t b) const {
  uint32_t value = a * (b | 1u) + 0x85ebca6bu;
  return value ^ (b >> 5);
}
