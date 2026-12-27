#include <stdio.h>

int main(void) {
    float a[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float b[4] = {0.5f, 0.25f, 0.125f, 0.0625f};
    float acc = 0.0f;
    for (int i = 0; i < 2000000; ++i) {
        float s[4];
        for (int k = 0; k < 4; ++k) s[k] = a[k] + b[k];
        acc += s[0]*b[0] + s[1]*b[1] + s[2]*b[2] + s[3]*b[3];
    }
    printf("%g\n", (double)acc);
    return 0;
}

