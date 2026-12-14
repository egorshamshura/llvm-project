#include "stages.h"
uint32_t stage1(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; return x + 0x9e3779b9u; }
