#include "dispatch.h"

uint32_t XorOp::apply(uint32_t a, uint32_t b) const {
  uint32_t value = (a ^ b) + 0xc2b2ae35u;
  return value + (value << 1);
}

uint32_t RotOp::apply(uint32_t a, uint32_t b) const {
  uint32_t shift = b & 31u;
  uint32_t value = a + 0x27d4eb2fu;
  return ((value << shift) | (value >> ((32u - shift) & 31u))) ^ b;
}
