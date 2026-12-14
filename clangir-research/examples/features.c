#include <stdint.h>

struct Pair { int x; int y; };
int sum_pair(const struct Pair *p) { return p->x + p->y; }

void saxpy(int n, float * restrict a, const float * restrict b, float k) {
  for (int i = 0; i < n; ++i)
    a[i] += k * b[i];
}

typedef int (*binop_t)(int, int);
static int add(int a, int b) { return a + b; }
static int sub(int a, int b) { return a - b; }
static binop_t ops[2] = { add, sub };
int dispatch(int i, int a, int b) { return ops[i](a, b); }

_Alignas(64) static float aligned_buf[16];
void fill_aligned(void) { for (int i = 0; i < 16; ++i) aligned_buf[i] = (float)i; }

unsigned wrap(unsigned x) { return x + 1 < x; }
