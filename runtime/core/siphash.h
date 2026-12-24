#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline uint64_t sph_sip_rotl64(uint64_t x, int b) {
    return (x << b) | (x >> (64 - b));
}

static inline uint64_t sph_sip_load64_le(const uint8_t* p) {
    return ((uint64_t)p[0]) |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

#define SPH_SIPROUND()           \
    do {                         \
        v0 += v1;                \
        v1 = sph_sip_rotl64(v1, 13); \
        v1 ^= v0;                \
        v0 = sph_sip_rotl64(v0, 32); \
        v2 += v3;                \
        v3 = sph_sip_rotl64(v3, 16); \
        v3 ^= v2;                \
        v0 += v3;                \
        v3 = sph_sip_rotl64(v3, 21); \
        v3 ^= v0;                \
        v2 += v1;                \
        v1 = sph_sip_rotl64(v1, 17); \
        v1 ^= v2;                \
        v2 = sph_sip_rotl64(v2, 32); \
    } while (0)

static inline uint64_t sph_siphash24(const void* data, size_t len, const uint8_t key[16]) {
    const uint8_t* in = (const uint8_t*)data;
    uint64_t k0 = sph_sip_load64_le(key);
    uint64_t k1 = sph_sip_load64_le(key + 8);

    uint64_t v0 = UINT64_C(0x736f6d6570736575) ^ k0;
    uint64_t v1 = UINT64_C(0x646f72616e646f6d) ^ k1;
    uint64_t v2 = UINT64_C(0x6c7967656e657261) ^ k0;
    uint64_t v3 = UINT64_C(0x7465646279746573) ^ k1;

    size_t left = len & 7U;
    const uint8_t* end = in + len - left;
    for (; in != end; in += 8) {
        uint64_t m = sph_sip_load64_le(in);
        v3 ^= m;
        SPH_SIPROUND();
        SPH_SIPROUND();
        v0 ^= m;
    }

    uint64_t b = ((uint64_t)len) << 56;
    switch (left) {
        case 7: b |= ((uint64_t)in[6]) << 48; /* fallthrough */
        case 6: b |= ((uint64_t)in[5]) << 40; /* fallthrough */
        case 5: b |= ((uint64_t)in[4]) << 32; /* fallthrough */
        case 4: b |= ((uint64_t)in[3]) << 24; /* fallthrough */
        case 3: b |= ((uint64_t)in[2]) << 16; /* fallthrough */
        case 2: b |= ((uint64_t)in[1]) << 8;  /* fallthrough */
        case 1: b |= ((uint64_t)in[0]); break;
        case 0: break;
    }

    v3 ^= b;
    SPH_SIPROUND();
    SPH_SIPROUND();
    v0 ^= b;

    v2 ^= 0xffU;
    SPH_SIPROUND();
    SPH_SIPROUND();
    SPH_SIPROUND();
    SPH_SIPROUND();

    return v0 ^ v1 ^ v2 ^ v3;
}

#undef SPH_SIPROUND

#ifdef __cplusplus
}
#endif

