#include "stages.h"
uint32_t stage3(uint32_t x) { if (x & 1u) x = x * 3u + 7u; else x = x ^ (x >> 7); return x + (x << 5); }
