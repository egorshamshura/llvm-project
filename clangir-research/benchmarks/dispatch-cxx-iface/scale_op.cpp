#include "iface.h"

uint32_t ScaleOp::apply(uint32_t a, uint32_t b) const {
  uint32_t value = a * (b | 1u) + 0x9e3779b9u;
  value ^= value >> 13;
  return value ^ b;
}

extern "C" void __cxa_pure_virtual() { __builtin_trap(); }
