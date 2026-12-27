#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    int64_t cap = 16, len = 0;
    int64_t* arr = (int64_t*)malloc((size_t)cap * sizeof(int64_t));
    for (int64_t i = 0; i < 100000; ++i) {
        if (len >= cap) {
            cap *= 2;
            arr = (int64_t*)realloc(arr, (size_t)cap * sizeof(int64_t));
        }
        arr[len++] = i * 3 + 1;
    }
    int64_t sum = 0;
    for (int64_t i = 0; i < len; ++i) sum += arr[i];
    while (len > 0) sum += (arr[--len] & 7);
    free(arr);
    printf("%lld\n", (long long)sum);
    return 0;
}

