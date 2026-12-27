#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    const size_t cap = 65536;
    int64_t* keys = (int64_t*)malloc(cap * sizeof(int64_t));
    int64_t* vals = (int64_t*)malloc(cap * sizeof(int64_t));
    unsigned char* used = (unsigned char*)calloc(cap, 1);
    for (int64_t i = 0; i < 20000; ++i) {
        int64_t k = i * 17 + 3;
        size_t idx = (size_t)((uint64_t)k * 11400714819323198485ULL) & (cap - 1);
        while (used[idx] == 1 && keys[idx] != k) idx = (idx + 1) & (cap - 1);
        used[idx] = 1; keys[idx] = k; vals[idx] = i * 5;
    }
    int64_t hits = 0;
    for (int64_t i = 0; i < 20000; ++i) {
        int64_t k = i * 17 + 3;
        size_t idx = (size_t)((uint64_t)k * 11400714819323198485ULL) & (cap - 1);
        while (used[idx] != 0) {
            if (used[idx] == 1 && keys[idx] == k) { hits++; break; }
            idx = (idx + 1) & (cap - 1);
        }
    }
    int64_t len = 20000;
    for (int64_t i = 0; i < 10000; ++i) {
        int64_t k = i * 17 + 3;
        size_t idx = (size_t)((uint64_t)k * 11400714819323198485ULL) & (cap - 1);
        while (used[idx] != 0) {
            if (used[idx] == 1 && keys[idx] == k) { used[idx] = 2; len--; break; }
            idx = (idx + 1) & (cap - 1);
        }
    }
    free(keys); free(vals); free(used);
    printf("%lld\n", (long long)(hits + len));
    return 0;
}

