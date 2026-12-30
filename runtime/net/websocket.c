#include "websocket.h"
#include "../pal.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t;
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#define SOCKET int
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define closesocket(s) close(s)
#endif

// ============================================================================
// Internal Client Structure
// ============================================================================

struct sph_ws_client {
    SOCKET fd;
    int32_t is_server;
    int32_t is_open;
    char* last_text;
    sph_byte_buffer* last_binary;
    uint8_t* leftover;
    size_t leftover_len;
    size_t leftover_off;
};

// ============================================================================
// Cryptographic Primitives: SHA-1 & Base64 (RFC 6455 Handshake)
// ============================================================================

typedef struct {
    uint32_t state[5];
    uint32_t count[2];
    uint8_t buffer[64];
} sph_sha1_ctx;

#define SPH_SHA1_ROL(val, bits) (((val) << (bits)) | ((val) >> (32 - (bits))))

static void sph_sha1_transform(uint32_t state[5], const uint8_t buffer[64]) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    uint32_t block[80];

    for (int i = 0; i < 16; ++i) {
        block[i] = ((uint32_t)buffer[i * 4] << 24) |
                   ((uint32_t)buffer[i * 4 + 1] << 16) |
                   ((uint32_t)buffer[i * 4 + 2] << 8) |
                   ((uint32_t)buffer[i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
        block[i] = SPH_SHA1_ROL(block[i - 3] ^ block[i - 8] ^ block[i - 14] ^ block[i - 16], 1);
    }

    for (int i = 0; i < 20; ++i) {
        uint32_t t = SPH_SHA1_ROL(a, 5) + ((b & c) | (~b & d)) + e + block[i] + 0x5A827999;
        e = d; d = c; c = SPH_SHA1_ROL(b, 30); b = a; a = t;
    }
    for (int i = 20; i < 40; ++i) {
        uint32_t t = SPH_SHA1_ROL(a, 5) + (b ^ c ^ d) + e + block[i] + 0x6ED9EBA1;
        e = d; d = c; c = SPH_SHA1_ROL(b, 30); b = a; a = t;
    }
    for (int i = 40; i < 60; ++i) {
        uint32_t t = SPH_SHA1_ROL(a, 5) + ((b & c) | (b & d) | (c & d)) + e + block[i] + 0x8F1BBCDC;
        e = d; d = c; c = SPH_SHA1_ROL(b, 30); b = a; a = t;
    }
    for (int i = 60; i < 80; ++i) {
        uint32_t t = SPH_SHA1_ROL(a, 5) + (b ^ c ^ d) + e + block[i] + 0xCA62C1D6;
        e = d; d = c; c = SPH_SHA1_ROL(b, 30); b = a; a = t;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

static void sph_sha1_init(sph_sha1_ctx* ctx) {
    ctx->state[0] = 0x67452301;
    ctx->state[1] = 0xEFCDAB89;
    ctx->state[2] = 0x98BADCFE;
    ctx->state[3] = 0x10325476;
    ctx->state[4] = 0xC3D2E1F0;
    ctx->count[0] = ctx->count[1] = 0;
}

static void sph_sha1_update(sph_sha1_ctx* ctx, const uint8_t* data, size_t len) {
    uint32_t i, j = (ctx->count[0] >> 3) & 63;
    if ((ctx->count[0] += (uint32_t)(len << 3)) < (len << 3)) ctx->count[1]++;
    ctx->count[1] += (uint32_t)(len >> 29);
    if ((j + len) > 63) {
        memcpy(&ctx->buffer[j], data, (i = 64 - j));
        sph_sha1_transform(ctx->state, ctx->buffer);
        for (; i + 63 < len; i += 64) {
            sph_sha1_transform(ctx->state, &data[i]);
        }
        j = 0;
    } else {
        i = 0;
    }
    memcpy(&ctx->buffer[j], &data[i], len - i);
}

static void sph_sha1_final(uint8_t digest[20], sph_sha1_ctx* ctx) {
    uint8_t finalcount[8];
    for (int i = 0; i < 8; ++i) {
        finalcount[i] = (uint8_t)((ctx->count[(i >= 4 ? 0 : 1)] >> ((3 - (i & 3)) * 8)) & 255);
    }
    uint8_t c = 0200;
    sph_sha1_update(ctx, &c, 1);
    while ((ctx->count[0] & 504) != 448) {
        c = 0000;
        sph_sha1_update(ctx, &c, 1);
    }
    sph_sha1_update(ctx, finalcount, 8);
    for (int i = 0; i < 20; ++i) {
        digest[i] = (uint8_t)((ctx->state[i >> 2] >> ((3 - (i & 3)) * 8)) & 255);
    }
}

static const char kBase64Table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void sph_base64_encode(const uint8_t* src, size_t len, char* dst) {
    size_t i = 0, j = 0;
    for (; i + 2 < len; i += 3) {
        dst[j++] = kBase64Table[(src[i] >> 2) & 0x3F];
        dst[j++] = kBase64Table[((src[i] & 0x3) << 4) | ((src[i + 1] >> 4) & 0x0F)];
        dst[j++] = kBase64Table[((src[i + 1] & 0xF) << 2) | ((src[i + 2] >> 6) & 0x03)];
        dst[j++] = kBase64Table[src[i + 2] & 0x3F];
    }
    if (i < len) {
        dst[j++] = kBase64Table[(src[i] >> 2) & 0x3F];
        if (i + 1 < len) {
            dst[j++] = kBase64Table[((src[i] & 0x3) << 4) | ((src[i + 1] >> 4) & 0x0F)];
            dst[j++] = kBase64Table[(src[i + 1] & 0xF) << 2];
        } else {
            dst[j++] = kBase64Table[(src[i] & 0x3) << 4];
            dst[j++] = '=';
        }
        dst[j++] = '=';
    }
    dst[j] = '\0';
}

static void sph_compute_ws_accept(const char* key, char* out_accept) {
    static const char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char combined[256];
    snprintf(combined, sizeof(combined), "%s%s", key, kGuid);

    sph_sha1_ctx ctx;
    sph_sha1_init(&ctx);
    sph_sha1_update(&ctx, (const uint8_t*)combined, strlen(combined));
    uint8_t hash[20];
    sph_sha1_final(hash, &ctx);

    sph_base64_encode(hash, 20, out_accept);
}

// ============================================================================
// Network I/O Helpers
// ============================================================================

#if defined(_WIN32)
static void sph_ws_ensure_wsa(void) {
    static int initialized = 0;
    if (!initialized) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        initialized = 1;
    }
}
#else
static void sph_ws_ensure_wsa(void) {}
#endif

static int sph_ws_send_all(SOCKET s, const uint8_t* buf, int64_t len) {
    int64_t total = 0;
#if !defined(_WIN32) && defined(MSG_NOSIGNAL)
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    while (total < len) {
        int sent = send(s, (const char*)(buf + total), (int)(len - total), flags);
        if (sent <= 0) return -1;
        total += sent;
    }
    return 0;
}

static int sph_ws_poll_in(SOCKET s, int32_t timeout_ms) {
#if defined(_WIN32)
    WSAPOLLFD pfd;
    pfd.fd = s;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    return WSAPoll(&pfd, 1, timeout_ms);
#else
    struct pollfd pfd;
    pfd.fd = s;
    pfd.events = POLLIN;
    pfd.revents = 0;
    return poll(&pfd, 1, timeout_ms);
#endif
}

static int sph_ws_recv_exact_timeout(sph_ws_client* ws, uint8_t* buf, int64_t len, int32_t timeout_ms) {
    int64_t total = 0;
    if (ws->leftover && ws->leftover_off < ws->leftover_len) {
        size_t avail = ws->leftover_len - ws->leftover_off;
        size_t take = ((size_t)len < avail) ? (size_t)len : avail;
        memcpy(buf, ws->leftover + ws->leftover_off, take);
        ws->leftover_off += take;
        total += (int64_t)take;
        if (ws->leftover_off >= ws->leftover_len) {
            free(ws->leftover);
            ws->leftover = NULL;
            ws->leftover_len = 0;
            ws->leftover_off = 0;
        }
    }
    int32_t effective_timeout = (timeout_ms > 0) ? timeout_ms : 5000;
    int64_t deadline = sph_time_millis() + (int64_t)effective_timeout;
    while (total < len) {
        int64_t rem = deadline - sph_time_millis();
        if (rem <= 0) return -1;
        int ready = sph_ws_poll_in(ws->fd, (int32_t)rem);
        if (ready <= 0) return -1;
        int r = recv(ws->fd, (char*)(buf + total), (int)(len - total), 0);
        if (r <= 0) return -1;
        total += r;
    }
    return 0;
}

// ============================================================================
// Frame Transmission & Reception
// ============================================================================

static int32_t sph_ws_send_frame(sph_ws_client* ws, int opcode, int is_masked, const uint8_t* data, int64_t len) {
    if (!ws || !ws->is_open || ws->fd == INVALID_SOCKET) return -1;

    uint8_t header[14];
    int header_len = 0;

    header[0] = (uint8_t)(0x80 | (opcode & 0x0F)); // FIN=1

    uint8_t mask_bit = is_masked ? 0x80 : 0x00;
    if (len <= 125) {
        header[1] = (uint8_t)(mask_bit | len);
        header_len = 2;
    } else if (len <= 65535) {
        header[1] = (uint8_t)(mask_bit | 126);
        header[2] = (uint8_t)((len >> 8) & 0xFF);
        header[3] = (uint8_t)(len & 0xFF);
        header_len = 4;
    } else {
        header[1] = (uint8_t)(mask_bit | 127);
        for (int i = 0; i < 8; ++i) {
            header[2 + i] = (uint8_t)((len >> ((7 - i) * 8)) & 0xFF);
        }
        header_len = 10;
    }

    uint8_t mask_key[4] = { 0 };
    if (is_masked) {
        uint32_t rnd = sph_random_u32();
        mask_key[0] = (uint8_t)(rnd & 0xFF);
        mask_key[1] = (uint8_t)((rnd >> 8) & 0xFF);
        mask_key[2] = (uint8_t)((rnd >> 16) & 0xFF);
        mask_key[3] = (uint8_t)((rnd >> 24) & 0xFF);
        memcpy(header + header_len, mask_key, 4);
        header_len += 4;
    }

    if (sph_ws_send_all(ws->fd, header, header_len) != 0) {
        ws->is_open = 0;
        return -1;
    }

    if (len > 0) {
        if (is_masked) {
            uint8_t* masked_payload = (uint8_t*)malloc((size_t)len);
            if (!masked_payload) return -1;
            for (int64_t i = 0; i < len; ++i) {
                masked_payload[i] = data[i] ^ mask_key[i % 4];
            }
            int res = sph_ws_send_all(ws->fd, masked_payload, len);
            free(masked_payload);
            if (res != 0) {
                ws->is_open = 0;
                return -1;
            }
        } else {
            if (sph_ws_send_all(ws->fd, data, len) != 0) {
                ws->is_open = 0;
                return -1;
            }
        }
    }
    return 0;
}

// ============================================================================
// Public WebSocket API
// ============================================================================

static int sph_ws_header_safe(const char* s) {
    if (!s) return 1;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p == '\r' || *p == '\n' || *p < 0x20 || *p == 0x7f) return 0;
    }
    return 1;
}

#define SPH_WS_MAX_FRAME_BYTES (16 * 1024 * 1024)

static int sph_ws_strncasecmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)tolower((unsigned char)a[i]);
        unsigned char cb = (unsigned char)tolower((unsigned char)b[i]);
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == '\0') return 0;
    }
    return 0;
}

static int sph_ws_validate_utf8(const uint8_t* data, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = data[i];
        if (c <= 0x7F) {
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len || c < 0xC2 || (data[i + 1] & 0xC0) != 0x80) return 0;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len) return 0;
            uint8_t c1 = data[i + 1], c2 = data[i + 2];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) return 0;
            if (c == 0xE0 && c1 < 0xA0) return 0;
            if (c == 0xED && c1 >= 0xA0) return 0;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len || c > 0xF4) return 0;
            uint8_t c1 = data[i + 1], c2 = data[i + 2], c3 = data[i + 3];
            if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) return 0;
            if (c == 0xF0 && c1 < 0x90) return 0;
            if (c == 0xF4 && c1 > 0x8F) return 0;
            i += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

sph_ws_client* sph_ws_connect(const char* host, int32_t port, const char* path) {
    if (!host || port <= 0 || port > 65535) return NULL;
    if (!sph_ws_header_safe(host) || !sph_ws_header_safe(path)) return NULL;
    sph_ws_ensure_wsa();

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", (int)port);

    struct addrinfo* res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return NULL;
    }

    SOCKET s = INVALID_SOCKET;
    for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        SOCKET cand = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (cand == INVALID_SOCKET) continue;
#if !defined(_WIN32)
        int fflags = fcntl(cand, F_GETFD);
        if (fflags >= 0) (void)fcntl(cand, F_SETFD, fflags | FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(cand, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#endif
        if (connect(cand, ai->ai_addr, (socklen_t)ai->ai_addrlen) != SOCKET_ERROR) {
            s = cand;
            break;
        }
        closesocket(cand);
    }
    freeaddrinfo(res);
    if (s == INVALID_SOCKET) return NULL;

    uint8_t random_bytes[16];
    for (int i = 0; i < 4; ++i) {
        uint32_t r = sph_random_u32();
        memcpy(random_bytes + i * 4, &r, 4);
    }
    char ws_key[32];
    sph_base64_encode(random_bytes, 16, ws_key);

    const char* req_path = (path && *path) ? path : "/";
    char req[1024];
    int req_len = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n",
        req_path, host, (int)port, ws_key);
    if (req_len <= 0 || req_len >= (int)sizeof(req)) {
        closesocket(s);
        return NULL;
    }

    if (sph_ws_send_all(s, (const uint8_t*)req, req_len) != 0) {
        closesocket(s);
        return NULL;
    }

    char resp[2048];
    int total_read = 0;
    const char* hdr_end = NULL;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = recv(s, resp + total_read, (int)(sizeof(resp) - 1 - total_read), 0);
        if (r <= 0) break;
        total_read += r;
        resp[total_read] = '\0';
        hdr_end = strstr(resp, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end || strncmp(resp, "HTTP/1.1 101", 12) != 0) {
        closesocket(s);
        return NULL;
    }

    char expected_accept[64];
    sph_compute_ws_accept(ws_key, expected_accept);
    int accept_ok = 0;
    for (const char* p = resp; p < hdr_end; ++p) {
        if ((p == resp || p[-1] == '\n') && (size_t)(hdr_end - p) >= 21 &&
            sph_ws_strncasecmp(p, "sec-websocket-accept:", 21) == 0) {
            const char* val = p + 21;
            while (val < hdr_end && (*val == ' ' || *val == '\t')) val++;
            const char* line_end = strstr(val, "\r\n");
            if (!line_end || line_end > hdr_end) line_end = hdr_end;
            while (line_end > val && (line_end[-1] == ' ' || line_end[-1] == '\t')) line_end--;
            size_t vlen = (size_t)(line_end - val);
            if (vlen == strlen(expected_accept) && memcmp(val, expected_accept, vlen) == 0) {
                accept_ok = 1;
            }
            break;
        }
    }
    if (!accept_ok) {
        closesocket(s);
        return NULL;
    }

    sph_ws_client* client = (sph_ws_client*)calloc(1, sizeof(sph_ws_client));
    if (!client) {
        closesocket(s);
        return NULL;
    }
    client->fd = s;
    client->is_server = 0;
    client->is_open = 1;
    const char* after_hdr = hdr_end + 4;
    size_t extra_len = (size_t)(resp + total_read - after_hdr);
    if (extra_len > 0) {
        client->leftover = (uint8_t*)malloc(extra_len);
        if (client->leftover) {
            memcpy(client->leftover, after_hdr, extra_len);
            client->leftover_len = extra_len;
            client->leftover_off = 0;
        }
    }
    return client;
}

int32_t sph_ws_is_open(const sph_ws_client* ws) {
    return (ws && ws->is_open && ws->fd != INVALID_SOCKET) ? 1 : 0;
}

void sph_ws_close(sph_ws_client* ws) {
    if (!ws) return;
    if (ws->fd != INVALID_SOCKET) {
        if (ws->is_open) {
            sph_ws_send_frame(ws, 0x8, !ws->is_server, NULL, 0); // Close frame
        }
        closesocket(ws->fd);
        ws->fd = INVALID_SOCKET;
        ws->is_open = 0;
    }
    if (ws->last_text) {
        free(ws->last_text);
        ws->last_text = NULL;
    }
    if (ws->last_binary) {
        sph_buffer_free(ws->last_binary);
        ws->last_binary = NULL;
    }
    if (ws->leftover) {
        free(ws->leftover);
        ws->leftover = NULL;
    }
    free(ws);
}

int32_t sph_ws_send_text(sph_ws_client* ws, const char* text) {
    if (!ws || !text) return -1;
    return sph_ws_send_frame(ws, 0x1, !ws->is_server, (const uint8_t*)text, (int64_t)strlen(text));
}

int32_t sph_ws_send_binary(sph_ws_client* ws, const uint8_t* data, int64_t len) {
    if (!ws || !data || len < 0) return -1;
    return sph_ws_send_frame(ws, 0x2, !ws->is_server, data, len);
}

int32_t sph_ws_send_ping(sph_ws_client* ws) {
    if (!ws) return -1;
    return sph_ws_send_frame(ws, 0x9, !ws->is_server, NULL, 0);
}

int32_t sph_ws_send_pong(sph_ws_client* ws, const uint8_t* payload, int64_t len) {
    if (!ws) return -1;
    return sph_ws_send_frame(ws, 0xA, !ws->is_server, payload, len);
}

int32_t sph_ws_validate_frame_header(uint8_t b0, uint8_t b1, int64_t payload_len, int32_t is_server) {
    uint8_t fin = (b0 & 0x80) != 0;
    uint8_t rsv = (b0 & 0x70);
    uint8_t opcode = (b0 & 0x0F);
    uint8_t is_masked = (b1 & 0x80) != 0;

    if (rsv != 0) return -1; // RFC 6455 §5.2: RSV1-3 must be 0 without negotiated extensions
    if (!(opcode <= 0x2 || opcode == 0x8 || opcode == 0x9 || opcode == 0xA)) return -1;
    if ((opcode & 0x8) != 0) {
        if (!fin) return -1; // Control frames MUST NOT be fragmented
        if (payload_len > 125) return -1; // Control frames <= 125 bytes
    }
    if (is_server && !is_masked) return -1; // RFC 6455 §5.1: client->server frames MUST be masked
    if (!is_server && is_masked) return -1; // RFC 6455 §5.1: server->client frames MUST NOT be masked
    if (payload_len < 0 || payload_len > SPH_WS_MAX_FRAME_BYTES) return -1;
    return 0;
}

int32_t sph_ws_recv(sph_ws_client* ws, int32_t timeout_ms) {
    if (!ws || !ws->is_open || ws->fd == INVALID_SOCKET) return -1;

    uint8_t* frag_buf = NULL;
    size_t frag_len = 0;
    int frag_opcode = -1;

    for (int iter = 0; iter < 64; ++iter) {
        if (!(ws->leftover && ws->leftover_off < ws->leftover_len)) {
            int ready = sph_ws_poll_in(ws->fd, timeout_ms);
            if (ready <= 0) {
                free(frag_buf);
                return (frag_opcode < 0) ? 0 : -1;
            }
        }

        uint8_t header[2];
        if (sph_ws_recv_exact_timeout(ws, header, 2, timeout_ms) != 0) {
            free(frag_buf);
            ws->is_open = 0;
            return -1;
        }

        int fin = (header[0] & 0x80) != 0;
        int opcode = header[0] & 0x0F;
        int is_masked = (header[1] & 0x80) != 0;
        int64_t payload_len = header[1] & 0x7F;

        if (sph_ws_validate_frame_header(header[0], header[1], payload_len, ws->is_server) != 0) {
            free(frag_buf);
            ws->is_open = 0;
            return -1;
        }

        if (payload_len == 126) {
            uint8_t ext[2];
            if (sph_ws_recv_exact_timeout(ws, ext, 2, timeout_ms) != 0) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
            payload_len = ((int64_t)ext[0] << 8) | ext[1];
            if (payload_len < 126) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
        } else if (payload_len == 127) {
            uint8_t ext[8];
            if (sph_ws_recv_exact_timeout(ws, ext, 8, timeout_ms) != 0) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
            if ((ext[0] & 0x80) != 0) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
            payload_len = 0;
            for (int i = 0; i < 8; ++i) {
                payload_len = (payload_len << 8) | ext[i];
            }
            if (payload_len < 65536) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
        }

        if (sph_ws_validate_frame_header(header[0], header[1], payload_len, ws->is_server) != 0) {
            free(frag_buf);
            ws->is_open = 0;
            return -1;
        }

        uint8_t mask_key[4] = { 0 };
        if (is_masked) {
            if (sph_ws_recv_exact_timeout(ws, mask_key, 4, timeout_ms) != 0) {
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
        }

        uint8_t* payload = NULL;
        if (payload_len > 0) {
            payload = (uint8_t*)malloc((size_t)payload_len + 1);
            if (!payload) {
                free(frag_buf);
                return -1;
            }
            if (sph_ws_recv_exact_timeout(ws, payload, payload_len, timeout_ms) != 0) {
                free(payload);
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
            if (is_masked) {
                for (int64_t i = 0; i < payload_len; ++i) {
                    payload[i] ^= mask_key[i % 4];
                }
            }
            payload[payload_len] = '\0';
        }

        if (opcode == 0x8) {
            free(payload);
            free(frag_buf);
            ws->is_open = 0;
            return 8;
        } else if (opcode == 0x9) {
            sph_ws_send_pong(ws, payload, payload_len);
            free(payload);
            continue;
        } else if (opcode == 0xA) {
            free(payload);
            if (frag_opcode < 0) return 0;
            continue;
        } else if (opcode == 0x0) {
            if (frag_opcode < 0) {
                free(payload);
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
        } else if (opcode == 0x1 || opcode == 0x2) {
            if (frag_opcode >= 0) {
                free(payload);
                free(frag_buf);
                ws->is_open = 0;
                return -1;
            }
            frag_opcode = opcode;
        } else {
            free(payload);
            free(frag_buf);
            return opcode;
        }

        if (frag_len + (size_t)payload_len > SPH_WS_MAX_FRAME_BYTES) {
            free(payload);
            free(frag_buf);
            ws->is_open = 0;
            return -1;
        }
        uint8_t* grown = (uint8_t*)realloc(frag_buf, frag_len + (size_t)payload_len + 1);
        if (!grown) {
            free(payload);
            free(frag_buf);
            return -1;
        }
        frag_buf = grown;
        if (payload_len > 0 && payload) {
            memcpy(frag_buf + frag_len, payload, (size_t)payload_len);
            frag_len += (size_t)payload_len;
        }
        frag_buf[frag_len] = '\0';
        free(payload);

        if (fin) {
            if (frag_opcode == 0x1) {
                if (!sph_ws_validate_utf8(frag_buf, frag_len)) {
                    free(frag_buf);
                    ws->is_open = 0;
                    return -1;
                }
                if (ws->last_text) free(ws->last_text);
                ws->last_text = (char*)frag_buf;
                return 1;
            } else {
                if (ws->last_binary) sph_buffer_free(ws->last_binary);
                ws->last_binary = sph_buffer_from_raw(frag_buf, (int64_t)frag_len);
                free(frag_buf);
                return 2;
            }
        }
    }

    free(frag_buf);
    ws->is_open = 0;
    return -1;
}

const char* sph_ws_get_message(const sph_ws_client* ws) {
    return (ws && ws->last_text) ? ws->last_text : "";
}

sph_byte_buffer* sph_ws_get_binary(const sph_ws_client* ws) {
    return ws ? ws->last_binary : NULL;
}

// Server Upgrade Handshake
sph_ws_client* sph_ws_accept_upgrade(int32_t client_fd, const char* http_request) {
    if (client_fd < 0 || !http_request) return NULL;

    const char* key_header = strstr(http_request, "Sec-WebSocket-Key:");
    if (!key_header) key_header = strstr(http_request, "sec-websocket-key:");
    if (!key_header) return NULL;

    key_header += 18;
    while (*key_header == ' ') key_header++;
    char key[64] = { 0 };
    int k = 0;
    while (*key_header && *key_header != '\r' && *key_header != '\n' && k < 63) {
        key[k++] = *key_header++;
    }
    key[k] = '\0';

    char accept_key[64];
    sph_compute_ws_accept(key, accept_key);

    char resp[512];
    int resp_len = snprintf(resp, sizeof(resp),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n",
        accept_key);

    if (sph_ws_send_all((SOCKET)client_fd, (const uint8_t*)resp, resp_len) != 0) {
        return NULL;
    }

    sph_ws_client* client = (sph_ws_client*)calloc(1, sizeof(sph_ws_client));
    if (!client) return NULL;
    client->fd = (SOCKET)client_fd;
    client->is_server = 1;
    client->is_open = 1;
    return client;
}

