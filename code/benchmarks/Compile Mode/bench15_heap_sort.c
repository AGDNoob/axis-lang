/* Benchmark 15: Heap Sort
   Tests: jumping array accesses, conditions with array elements, loops with stop
   60 sorts of 20000 numbers */
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int32_t a[20000];
    uint32_t x = 1, check = 0;
    for (int32_t round = 0; round < 60; round++) {
        for (int32_t i = 0; i < 20000; i++) {
            x = x * 1664525u + 1013904223u;
            a[i] = (int32_t)(x >> 8);
        }
        /* first build the heap, then take the largest number out again and again */
        int32_t start = 10000, end = 20000;
        while (end > 1) {
            int32_t value;
            if (start > 0) {
                start = start - 1;
                value = a[start];
            } else {
                end = end - 1;
                value = a[end];
                a[end] = a[0];
            }
            int32_t hole = start, child = start * 2 + 1;
            while (child < end) {
                if (child + 1 < end && a[child + 1] > a[child])
                    child = child + 1;
                if (a[child] <= value) break;
                a[hole] = a[child];
                hole = child;
                child = child * 2 + 1;
            }
            a[hole] = value;
        }
        for (int32_t i = 1; i < 20000; i++) {
            if (a[i - 1] > a[i]) {
                printf("not sorted\n");
                return 1;
            }
        }
        check = check * 31 + (uint32_t)a[round * 300];
    }
    printf("%d\n", (int32_t)check);
    return 0;
}
