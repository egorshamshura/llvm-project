#include "stages.h"
uint32_t stage2(uint32_t x) { x += 0x85ebca6bu; x = (x << 13) | (x >> 19); x *= 0xc2b2ae35u; return x ^ (x >> 16); }
