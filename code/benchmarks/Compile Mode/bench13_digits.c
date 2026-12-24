/* Benchmark 13: Digit Sums
   Tests: % 10 and / 10 with i64 and u32
   The digits of 3 million numbers of both types */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

int64_t digit_sum_i64(int64_t n) {
    int64_t rest = n, sum = 0;
    while (rest != 0) {
        sum = sum + rest % 10;
        rest = rest / 10;
    }
    return sum;
}

uint32_t digit_sum_u32(uint32_t n) {
    uint32_t rest = n, sum = 0;
    while (rest > 0) {
        sum = sum + rest % 10;
        rest = rest / 10;
    }
    return sum;
}

int main(void) {
    uint64_t total = 0;
    for (int64_t n = -30000000000; n < 30000000000; n += 20011)
        total = total * 3 + (uint64_t)digit_sum_i64(n);
    printf("%" PRId64 "\n", (int64_t)total);
    uint32_t sum = 0, m = 5;
    for (int32_t i = 0; i < 3000000; i++) {
        sum = sum ^ (digit_sum_u32(m) + m);
        m = m + 1429;
    }
    printf("%" PRIu32 "\n", sum);
    return 0;
}
