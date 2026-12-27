#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static int64_t keep_or_sum(void* p, int64_t idx) {
    return ((int64_t)(uintptr_t)p) ^ idx;
}

int main(void) {
    int64_t sum = 0;
    for (int64_t i = 0; i < 1000000; ++i) {
        void* p = malloc(16);
        sum += keep_or_sum(p, i) & 255;
        free(p);
    }
    printf("%lld\n", (long long)sum);
    return 0;
}

