/* Benchmark 8: Array of Fields
   Tests: reading and writing members of fields in an array
   1.5 million steps for 64 bodies */
#include <stdint.h>
#include <stdio.h>

typedef struct { int32_t x, y, vx, vy; } Body;

int main(void) {
    Body b[64];
    for (int32_t i = 0; i < 64; i++) {
        b[i].x = i;
        b[i].y = i * 3;
        b[i].vx = i % 5 + 1;
        b[i].vy = i % 7 + 1;
    }
    for (int32_t s = 0; s < 1500000; s++) {
        for (int32_t i = 0; i < 64; i++) {
            b[i].x = (b[i].x + b[i].vx) & 1023;
            b[i].y = (b[i].y + b[i].vy) & 1023;
        }
    }
    printf("%d\n", b[7].x + b[63].y);
    return 0;
}
