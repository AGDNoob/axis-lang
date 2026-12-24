/* Benchmark 7: Small Functions
   Tests: calls of very small functions (inlining), % by a constant
   60 million iterations with two calls each */
#include <stdint.h>
#include <stdio.h>

int32_t clamp(int32_t n, int32_t lo, int32_t hi) {
    if (n < lo) return lo;
    if (n > hi) return hi;
    return n;
}

int32_t mix(int32_t a, int32_t b) {
    return (a * 31 + b) % 65537;
}

int main(void) {
    int32_t h = 1;
    for (int32_t i = 0; i < 60000000; i++)
        h = mix(h, clamp(i, 100, 50000));
    printf("%d\n", h);
    return 0;
}
