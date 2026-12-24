/* Benchmark 14: Hashes and Pseudo Random Numbers
   Tests: shifts, xor and multiplication with u32 and u64
   60 million rounds */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    /* xorshift64* and a murmur-like mixer for 32 bits */
    uint64_t state = 88172645463325252u, sum = 0;
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < 60000000; i++) {
        state = state ^ (state >> 12);
        state = state ^ (state << 25);
        state = state ^ (state >> 27);
        sum = sum + state * 2685821657736338717u;
        uint32_t k = i * 3432918353u;
        k = (k << 15) | (k >> 17);
        hash = hash ^ (k * 461845907u);
        hash = ((hash << 13) | (hash >> 19)) * 5 + 3864292196u;
    }
    hash = hash ^ (hash >> 16);
    printf("%" PRIu64 "\n%" PRIu32 "\n", sum, hash);
    return 0;
}
