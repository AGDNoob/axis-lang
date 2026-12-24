/* Benchmark 10: Matrix Multiplication
   Tests: arrays in arrays, three nested loops, multiply and add
   40 products of 120 x 120 matrices */
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int32_t a[120][120], b[120][120], c[120][120];
    for (int32_t i = 0; i < 120; i++) {
        for (int32_t j = 0; j < 120; j++) {
            a[i][j] = (i * 7 + j * 3) % 19 - 9;
            b[i][j] = (i * 5 + j * 11) % 23 - 11;
        }
    }
    for (int32_t round = 0; round < 40; round++) {
        for (int32_t i = 0; i < 120; i++) {
            for (int32_t j = 0; j < 120; j++) {
                int32_t sum = 0;
                for (int32_t k = 0; k < 120; k++)
                    sum = sum + a[i][k] * b[k][j];
                c[i][j] = sum;
            }
        }
        /* the next product depends on this one */
        for (int32_t i = 0; i < 120; i++)
            a[i][round] = c[round][i] & 15;
    }
    uint32_t check = 0;
    for (int32_t i = 0; i < 120; i++)
        for (int32_t j = 0; j < 120; j++)
            check = check * 31 + (uint32_t)c[i][j];
    printf("%d\n", (int32_t)check);
    return 0;
}
