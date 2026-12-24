/* Benchmark 11: N-Queens
   Tests: recursion with small arrays as update parameters, array reads in conditions
   All solutions for 11 x 11 and 12 x 12 boards */
#include <stdint.h>
#include <stdio.h>

int32_t place(int32_t row, int32_t n, int32_t *cols, int32_t *up, int32_t *down) {
    if (row == n) return 1;
    int32_t count = 0;
    for (int32_t col = 0; col < n; col++) {
        if (cols[col] == 0 && up[row + col] == 0 && down[row - col + n - 1] == 0) {
            cols[col] = 1;
            up[row + col] = 1;
            down[row - col + n - 1] = 1;
            count = count + place(row + 1, n, cols, up, down);
            cols[col] = 0;
            up[row + col] = 0;
            down[row - col + n - 1] = 0;
        }
    }
    return count;
}

int main(void) {
    int32_t cols[12] = {0}, up[23] = {0}, down[23] = {0};
    for (int32_t n = 11; n <= 12; n++)
        printf("%d\n", place(0, n, cols, up, down));
    return 0;
}
