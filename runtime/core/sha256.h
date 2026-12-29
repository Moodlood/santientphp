#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sph_sha256_ctx {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} sph_sha256_ctx;

static inline void sph_sha256_secure_zero(void* ptr, size_t len) {
    if (!ptr || len == 0) return;
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; ++i) {
        p[i] = 0;
    }
#if defined(__GNUC__) || defined(__clang__)
    __asm__ __volatile__("" : : "r"(ptr) : "memory");
#endif
}

static inline uint32_t sph_sha256_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32U - n));
}

static inline void sph_sha256_transform(sph_sha256_ctx* ctx, const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
    };

    uint32_t m[64];
    for (size_t i = 0, j = 0; i < 16; ++i, j += 4) {
        m[i] = ((uint32_t)block[j] << 24) |
               ((uint32_t)block[j + 1] << 16) |
               ((uint32_t)block[j + 2] << 8) |
               ((uint32_t)block[j + 3]);
    }
    for (size_t i = 16; i < 64; ++i) {
        uint32_t s0 = sph_sha256_rotr(m[i - 15], 7) ^ sph_sha256_rotr(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = sph_sha256_rotr(m[i - 2], 17) ^ sph_sha256_rotr(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (size_t i = 0; i < 64; ++i) {
        uint32_t S1 = sph_sha256_rotr(e, 6) ^ sph_sha256_rotr(e, 11) ^ sph_sha256_rotr(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + K[i] + m[i];
        uint32_t S0 = sph_sha256_rotr(a, 2) ^ sph_sha256_rotr(a, 13) ^ sph_sha256_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;

    sph_sha256_secure_zero(m, sizeof(m));
}

static inline void sph_sha256_init(sph_sha256_ctx* ctx) {
    ctx->datalen = 0;
    ctx->bitlen = 0;
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
}

static inline void sph_sha256_update(sph_sha256_ctx* ctx, const uint8_t* data, size_t len) {
    if (!ctx || !data || len == 0) return;

    if (ctx->datalen > 0) {
        size_t need = 64U - ctx->datalen;
        if (len < need) {
            memcpy(ctx->data + ctx->datalen, data, len);
            ctx->datalen += len;
            return;
        }
        memcpy(ctx->data + ctx->datalen, data, need);
        sph_sha256_transform(ctx, ctx->data);
        ctx->bitlen += 512ULL;
        ctx->datalen = 0;
        data += need;
        len -= need;
    }

    while (len >= 64U) {
        sph_sha256_transform(ctx, data);
        ctx->bitlen += 512ULL;
        data += 64U;
        len -= 64U;
    }

    if (len > 0) {
        memcpy(ctx->data, data, len);
        ctx->datalen = len;
    }
}

static inline void sph_sha256_final(sph_sha256_ctx* ctx, uint8_t hash[32]) {
    size_t orig_datalen = ctx->datalen;
    size_t i = orig_datalen;
    if (orig_datalen < 56U) {
        ctx->data[i++] = 0x80;
        while (i < 56U) {
            ctx->data[i++] = 0x00;
        }
    } else {
        ctx->data[i++] = 0x80;
        while (i < 64U) {
            ctx->data[i++] = 0x00;
        }
        sph_sha256_transform(ctx, ctx->data);
        memset(ctx->data, 0, 56U);
    }

    ctx->bitlen += (uint64_t)orig_datalen * 8ULL;
    ctx->data[63] = (uint8_t)(ctx->bitlen);
    ctx->data[62] = (uint8_t)(ctx->bitlen >> 8);
    ctx->data[61] = (uint8_t)(ctx->bitlen >> 16);
    ctx->data[60] = (uint8_t)(ctx->bitlen >> 24);
    ctx->data[59] = (uint8_t)(ctx->bitlen >> 32);
    ctx->data[58] = (uint8_t)(ctx->bitlen >> 40);
    ctx->data[57] = (uint8_t)(ctx->bitlen >> 48);
    ctx->data[56] = (uint8_t)(ctx->bitlen >> 56);
    sph_sha256_transform(ctx, ctx->data);

    for (size_t j = 0; j < 8; ++j) {
        hash[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xffU);
        hash[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xffU);
        hash[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xffU);
        hash[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xffU);
    }

    sph_sha256_secure_zero(ctx, sizeof(*ctx));
}

static inline void sph_sha256_hex(const uint8_t* data, size_t len, char out_hex[65]) {
    static const char hex_digits[] = "0123456789abcdef";
    sph_sha256_ctx ctx;
    uint8_t digest[32];
    sph_sha256_init(&ctx);
    if (data && len > 0) {
        sph_sha256_update(&ctx, data, len);
    }
    sph_sha256_final(&ctx, digest);
    for (size_t i = 0; i < 32; ++i) {
        out_hex[i * 2] = hex_digits[(digest[i] >> 4) & 0x0f];
        out_hex[i * 2 + 1] = hex_digits[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    sph_sha256_secure_zero(digest, sizeof(digest));
}

static inline void sph_hmac_sha256_raw(const uint8_t* key, size_t key_len,
                                       const uint8_t* msg, size_t msg_len,
                                       uint8_t out_mac[32]) {
    uint8_t k_block[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner_hash[32];
    sph_sha256_ctx ctx;

    memset(k_block, 0, sizeof(k_block));
    if (key && key_len > 64U) {
        sph_sha256_init(&ctx);
        sph_sha256_update(&ctx, key, key_len);
        sph_sha256_final(&ctx, k_block);
    } else if (key && key_len > 0U) {
        memcpy(k_block, key, key_len);
    }

    for (size_t i = 0; i < 64U; ++i) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36U);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5cU);
    }

    sph_sha256_init(&ctx);
    sph_sha256_update(&ctx, ipad, sizeof(ipad));
    if (msg && msg_len > 0U) {
        sph_sha256_update(&ctx, msg, msg_len);
    }
    sph_sha256_final(&ctx, inner_hash);

    sph_sha256_init(&ctx);
    sph_sha256_update(&ctx, opad, sizeof(opad));
    sph_sha256_update(&ctx, inner_hash, sizeof(inner_hash));
    sph_sha256_final(&ctx, out_mac);

    sph_sha256_secure_zero(k_block, sizeof(k_block));
    sph_sha256_secure_zero(ipad, sizeof(ipad));
    sph_sha256_secure_zero(opad, sizeof(opad));
    sph_sha256_secure_zero(inner_hash, sizeof(inner_hash));
}

static inline void sph_hmac_sha256_hex(const uint8_t* key, size_t key_len,
                                       const uint8_t* msg, size_t msg_len,
                                       char out_hex[65]) {
    static const char hex_digits[] = "0123456789abcdef";
    uint8_t mac[32];
    sph_hmac_sha256_raw(key, key_len, msg, msg_len, mac);
    for (size_t i = 0; i < 32U; ++i) {
        out_hex[i * 2] = hex_digits[(mac[i] >> 4) & 0x0f];
        out_hex[i * 2 + 1] = hex_digits[mac[i] & 0x0f];
    }
    out_hex[64] = '\0';
    sph_sha256_secure_zero(mac, sizeof(mac));
}

#ifdef __cplusplus
}
#endif
