/* Benchmark 6: Bubble Sort
   Tests: neighbouring array elements, compare and swap, unpredictable branches
   12 sorts of 3000 numbers */
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int32_t a[3000];
    int32_t sum = 0;
    for (int32_t r = 0; r < 12; r++) {
        int32_t x = 12345 + r;
        for (int32_t i = 0; i < 3000; i++) {
            x = (x * 1103 + 12345) % 1000003;
            a[i] = x;
        }
        for (int32_t i = 0; i < 2999; i++) {
            for (int32_t j = 0; j < 2999 - i; j++) {
                if (a[j] > a[j + 1]) {
                    int32_t t = a[j];
                    a[j] = a[j + 1];
                    a[j + 1] = t;
                }
            }
        }
        sum = sum + a[0] + a[1500];
    }
    printf("%d\n", sum);
    return 0;
}
