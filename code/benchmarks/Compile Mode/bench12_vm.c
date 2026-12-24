/* Benchmark 12: Virtual Machine
   Tests: match with many dense cases in a loop, small arrays, unpredictable jumps
   Runs a program of 17 instructions, 42 million steps */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    /* r[0] counts, r[1] is the result, r[2] is a scratch register, r[3] is 3 */
    int32_t ops[17] = {0, 0, 0, 2, 4, 6, 7, 9, 1, 3, 5, 8, 1, 9, 6, 10, 11};
    int32_t dst[17] = {0, 1, 3, 2, 2, 1, 2, 0, 1, 1, 2, 2, 1, 1, 1, 0, 0};
    int32_t src[17] = {0, 0, 0, 0, 3, 2, 3, 0, 2, 3, 1, 0, 2, 0, 0, 0, 0};
    int32_t val[17] = {0, 7, 3, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 3, 0};
    int32_t r[4] = {0};
    int32_t pc = 0, steps = 0;
    bool running = true;
    while (running) {
        int32_t op = ops[pc], d = dst[pc], s = src[pc], v = val[pc];
        pc = pc + 1;
        steps = steps + 1;
        switch (op) {
        case 0: /* load a number */
            r[d] = v;
            break;
        case 1:
            r[d] = (int32_t)((uint32_t)r[d] + (uint32_t)r[s]);
            break;
        case 2:
            r[d] = r[s] + 1;
            break;
        case 3:
            r[d] = (int32_t)((uint32_t)r[d] - (uint32_t)r[s]);
            break;
        case 4:
            r[d] = (int32_t)((uint32_t)r[d] * (uint32_t)r[s]);
            break;
        case 5:
            r[d] = r[d] & r[s];
            break;
        case 6:
            r[d] = r[d] ^ r[s];
            break;
        case 7:
            r[d] = r[d] >> s;
            break;
        case 8:
            r[d] = r[d] | r[s];
            break;
        case 9: /* skip instructions if the register is odd */
            if ((r[d] & 1) == 1) pc = pc + v;
            break;
        case 10: /* count and jump back */
            r[d] = r[d] + 1;
            if (r[d] < 3500000) pc = v;
            break;
        case 11:
            running = false;
            break;
        default:
            return 1;
        }
    }
    printf("%d\n%d\n", r[1], steps);
    return 0;
}
