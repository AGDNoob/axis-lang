/* Benchmark 16: Minimum, Maximum and Clamp
   Tests: small functions with comparisons in a loop over an array (conditional moves)
   10000 passes over 8000 numbers */
#include <stdint.h>
#include <stdio.h>

int32_t min(int32_t a, int32_t b) {
    if (a < b) return a;
    return b;
}

int32_t max(int32_t a, int32_t b) {
    if (a > b) return a;
    return b;
}

int32_t clamp(int32_t n, int32_t lo, int32_t hi) {
    return max(lo, min(n, hi));
}

int main(void) {
    int32_t a[8000];
    int32_t x = 4711;
    for (int32_t i = 0; i < 8000; i++) {
        x = (x * 1103 + 12345) % 1000003;
        a[i] = x - 500000;
    }
    int32_t total = 0;
    for (int32_t round = 0; round < 10000; round++) {
        int32_t lowest = INT32_MAX, highest = INT32_MIN;
        uint32_t sum = 0;
        for (int32_t i = 0; i < 8000; i++) {
            int32_t v = a[i];
            lowest = min(lowest, v);
            highest = max(highest, v);
            sum = sum + (uint32_t)clamp(v, -300000, round * 30);
        }
        total = total ^ (int32_t)(sum + (uint32_t)lowest + (uint32_t)highest);
        a[round % 8000] = total % 500000;
    }
    printf("%d\n", total);
    return 0;
}
