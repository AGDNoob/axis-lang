/* Benchmark 5: Sieve of Eratosthenes
   Tests: array writes in simple loops, steps larger than 1
   1500 sieves of 20000 numbers */
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int32_t s[20000];
    int32_t total = 0;
    for (int32_t r = 0; r < 1500; r++) {
        for (int32_t i = 0; i < 20000; i++)
            s[i] = 1;
        for (int32_t p = 2; p * p < 20000; p++) {
            if (s[p] == 1) {
                for (int32_t k = p * p; k < 20000; k += p)
                    s[k] = 0;
            }
        }
        total = total + s[19997] + s[r];
    }
    printf("%d\n", total);
    return 0;
}
