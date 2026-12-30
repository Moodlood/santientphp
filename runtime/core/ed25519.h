#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Self-contained SHA-512 & RFC 8032 Ed25519 signature verification.
 * Portable C99 implementation using Radix-2^25.5 field arithmetic (zero external deps).
 */

typedef struct {
    uint64_t state[8];
    uint64_t total[2];
    uint8_t buf[128];
    size_t buflen;
} sph_sha512_ctx;

static inline uint64_t sph_sha512_rotr(uint64_t x, int n) {
    return (x >> n) | (x << (64 - n));
}

static inline void sph_sha512_transform(sph_sha512_ctx* ctx, const uint8_t block[128]) {
    static const uint64_t K[80] = {
        UINT64_C(0x428a2f98d728ae22), UINT64_C(0x7137449123ef65cd), UINT64_C(0xb5c0fbcfec4d3b2f), UINT64_C(0xe9b5dba58189dbbc),
        UINT64_C(0x3956c25bf348b538), UINT64_C(0x59f111f1b605d019), UINT64_C(0x923f82a4af194f9b), UINT64_C(0xab1c5ed5da6d8118),
        UINT64_C(0xd807aa98a3030242), UINT64_C(0x12835b0145706fbe), UINT64_C(0x243185be4ee4b28c), UINT64_C(0x550c7dc3d5ffb4e2),
        UINT64_C(0x72be5d74f27b896f), UINT64_C(0x80deb1fe3b1696b1), UINT64_C(0x9bdc06a725c71235), UINT64_C(0xc19bf174cf692694),
        UINT64_C(0xe49b69c19ef14ad2), UINT64_C(0xefbe4786384f25e3), UINT64_C(0x0fc19dc68b8cd5b5), UINT64_C(0x240ca1cc77ac9c65),
        UINT64_C(0x2de92c6f592b0275), UINT64_C(0x4a7484aa6ea6e483), UINT64_C(0x5cb0a9dcbd41fbd4), UINT64_C(0x76f988da831153b5),
        UINT64_C(0x983e5152ee66dfab), UINT64_C(0xa831c66d2db43210), UINT64_C(0xb00327c898fb213f), UINT64_C(0xbf597fc7beef0ee4),
        UINT64_C(0xc6e00bf33da88fc2), UINT64_C(0xd5a79147930aa725), UINT64_C(0x06ca6351e003826f), UINT64_C(0x142929670a0e6e70),
        UINT64_C(0x27b70a8546d22ffc), UINT64_C(0x2e1b21385c26c926), UINT64_C(0x4d2c6dfc5ac42aed), UINT64_C(0x53380d139d95b3df),
        UINT64_C(0x650a73548baf63de), UINT64_C(0x766a0abb3c77b2a8), UINT64_C(0x81c2c92e47edaee6), UINT64_C(0x92722c851482353b),
        UINT64_C(0xa2bfe8a14cf10364), UINT64_C(0xa81a664bbc423001), UINT64_C(0xc24b8b70d0f89791), UINT64_C(0xc76c51a30654be30),
        UINT64_C(0xd192e819d6ef5218), UINT64_C(0xd69906245565a910), UINT64_C(0xf40e35855771202a), UINT64_C(0x106aa07032bbd1b8),
        UINT64_C(0x19a4c116b8d2d0c8), UINT64_C(0x1e376c085141ab53), UINT64_C(0x2748774cdf8eeb99), UINT64_C(0x34b0bcb5e19b48a8),
        UINT64_C(0x391c0cb3c5c95a63), UINT64_C(0x4ed8aa4ae3418acb), UINT64_C(0x5b9cca4f7763e373), UINT64_C(0x682e6ff3d6b2b8a3),
        UINT64_C(0x748f82ee5defb2fc), UINT64_C(0x78a5636f43172f60), UINT64_C(0x84c87814a1f0ab72), UINT64_C(0x8cc702081a6439ec),
        UINT64_C(0x90befffa23631e28), UINT64_C(0xa4506cebde82bde9), UINT64_C(0xbef9a3f7b2c67915), UINT64_C(0xc67178f2e372532b),
        UINT64_C(0xca273eceea26619c), UINT64_C(0xd186b8c721c0c207), UINT64_C(0xeada7dd6cde0eb1e), UINT64_C(0xf57d4f7fee6ed178),
        UINT64_C(0x06f067aa72176fba), UINT64_C(0x0a637dc5a2c898a6), UINT64_C(0x113f9804bef90dae), UINT64_C(0x1b710b35131c471b),
        UINT64_C(0x28db77f523047d84), UINT64_C(0x32caab7b40c72493), UINT64_C(0x3c9ebe0a15c9bebc), UINT64_C(0x431d67c49c100d4c),
        UINT64_C(0x4cc5d4becb3e42b6), UINT64_C(0x597f299cfc657e2a), UINT64_C(0x5fcb6fab3ad6faec), UINT64_C(0x6c44198c4a475817)
    };
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
        int j = i * 8;
        w[i] = ((uint64_t)block[j] << 56) | ((uint64_t)block[j + 1] << 48) |
               ((uint64_t)block[j + 2] << 40) | ((uint64_t)block[j + 3] << 32) |
               ((uint64_t)block[j + 4] << 24) | ((uint64_t)block[j + 5] << 16) |
               ((uint64_t)block[j + 6] << 8) | ((uint64_t)block[j + 7]);
    }
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = sph_sha512_rotr(w[i - 15], 1) ^ sph_sha512_rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = sph_sha512_rotr(w[i - 2], 19) ^ sph_sha512_rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint64_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 80; ++i) {
        uint64_t S1 = sph_sha512_rotr(e, 14) ^ sph_sha512_rotr(e, 18) ^ sph_sha512_rotr(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t temp1 = h + S1 + ch + K[i] + w[i];
        uint64_t S0 = sph_sha512_rotr(a, 28) ^ sph_sha512_rotr(a, 34) ^ sph_sha512_rotr(a, 39);
        uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint64_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void sph_sha512_init(sph_sha512_ctx* ctx) {
    ctx->state[0] = UINT64_C(0x6a09e667f3bcc908); ctx->state[1] = UINT64_C(0xbb67ae8584caa73b);
    ctx->state[2] = UINT64_C(0x3c6ef372fe94f82b); ctx->state[3] = UINT64_C(0xa54ff53a5f1d36f1);
    ctx->state[4] = UINT64_C(0x510e527fade682d1); ctx->state[5] = UINT64_C(0x9b05688c2b3e6c1f);
    ctx->state[6] = UINT64_C(0x1f83d9abfb41bd6b); ctx->state[7] = UINT64_C(0x5be0cd19137e2179);
    ctx->total[0] = 0; ctx->total[1] = 0; ctx->buflen = 0;
}

static inline void sph_sha512_update(sph_sha512_ctx* ctx, const uint8_t* data, size_t len) {
    uint64_t bits = (uint64_t)len << 3;
    ctx->total[0] += bits;
    if (ctx->total[0] < bits) ctx->total[1]++;
    ctx->total[1] += (uint64_t)len >> 61;

    for (size_t i = 0; i < len; ++i) {
        ctx->buf[ctx->buflen++] = data[i];
        if (ctx->buflen == 128) {
            sph_sha512_transform(ctx, ctx->buf);
            ctx->buflen = 0;
        }
    }
}

static inline void sph_sha512_final(sph_sha512_ctx* ctx, uint8_t out[64]) {
    size_t i = ctx->buflen;
    ctx->buf[i++] = 0x80;
    if (i > 112) {
        while (i < 128) ctx->buf[i++] = 0;
        sph_sha512_transform(ctx, ctx->buf);
        i = 0;
    }
    while (i < 112) ctx->buf[i++] = 0;
    for (int k = 0; k < 8; ++k) {
        ctx->buf[112 + k] = (uint8_t)(ctx->total[1] >> (56 - k * 8));
        ctx->buf[120 + k] = (uint8_t)(ctx->total[0] >> (56 - k * 8));
    }
    sph_sha512_transform(ctx, ctx->buf);
    for (int k = 0; k < 8; ++k) {
        for (int b = 0; b < 8; ++b) {
            out[k * 8 + b] = (uint8_t)(ctx->state[k] >> (56 - b * 8));
        }
    }
}

/* Field element mod 2^255 - 19 in 10 limbs (alternating 26/25 bits) */
typedef int32_t sph_fe[10];

static inline void sph_fe_0(sph_fe h) { memset(h, 0, sizeof(sph_fe)); }
static inline void sph_fe_1(sph_fe h) { sph_fe_0(h); h[0] = 1; }
static inline void sph_fe_copy(sph_fe h, const sph_fe f) { memcpy(h, f, sizeof(sph_fe)); }

static inline void sph_fe_add(sph_fe h, const sph_fe f, const sph_fe g) {
    for (int i = 0; i < 10; ++i) h[i] = f[i] + g[i];
}
static inline void sph_fe_sub(sph_fe h, const sph_fe f, const sph_fe g) {
    for (int i = 0; i < 10; ++i) h[i] = f[i] - g[i];
}
static inline void sph_fe_neg(sph_fe h, const sph_fe f) {
    for (int i = 0; i < 10; ++i) h[i] = -f[i];
}

static inline uint64_t sph_ed_load3(const uint8_t* s) {
    return (uint64_t)s[0] | ((uint64_t)s[1] << 8) | ((uint64_t)s[2] << 16);
}
static inline uint64_t sph_ed_load4(const uint8_t* s) {
    return (uint64_t)s[0] | ((uint64_t)s[1] << 8) | ((uint64_t)s[2] << 16) | ((uint64_t)s[3] << 24);
}

static inline void sph_fe_frombytes(sph_fe h, const uint8_t s[32]) {
    int64_t h0 = (int64_t)sph_ed_load4(s);
    int64_t h1 = (int64_t)(sph_ed_load3(s + 4) << 6);
    int64_t h2 = (int64_t)(sph_ed_load3(s + 7) << 5);
    int64_t h3 = (int64_t)(sph_ed_load3(s + 10) << 3);
    int64_t h4 = (int64_t)(sph_ed_load3(s + 13) << 2);
    int64_t h5 = (int64_t)sph_ed_load4(s + 16);
    int64_t h6 = (int64_t)(sph_ed_load3(s + 20) << 7);
    int64_t h7 = (int64_t)(sph_ed_load3(s + 23) << 5);
    int64_t h8 = (int64_t)(sph_ed_load3(s + 26) << 4);
    int64_t h9 = (int64_t)((sph_ed_load3(s + 29) & 0x7FFFFFU) << 2);
    int64_t c0, c1, c2, c3, c4, c5, c6, c7, c8, c9;
    c9 = (h9 + (1 << 24)) >> 25; h0 += c9 * 19; h9 -= c9 << 25;
    c1 = (h1 + (1 << 24)) >> 25; h2 += c1; h1 -= c1 << 25;
    c3 = (h3 + (1 << 24)) >> 25; h4 += c3; h3 -= c3 << 25;
    c5 = (h5 + (1 << 24)) >> 25; h6 += c5; h5 -= c5 << 25;
    c7 = (h7 + (1 << 24)) >> 25; h8 += c7; h7 -= c7 << 25;
    c0 = (h0 + (1 << 25)) >> 26; h1 += c0; h0 -= c0 << 26;
    c2 = (h2 + (1 << 25)) >> 26; h3 += c2; h2 -= c2 << 26;
    c4 = (h4 + (1 << 25)) >> 26; h5 += c4; h4 -= c4 << 26;
    c6 = (h6 + (1 << 25)) >> 26; h7 += c6; h6 -= c6 << 26;
    c8 = (h8 + (1 << 25)) >> 26; h9 += c8; h8 -= c8 << 26;
    h[0] = (int32_t)h0; h[1] = (int32_t)h1; h[2] = (int32_t)h2; h[3] = (int32_t)h3; h[4] = (int32_t)h4;
    h[5] = (int32_t)h5; h[6] = (int32_t)h6; h[7] = (int32_t)h7; h[8] = (int32_t)h8; h[9] = (int32_t)h9;
}

static inline int32_t sph_fe_asr32(int32_t v, int shift) {
    if (v >= 0) return (int32_t)((uint32_t)v >> shift);
    uint64_t mag = (uint64_t)(-(int64_t)v);
    uint64_t q = (mag + ((UINT64_C(1) << shift) - UINT64_C(1))) >> shift;
    return -(int32_t)q;
}

static inline void sph_fe_tobytes(uint8_t s[32], const sph_fe h) {
    /* Carry-normalize limbs into [0, 2^26) / [0, 2^25), then conditionally subtract p = 2^255 - 19 */
    int32_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3], h4 = h[4];
    int32_t h5 = h[5], h6 = h[6], h7 = h[7], h8 = h[8], h9 = h[9];
    int32_t c0, c1, c2, c3, c4, c5, c6, c7, c8, c9;
    c0 = sph_fe_asr32(h0, 26); h1 += c0; h0 -= (int32_t)((int64_t)c0 * 67108864LL);
    c1 = sph_fe_asr32(h1, 25); h2 += c1; h1 -= (int32_t)((int64_t)c1 * 33554432LL);
    c2 = sph_fe_asr32(h2, 26); h3 += c2; h2 -= (int32_t)((int64_t)c2 * 67108864LL);
    c3 = sph_fe_asr32(h3, 25); h4 += c3; h3 -= (int32_t)((int64_t)c3 * 33554432LL);
    c4 = sph_fe_asr32(h4, 26); h5 += c4; h4 -= (int32_t)((int64_t)c4 * 67108864LL);
    c5 = sph_fe_asr32(h5, 25); h6 += c5; h5 -= (int32_t)((int64_t)c5 * 33554432LL);
    c6 = sph_fe_asr32(h6, 26); h7 += c6; h6 -= (int32_t)((int64_t)c6 * 67108864LL);
    c7 = sph_fe_asr32(h7, 25); h8 += c7; h7 -= (int32_t)((int64_t)c7 * 33554432LL);
    c8 = sph_fe_asr32(h8, 26); h9 += c8; h8 -= (int32_t)((int64_t)c8 * 67108864LL);
    c9 = sph_fe_asr32(h9, 25); h0 += 19 * c9; h9 -= (int32_t)((int64_t)c9 * 33554432LL);

    c0 = sph_fe_asr32(h0, 26); h1 += c0; h0 -= (int32_t)((int64_t)c0 * 67108864LL);
    c1 = sph_fe_asr32(h1, 25); h2 += c1; h1 -= (int32_t)((int64_t)c1 * 33554432LL);
    c2 = sph_fe_asr32(h2, 26); h3 += c2; h2 -= (int32_t)((int64_t)c2 * 67108864LL);
    c3 = sph_fe_asr32(h3, 25); h4 += c3; h3 -= (int32_t)((int64_t)c3 * 33554432LL);
    c4 = sph_fe_asr32(h4, 26); h5 += c4; h4 -= (int32_t)((int64_t)c4 * 67108864LL);
    c5 = sph_fe_asr32(h5, 25); h6 += c5; h5 -= (int32_t)((int64_t)c5 * 33554432LL);
    c6 = sph_fe_asr32(h6, 26); h7 += c6; h6 -= (int32_t)((int64_t)c6 * 67108864LL);
    c7 = sph_fe_asr32(h7, 25); h8 += c7; h7 -= (int32_t)((int64_t)c7 * 33554432LL);
    c8 = sph_fe_asr32(h8, 26); h9 += c8; h8 -= (int32_t)((int64_t)c8 * 67108864LL);
    c9 = sph_fe_asr32(h9, 25); h0 += 19 * c9; h9 -= (int32_t)((int64_t)c9 * 33554432LL);

    /* Check if h >= p by computing q = floor((h + 19) / 2^255) */
    int32_t q = sph_fe_asr32(h0 + 19, 26);
    q = sph_fe_asr32(h1 + q, 25);
    q = sph_fe_asr32(h2 + q, 26);
    q = sph_fe_asr32(h3 + q, 25);
    q = sph_fe_asr32(h4 + q, 26);
    q = sph_fe_asr32(h5 + q, 25);
    q = sph_fe_asr32(h6 + q, 26);
    q = sph_fe_asr32(h7 + q, 25);
    q = sph_fe_asr32(h8 + q, 26);
    q = sph_fe_asr32(h9 + q, 25);

    h0 += 19 * q;
    c0 = sph_fe_asr32(h0, 26); h1 += c0; h0 -= (int32_t)((int64_t)c0 * 67108864LL);
    c1 = sph_fe_asr32(h1, 25); h2 += c1; h1 -= (int32_t)((int64_t)c1 * 33554432LL);
    c2 = sph_fe_asr32(h2, 26); h3 += c2; h2 -= (int32_t)((int64_t)c2 * 67108864LL);
    c3 = sph_fe_asr32(h3, 25); h4 += c3; h3 -= (int32_t)((int64_t)c3 * 33554432LL);
    c4 = sph_fe_asr32(h4, 26); h5 += c4; h4 -= (int32_t)((int64_t)c4 * 67108864LL);
    c5 = sph_fe_asr32(h5, 25); h6 += c5; h5 -= (int32_t)((int64_t)c5 * 33554432LL);
    c6 = sph_fe_asr32(h6, 26); h7 += c6; h6 -= (int32_t)((int64_t)c6 * 67108864LL);
    c7 = sph_fe_asr32(h7, 25); h8 += c7; h7 -= (int32_t)((int64_t)c7 * 33554432LL);
    c8 = sph_fe_asr32(h8, 26); h9 += c8; h8 -= (int32_t)((int64_t)c8 * 67108864LL);
    c9 = sph_fe_asr32(h9, 25); h9 -= (int32_t)((int64_t)c9 * 33554432LL);

    s[0]  = (uint8_t)(uint32_t)h0; s[1]  = (uint8_t)((uint32_t)h0 >> 8); s[2]  = (uint8_t)((uint32_t)h0 >> 16); s[3]  = (uint8_t)(((uint32_t)h0 >> 24) | ((uint32_t)h1 << 2));
    s[4]  = (uint8_t)((uint32_t)h1 >> 6); s[5]  = (uint8_t)((uint32_t)h1 >> 14); s[6]  = (uint8_t)(((uint32_t)h1 >> 22) | ((uint32_t)h2 << 3));
    s[7]  = (uint8_t)((uint32_t)h2 >> 5); s[8]  = (uint8_t)((uint32_t)h2 >> 13); s[9]  = (uint8_t)(((uint32_t)h2 >> 21) | ((uint32_t)h3 << 5));
    s[10] = (uint8_t)((uint32_t)h3 >> 3); s[11] = (uint8_t)((uint32_t)h3 >> 11); s[12] = (uint8_t)(((uint32_t)h3 >> 19) | ((uint32_t)h4 << 6));
    s[13] = (uint8_t)((uint32_t)h4 >> 2); s[14] = (uint8_t)((uint32_t)h4 >> 10); s[15] = (uint8_t)((uint32_t)h4 >> 18);
    s[16] = (uint8_t)(uint32_t)h5; s[17] = (uint8_t)((uint32_t)h5 >> 8); s[18] = (uint8_t)((uint32_t)h5 >> 16); s[19] = (uint8_t)(((uint32_t)h5 >> 24) | ((uint32_t)h6 << 1));
    s[20] = (uint8_t)((uint32_t)h6 >> 7); s[21] = (uint8_t)((uint32_t)h6 >> 15); s[22] = (uint8_t)(((uint32_t)h6 >> 23) | ((uint32_t)h7 << 3));
    s[23] = (uint8_t)((uint32_t)h7 >> 5); s[24] = (uint8_t)((uint32_t)h7 >> 13); s[25] = (uint8_t)(((uint32_t)h7 >> 21) | ((uint32_t)h8 << 4));
    s[26] = (uint8_t)((uint32_t)h8 >> 4); s[27] = (uint8_t)((uint32_t)h8 >> 12); s[28] = (uint8_t)(((uint32_t)h8 >> 20) | ((uint32_t)h9 << 6));
    s[29] = (uint8_t)((uint32_t)h9 >> 2); s[30] = (uint8_t)((uint32_t)h9 >> 10); s[31] = (uint8_t)((uint32_t)h9 >> 18);
}

static inline int sph_fe_isnonzero(const sph_fe f) {
    uint8_t s[32];
    sph_fe_tobytes(s, f);
    uint8_t d = 0;
    for (int i = 0; i < 32; ++i) d |= s[i];
    return d != 0;
}

static inline int sph_fe_isnegative(const sph_fe f) {
    uint8_t s[32];
    sph_fe_tobytes(s, f);
    return s[0] & 1;
}

static inline void sph_fe_mul(sph_fe h, const sph_fe f, const sph_fe g) {
    int64_t f0 = f[0], f1 = f[1], f2 = f[2], f3 = f[3], f4 = f[4];
    int64_t f5 = f[5], f6 = f[6], f7 = f[7], f8 = f[8], f9 = f[9];
    int64_t g0 = g[0], g1 = g[1], g2 = g[2], g3 = g[3], g4 = g[4];
    int64_t g5 = g[5], g6 = g[6], g7 = g[7], g8 = g[8], g9 = g[9];
    int64_t g1_19 = 19 * g1, g2_19 = 19 * g2, g3_19 = 19 * g3, g4_19 = 19 * g4, g5_19 = 19 * g5;
    int64_t g6_19 = 19 * g6, g7_19 = 19 * g7, g8_19 = 19 * g8, g9_19 = 19 * g9;
    int64_t f1_2 = 2 * f1, f3_2 = 2 * f3, f5_2 = 2 * f5, f7_2 = 2 * f7, f9_2 = 2 * f9;

    int64_t h0 = f0*g0 + f1_2*g9_19 + f2*g8_19 + f3_2*g7_19 + f4*g6_19 + f5_2*g5_19 + f6*g4_19 + f7_2*g3_19 + f8*g2_19 + f9_2*g1_19;
    int64_t h1 = f0*g1 + f1*g0 + f2*g9_19 + f3*g8_19 + f4*g7_19 + f5*g6_19 + f6*g5_19 + f7*g4_19 + f8*g3_19 + f9*g2_19;
    int64_t h2 = f0*g2 + f1_2*g1 + f2*g0 + f3_2*g9_19 + f4*g8_19 + f5_2*g7_19 + f6*g6_19 + f7_2*g5_19 + f8*g4_19 + f9_2*g3_19;
    int64_t h3 = f0*g3 + f1*g2 + f2*g1 + f3*g0 + f4*g9_19 + f5*g8_19 + f6*g7_19 + f7*g6_19 + f8*g5_19 + f9*g4_19;
    int64_t h4 = f0*g4 + f1_2*g3 + f2*g2 + f3_2*g1 + f4*g0 + f5_2*g9_19 + f6*g8_19 + f7_2*g7_19 + f8*g6_19 + f9_2*g5_19;
    int64_t h5 = f0*g5 + f1*g4 + f2*g3 + f3*g2 + f4*g1 + f5*g0 + f6*g9_19 + f7*g8_19 + f8*g7_19 + f9*g6_19;
    int64_t h6 = f0*g6 + f1_2*g5 + f2*g4 + f3_2*g3 + f4*g2 + f5_2*g1 + f6*g0 + f7_2*g9_19 + f8*g8_19 + f9_2*g7_19;
    int64_t h7 = f0*g7 + f1*g6 + f2*g5 + f3*g4 + f4*g3 + f5*g2 + f6*g1 + f7*g0 + f8*g9_19 + f9*g8_19;
    int64_t h8 = f0*g8 + f1_2*g7 + f2*g6 + f3_2*g5 + f4*g4 + f5_2*g3 + f6*g2 + f7_2*g1 + f8*g0 + f9_2*g9_19;
    int64_t h9 = f0*g9 + f1*g8 + f2*g7 + f3*g6 + f4*g5 + f5*g4 + f6*g3 + f7*g2 + f8*g1 + f9*g0;

    int64_t c0 = (h0 + (1 << 25)) >> 26; h1 += c0; h0 -= c0 << 26;
    int64_t c4 = (h4 + (1 << 25)) >> 26; h5 += c4; h4 -= c4 << 26;
    int64_t c1 = (h1 + (1 << 24)) >> 25; h2 += c1; h1 -= c1 << 25;
    int64_t c5 = (h5 + (1 << 24)) >> 25; h6 += c5; h5 -= c5 << 25;
    int64_t c2 = (h2 + (1 << 25)) >> 26; h3 += c2; h2 -= c2 << 26;
    int64_t c6 = (h6 + (1 << 25)) >> 26; h7 += c6; h6 -= c6 << 26;
    int64_t c3 = (h3 + (1 << 24)) >> 25; h4 += c3; h3 -= c3 << 25;
    int64_t c7 = (h7 + (1 << 24)) >> 25; h8 += c7; h7 -= c7 << 25;
    int64_t c4b = (h4 + (1 << 25)) >> 26; h5 += c4b; h4 -= c4b << 26;
    int64_t c8 = (h8 + (1 << 25)) >> 26; h9 += c8; h8 -= c8 << 26;
    int64_t c9 = (h9 + (1 << 24)) >> 25; h0 += c9 * 19; h9 -= c9 << 25;
    int64_t c0b = (h0 + (1 << 25)) >> 26; h1 += c0b; h0 -= c0b << 26;

    h[0] = (int32_t)h0; h[1] = (int32_t)h1; h[2] = (int32_t)h2; h[3] = (int32_t)h3; h[4] = (int32_t)h4;
    h[5] = (int32_t)h5; h[6] = (int32_t)h6; h[7] = (int32_t)h7; h[8] = (int32_t)h8; h[9] = (int32_t)h9;
}

static inline void sph_fe_sq(sph_fe h, const sph_fe f) { sph_fe_mul(h, f, f); }

static inline void sph_fe_pow22523(sph_fe out, const sph_fe z) {
    sph_fe t0, t1, t2;
    sph_fe_sq(t0, z);
    sph_fe_sq(t1, t0);
    sph_fe_sq(t1, t1);
    sph_fe_mul(t1, z, t1);
    sph_fe_mul(t0, t0, t1);
    sph_fe_sq(t0, t0);
    sph_fe_mul(t0, t1, t0);
    sph_fe_sq(t1, t0);
    for (int i = 1; i < 5; ++i) sph_fe_sq(t1, t1);
    sph_fe_mul(t0, t1, t0);
    sph_fe_sq(t1, t0);
    for (int i = 1; i < 10; ++i) sph_fe_sq(t1, t1);
    sph_fe_mul(t1, t1, t0);
    sph_fe_sq(t2, t1);
    for (int i = 1; i < 20; ++i) sph_fe_sq(t2, t2);
    sph_fe_mul(t1, t2, t1);
    sph_fe_sq(t1, t1);
    for (int i = 1; i < 10; ++i) sph_fe_sq(t1, t1);
    sph_fe_mul(t0, t1, t0);
    sph_fe_sq(t1, t0);
    for (int i = 1; i < 50; ++i) sph_fe_sq(t1, t1);
    sph_fe_mul(t1, t1, t0);
    sph_fe_sq(t2, t1);
    for (int i = 1; i < 100; ++i) sph_fe_sq(t2, t2);
    sph_fe_mul(t1, t2, t1);
    sph_fe_sq(t1, t1);
    for (int i = 1; i < 50; ++i) sph_fe_sq(t1, t1);
    sph_fe_mul(t0, t1, t0);
    sph_fe_sq(t0, t0);
    sph_fe_sq(t0, t0);
    sph_fe_mul(out, t0, z);
}

typedef struct {
    sph_fe X, Y, Z, T;
} sph_ge_p3;

static inline void sph_ge_p3_0(sph_ge_p3* h) {
    sph_fe_0(h->X); sph_fe_1(h->Y); sph_fe_1(h->Z); sph_fe_0(h->T);
}

static inline void sph_ge_p3_add(sph_ge_p3* r, const sph_ge_p3* p, const sph_ge_p3* q) {
    /* 2 * d mod p, computed directly from RFC 8032 d = -121665 / 121666 mod p */
    static const uint8_t d_bytes[32] = {
        0xa3, 0x78, 0x59, 0x13, 0xca, 0x4d, 0xeb, 0x75,
        0xab, 0xd8, 0x41, 0x41, 0x4d, 0x0a, 0x70, 0x00,
        0x98, 0xe8, 0x79, 0x77, 0x79, 0x40, 0xc7, 0x8c,
        0x73, 0xfe, 0x6f, 0x2b, 0xee, 0x6c, 0x03, 0x52
    };
    sph_fe d_fe, k2d;
    sph_fe_frombytes(d_fe, d_bytes);
    sph_fe_add(k2d, d_fe, d_fe);
    sph_fe A, B, C, D, E, F, G, H, t0;
    sph_fe_sub(A, p->Y, p->X);
    sph_fe_sub(t0, q->Y, q->X);
    sph_fe_mul(A, A, t0);
    sph_fe_add(B, p->Y, p->X);
    sph_fe_add(t0, q->Y, q->X);
    sph_fe_mul(B, B, t0);
    sph_fe_mul(C, p->T, q->T);
    sph_fe_mul(C, C, k2d);
    sph_fe_mul(D, p->Z, q->Z);
    sph_fe_add(D, D, D);
    sph_fe_sub(E, B, A);
    sph_fe_sub(F, D, C);
    sph_fe_add(G, D, C);
    sph_fe_add(H, B, A);
    sph_fe_mul(r->X, E, F);
    sph_fe_mul(r->Y, G, H);
    sph_fe_mul(r->T, E, H);
    sph_fe_mul(r->Z, F, G);
}

static inline void sph_ge_p3_dbl(sph_ge_p3* r, const sph_ge_p3* p) {
    sph_fe A, B, C, D, E, F, G, H;
    sph_fe_sq(A, p->X);
    sph_fe_sq(B, p->Y);
    sph_fe_sq(C, p->Z);
    sph_fe_add(C, C, C);
    sph_fe_neg(D, A);
    sph_fe_add(E, p->X, p->Y);
    sph_fe_sq(E, E);
    sph_fe_sub(E, E, A);
    sph_fe_sub(E, E, B);
    sph_fe_add(G, D, B);
    sph_fe_sub(F, G, C);
    sph_fe_sub(H, D, B);
    sph_fe_mul(r->X, E, F);
    sph_fe_mul(r->Y, G, H);
    sph_fe_mul(r->T, E, H);
    sph_fe_mul(r->Z, F, G);
}

static inline void sph_ge_scalarmult(sph_ge_p3* r, const sph_ge_p3* p, const uint8_t s[32]) {
    sph_ge_p3 acc, tmp;
    sph_ge_p3_0(&acc);
    for (int i = 255; i >= 0; --i) {
        sph_ge_p3_dbl(&tmp, &acc);
        acc = tmp;
        if ((s[i >> 3] >> (i & 7)) & 1U) {
            sph_ge_p3_add(&tmp, &acc, p);
            acc = tmp;
        }
    }
    *r = acc;
}

static inline int sph_ge_frombytes_vartime(sph_ge_p3* h, const uint8_t s[32]) {
    /* RFC 8032 d = -121665/121666 mod p, sqrt(-1) = 2^((p-1)/4) mod p */
    static const uint8_t d_bytes[32] = {
        0xa3, 0x78, 0x59, 0x13, 0xca, 0x4d, 0xeb, 0x75,
        0xab, 0xd8, 0x41, 0x41, 0x4d, 0x0a, 0x70, 0x00,
        0x98, 0xe8, 0x79, 0x77, 0x79, 0x40, 0xc7, 0x8c,
        0x73, 0xfe, 0x6f, 0x2b, 0xee, 0x6c, 0x03, 0x52
    };
    static const uint8_t sqrtm1_bytes[32] = {
        0xb0, 0xa0, 0x0e, 0x4a, 0x27, 0x1b, 0xee, 0xc4,
        0x78, 0xe4, 0x2f, 0xad, 0x06, 0x18, 0x43, 0x2f,
        0xa7, 0xd7, 0xfb, 0x3d, 0x99, 0x00, 0x4d, 0x2b,
        0x0b, 0xdf, 0xc1, 0x4f, 0x80, 0x24, 0x83, 0x2b
    };
    /* Reject non-canonical y >= p = 2^255 - 19 */
    static const uint8_t p_bytes[32] = {
        0xed, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f
    };
    uint8_t y_only[32];
    memcpy(y_only, s, 32);
    y_only[31] &= 0x7fU;
    int lt_p = 0;
    for (int i = 31; i >= 0; --i) {
        if (y_only[i] < p_bytes[i]) { lt_p = 1; break; }
        if (y_only[i] > p_bytes[i]) { return -1; }
    }
    if (!lt_p) return -1;

    sph_fe d, sqrtm1;
    sph_fe_frombytes(d, d_bytes);
    sph_fe_frombytes(sqrtm1, sqrtm1_bytes);
    sph_fe u, v, v3, vxx, check;
    sph_fe_frombytes(h->Y, s);
    sph_fe_1(h->Z);
    sph_fe_sq(u, h->Y);
    sph_fe_mul(v, u, d);
    sph_fe_sub(u, u, h->Z);
    sph_fe_add(v, v, h->Z);

    sph_fe_sq(v3, v);
    sph_fe_mul(v3, v3, v);
    sph_fe_sq(h->X, v3);
    sph_fe_mul(h->X, h->X, v);
    sph_fe_mul(h->X, h->X, u);
    sph_fe_pow22523(h->X, h->X);
    sph_fe_mul(h->X, h->X, v3);
    sph_fe_mul(h->X, h->X, u);

    sph_fe_sq(vxx, h->X);
    sph_fe_mul(vxx, vxx, v);
    sph_fe_sub(check, vxx, u);
    if (sph_fe_isnonzero(check)) {
        sph_fe_add(check, vxx, u);
        if (sph_fe_isnonzero(check)) return -1;
        sph_fe_mul(h->X, h->X, sqrtm1);
    }
    if (!sph_fe_isnonzero(h->X) && (s[31] >> 7) != 0) {
        return -1;
    }
    if (sph_fe_isnegative(h->X) != (s[31] >> 7)) {
        sph_fe_neg(h->X, h->X);
    }
    sph_fe_mul(h->T, h->X, h->Y);
    return 0;
}

static inline void sph_sc_reduce(uint8_t s[64]) {
    /* Reduce 512-bit little-endian integer s modulo L = 2^252 + 27742317777372353535851937790883648493 */
    static const uint64_t L[4] = {
        UINT64_C(0x5812631a5cf5d3ed),
        UINT64_C(0x14def9dea2f79cd6),
        UINT64_C(0x0000000000000000),
        UINT64_C(0x1000000000000000)
    };
    /* Bit-by-bit Barrett/shift-subtract reduction over 512 bits (zero overflow, portable C99) */
    uint64_t rem[9] = {0};
    for (int i = 0; i < 8; ++i) {
        uint64_t w = 0;
        for (int b = 0; b < 8; ++b) w |= ((uint64_t)s[i * 8 + b]) << (b * 8);
        rem[i] = w;
    }
    for (int bit = 511; bit >= 252; --bit) {
        int shift = bit - 252;
        int ws = shift >> 6;
        int bs = shift & 63;
        uint64_t shiftedL[9] = {0};
        for (int j = 0; j < 4; ++j) {
            if (ws + j < 9) shiftedL[ws + j] |= L[j] << bs;
            if (bs != 0 && ws + j + 1 < 9) shiftedL[ws + j + 1] |= L[j] >> (64 - bs);
        }
        int ge = 1;
        for (int j = 8; j >= 0; --j) {
            if (rem[j] > shiftedL[j]) { ge = 1; break; }
            if (rem[j] < shiftedL[j]) { ge = 0; break; }
        }
        if (ge) {
            uint64_t borrow = 0;
            for (int j = 0; j < 9; ++j) {
                uint64_t sub = shiftedL[j] + borrow;
                uint64_t next_borrow = (rem[j] < shiftedL[j] || (borrow && rem[j] == shiftedL[j])) ? 1ULL : 0ULL;
                rem[j] -= sub;
                borrow = next_borrow;
            }
        }
    }
    for (int i = 0; i < 4; ++i) {
        for (int b = 0; b < 8; ++b) {
            s[i * 8 + b] = (uint8_t)(rem[i] >> (b * 8));
        }
    }
    for (int i = 32; i < 64; ++i) s[i] = 0;
}

static inline int sph_ed25519_verify(const uint8_t signature[64],
                                     const uint8_t* message, size_t message_len,
                                     const uint8_t public_key[32]) {
    /* RFC 8032 basepoint B (compressed encoding: y = 4/5 mod p, x_0 = 0) */
    static const uint8_t B_bytes[32] = {
        0x58, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
        0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
        0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66,
        0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66
    };
    sph_ge_p3 B;
    if (sph_ge_frombytes_vartime(&B, B_bytes) != 0) return 0;
    /* Reject canonical S >= L (RFC 8032 Section 5.1.7) */
    static const uint8_t L_bytes[32] = {
        0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
        0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
    };
    if (!signature || !public_key) return 0;
    if (signature[63] & 224U) return 0;
    for (int i = 31; i >= 0; --i) {
        if (signature[32 + i] < L_bytes[i]) break;
        if (signature[32 + i] > L_bytes[i]) return 0;
        if (i == 0) return 0; /* S == L */
    }

    sph_ge_p3 A;
    if (sph_ge_frombytes_vartime(&A, public_key) != 0) return 0;

    sph_sha512_ctx ctx;
    uint8_t hram[64];
    sph_sha512_init(&ctx);
    sph_sha512_update(&ctx, signature, 32);
    sph_sha512_update(&ctx, public_key, 32);
    if (message && message_len > 0) sph_sha512_update(&ctx, message, message_len);
    sph_sha512_final(&ctx, hram);
    sph_sc_reduce(hram);

    /* Check [S]B == R + [k]A  <=>  [S]B - [k]A == R  (RFC 8032 cofactorless/standard check) */
    sph_ge_p3 sB, kA, neg_kA, R_calc;
    sph_ge_scalarmult(&sB, &B, signature + 32);
    sph_ge_scalarmult(&kA, &A, hram);
    neg_kA = kA;
    sph_fe_neg(neg_kA.X, kA.X);
    sph_fe_neg(neg_kA.T, kA.T);
    sph_ge_p3_add(&R_calc, &sB, &neg_kA);

    /* Serialize R_calc via affine X/Z, Y/Z using Z^(p-2) = Z^(2^255-21) */
    sph_fe recip, x, y;
    sph_fe z2, z9, z11, z2_5_0, z2_10_0, z2_20_0, z2_50_0, z2_100_0, t;
    sph_fe_sq(z2, R_calc.Z);
    sph_fe_sq(t, z2); sph_fe_sq(t, t); sph_fe_mul(z9, t, R_calc.Z);
    sph_fe_mul(z11, z9, z2);
    sph_fe_sq(t, z11); sph_fe_mul(z2_5_0, t, z9);
    sph_fe_sq(t, z2_5_0); for (int i = 1; i < 5; ++i) sph_fe_sq(t, t);
    sph_fe_mul(z2_10_0, t, z2_5_0);
    sph_fe_sq(t, z2_10_0); for (int i = 1; i < 10; ++i) sph_fe_sq(t, t);
    sph_fe_mul(z2_20_0, t, z2_10_0);
    sph_fe_sq(t, z2_20_0); for (int i = 1; i < 20; ++i) sph_fe_sq(t, t);
    sph_fe_mul(t, t, z2_20_0);
    sph_fe_sq(t, t); for (int i = 1; i < 10; ++i) sph_fe_sq(t, t);
    sph_fe_mul(z2_50_0, t, z2_10_0);
    sph_fe_sq(t, z2_50_0); for (int i = 1; i < 50; ++i) sph_fe_sq(t, t);
    sph_fe_mul(z2_100_0, t, z2_50_0);
    sph_fe_sq(t, z2_100_0); for (int i = 1; i < 100; ++i) sph_fe_sq(t, t);
    sph_fe_mul(t, t, z2_100_0);
    sph_fe_sq(t, t); for (int i = 1; i < 50; ++i) sph_fe_sq(t, t);
    sph_fe_mul(t, t, z2_50_0);
    sph_fe_sq(t, t); sph_fe_sq(t, t); sph_fe_sq(t, t); sph_fe_sq(t, t); sph_fe_sq(t, t);
    sph_fe_mul(recip, t, z11);

    sph_fe_mul(x, R_calc.X, recip);
    sph_fe_mul(y, R_calc.Y, recip);
    uint8_t r_bytes[32];
    sph_fe_tobytes(r_bytes, y);
    r_bytes[31] ^= (uint8_t)(sph_fe_isnegative(x) << 7);

    uint8_t diff = 0;
    for (int i = 0; i < 32; ++i) diff |= (uint8_t)(r_bytes[i] ^ signature[i]);
    return diff == 0 ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

