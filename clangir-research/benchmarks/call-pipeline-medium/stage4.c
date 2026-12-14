#include "stages.h"
uint32_t stage4(uint32_t x) { x ^= x >> 11; x += x << 3; x ^= x >> 5; return x * 0x27d4eb2fu; }
