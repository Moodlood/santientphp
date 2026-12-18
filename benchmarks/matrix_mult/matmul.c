#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

int64_t run_matrix(int64_t n) {
    int64_t total = 0;
    for (int64_t i = 0; i < n; ++i) {
        for (int64_t j = 0; j < n; ++j) {
            for (int64_t k = 0; k < n; ++k) {
                total += (i * k + k * j);
            }
        }
    }
    return total;
}

int main(void) {
    int64_t res = run_matrix(200);
    printf("%" PRId64 "\n", res);
    return 0;
}
