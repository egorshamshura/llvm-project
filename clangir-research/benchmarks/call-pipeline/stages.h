#include <stdint.h>
uint32_t stage1(uint32_t x);
uint32_t stage2(uint32_t x);
uint32_t stage3(uint32_t x);
uint32_t stage4(uint32_t x);
uint32_t run_pipeline(uint32_t iters, uint64_t seed);
