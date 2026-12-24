/* Benchmark 19: Many Live Values
   Tests: a function with 16 variables in use at the same time (more than registers)
   300000 blocks of the ChaCha20 cipher */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

uint32_t block(uint32_t counter, uint32_t key) {
    uint32_t x0 = 1634760805;
    uint32_t x1 = 857760878;
    uint32_t x2 = 2036477234;
    uint32_t x3 = 1797285236;
    uint32_t x4 = key + 1;
    uint32_t x5 = key + 22;
    uint32_t x6 = key + 333;
    uint32_t x7 = key + 4444;
    uint32_t x8 = key + 55555;
    uint32_t x9 = key + 666666;
    uint32_t x10 = key + 7777777;
    uint32_t x11 = key + 88888888;
    uint32_t x12 = counter;
    uint32_t x13 = 0;
    uint32_t x14 = 0;
    uint32_t x15 = 0;
    for (int32_t round = 0; round < 10; round++) {
        x0 = x0 + x4;
        x12 = x12 ^ x0;
        x12 = (x12 << 16) | (x12 >> 16);
        x8 = x8 + x12;
        x4 = x4 ^ x8;
        x4 = (x4 << 12) | (x4 >> 20);
        x0 = x0 + x4;
        x12 = x12 ^ x0;
        x12 = (x12 << 8) | (x12 >> 24);
        x8 = x8 + x12;
        x4 = x4 ^ x8;
        x4 = (x4 << 7) | (x4 >> 25);
        x1 = x1 + x5;
        x13 = x13 ^ x1;
        x13 = (x13 << 16) | (x13 >> 16);
        x9 = x9 + x13;
        x5 = x5 ^ x9;
        x5 = (x5 << 12) | (x5 >> 20);
        x1 = x1 + x5;
        x13 = x13 ^ x1;
        x13 = (x13 << 8) | (x13 >> 24);
        x9 = x9 + x13;
        x5 = x5 ^ x9;
        x5 = (x5 << 7) | (x5 >> 25);
        x2 = x2 + x6;
        x14 = x14 ^ x2;
        x14 = (x14 << 16) | (x14 >> 16);
        x10 = x10 + x14;
        x6 = x6 ^ x10;
        x6 = (x6 << 12) | (x6 >> 20);
        x2 = x2 + x6;
        x14 = x14 ^ x2;
        x14 = (x14 << 8) | (x14 >> 24);
        x10 = x10 + x14;
        x6 = x6 ^ x10;
        x6 = (x6 << 7) | (x6 >> 25);
        x3 = x3 + x7;
        x15 = x15 ^ x3;
        x15 = (x15 << 16) | (x15 >> 16);
        x11 = x11 + x15;
        x7 = x7 ^ x11;
        x7 = (x7 << 12) | (x7 >> 20);
        x3 = x3 + x7;
        x15 = x15 ^ x3;
        x15 = (x15 << 8) | (x15 >> 24);
        x11 = x11 + x15;
        x7 = x7 ^ x11;
        x7 = (x7 << 7) | (x7 >> 25);
        x0 = x0 + x5;
        x15 = x15 ^ x0;
        x15 = (x15 << 16) | (x15 >> 16);
        x10 = x10 + x15;
        x5 = x5 ^ x10;
        x5 = (x5 << 12) | (x5 >> 20);
        x0 = x0 + x5;
        x15 = x15 ^ x0;
        x15 = (x15 << 8) | (x15 >> 24);
        x10 = x10 + x15;
        x5 = x5 ^ x10;
        x5 = (x5 << 7) | (x5 >> 25);
        x1 = x1 + x6;
        x12 = x12 ^ x1;
        x12 = (x12 << 16) | (x12 >> 16);
        x11 = x11 + x12;
        x6 = x6 ^ x11;
        x6 = (x6 << 12) | (x6 >> 20);
        x1 = x1 + x6;
        x12 = x12 ^ x1;
        x12 = (x12 << 8) | (x12 >> 24);
        x11 = x11 + x12;
        x6 = x6 ^ x11;
        x6 = (x6 << 7) | (x6 >> 25);
        x2 = x2 + x7;
        x13 = x13 ^ x2;
        x13 = (x13 << 16) | (x13 >> 16);
        x8 = x8 + x13;
        x7 = x7 ^ x8;
        x7 = (x7 << 12) | (x7 >> 20);
        x2 = x2 + x7;
        x13 = x13 ^ x2;
        x13 = (x13 << 8) | (x13 >> 24);
        x8 = x8 + x13;
        x7 = x7 ^ x8;
        x7 = (x7 << 7) | (x7 >> 25);
        x3 = x3 + x4;
        x14 = x14 ^ x3;
        x14 = (x14 << 16) | (x14 >> 16);
        x9 = x9 + x14;
        x4 = x4 ^ x9;
        x4 = (x4 << 12) | (x4 >> 20);
        x3 = x3 + x4;
        x14 = x14 ^ x3;
        x14 = (x14 << 8) | (x14 >> 24);
        x9 = x9 + x14;
        x4 = x4 ^ x9;
        x4 = (x4 << 7) | (x4 >> 25);
    }
    return (x0 ^ x1 ^ x2 ^ x3) + (x4 ^ x5 ^ x6 ^ x7) * 3 + (x8 ^ x9 ^ x10 ^ x11) * 5
         + (x12 ^ x13 ^ x14 ^ x15) * 7;
}

int main(void) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 300000; i++)
        sum = block(i, sum);
    printf("%" PRIu32 "\n", sum);
    return 0;
}
