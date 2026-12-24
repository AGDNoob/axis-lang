/* Benchmark 9: Collatz Sequences
   Tests: i64 arithmetic, % 2 and / 2, unpredictable branches
   The longest sequence of all start values below 1 million */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int64_t best = 0;
    for (int64_t n = 1; n < 1000000; n++) {
        int64_t x = n, c = 0;
        while (x != 1) {
            if (x % 2 == 0) x = x / 2;
            else x = x * 3 + 1;
            c++;
        }
        if (c > best) best = c;
    }
    printf("%" PRId64 "\n", best);
    return 0;
}
