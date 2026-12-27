#include <stdio.h>
#include <string.h>

int main(void) {
    const char* path = "sph_bench_c_io_tmp.txt";
    const char* payload = "SantientPHP v0.3.2 file I/O throughput payload line 0123456789ABCDEF\n";
    size_t plen = strlen(payload);
    char buf[128];
    int ok = 0;
    for (int i = 0; i < 200; ++i) {
        FILE* wf = fopen(path, "wb");
        if (wf) { fwrite(payload, 1, plen, wf); fclose(wf); }
        FILE* rf = fopen(path, "rb");
        if (rf) {
            size_t n = fread(buf, 1, sizeof(buf) - 1, rf);
            buf[n] = '\0';
            fclose(rf);
            if (strcmp(buf, payload) == 0) ok++;
        }
    }
    remove(path);
    printf("%d\n", ok);
    return 0;
}

