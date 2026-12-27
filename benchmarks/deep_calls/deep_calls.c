#include <stdint.h>
#include <stdio.h>

__attribute__((noinline))
static int64_t hop(int64_t depth, int64_t acc) {
    if (depth <= 0) return acc + 1;
    int64_t step = ((depth & 1) == 0) ? (acc ^ depth) : (acc + depth);
    return hop(depth - 1, step);
}

int main(void) {
    int64_t total = 0;
    for (int64_t i = 0; i < 500000; ++i) {
        total += hop(24, i);
    }
    printf("%lld\n", (long long)total);
    return 0;
}

