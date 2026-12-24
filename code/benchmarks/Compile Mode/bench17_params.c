/* Benchmark 17: Fields as Parameters
   Tests: functions with fields by value and with update parameters
   12 million iterations with three calls each */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    int64_t balance;
    int32_t fee, moves;
    int64_t limit;
} Account;

int64_t value(Account a, int32_t factor) {
    if (a.balance > a.limit) return a.limit;
    return a.balance - a.fee * factor;
}

void deposit(Account *a, int32_t amount) {
    a->balance = a->balance + amount;
    a->moves = a->moves + 1;
    if (a->balance > a->limit) {
        a->balance = a->balance - a->limit;
        a->fee = (a->fee + 1) & 7;
    }
}

void count(int64_t *total, int64_t *largest, int64_t v) {
    *total = *total + v;
    if (v > *largest) *largest = v;
}

int main(void) {
    Account a = {0, 1, 0, 100000}, b = {0, 1, 0, 77777};
    int64_t total = 0, largest = 0;
    for (int32_t i = 0; i < 12000000; i++) {
        if ((i & 3) == 0) {
            deposit(&b, i & 1023);
            count(&total, &largest, value(b, 3));
        } else {
            deposit(&a, i & 511);
            count(&total, &largest, value(a, 2));
        }
    }
    printf("%" PRId64 "\n%" PRId64 "\n", total, largest);
    printf("%d\n", a.moves + b.moves + a.fee * 8 + b.fee);
    return 0;
}
