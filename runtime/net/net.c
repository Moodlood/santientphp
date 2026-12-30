#if !defined(SPH_CORE_INCLUDED)
#include "../core/core.h"
#include "../pal.h"
#include <ctype.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#define SPH_NET_MAX_REQUEST_BYTES (1024 * 1024)
#define SPH_NET_MAX_RESPONSE_BYTES (64 * 1024 * 1024)
#define SPH_NET_MAX_REQUEST_LINE 8192
#define SPH_NET_MAX_HEADER_BYTES 65536
#define SPH_NET_MAX_HEADERS 128

static int sph_ascii_strncasecmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == '\0') return 0;
    }
    return 0;
}

int32_t sph_http_validate_request(const char* raw_req, int64_t* out_content_length) {
    if (out_content_length) *out_content_length = 0;
    if (!raw_req || !raw_req[0]) return -1;

    const char* hdr_end = strstr(raw_req, "\r\n\r\n");
    if (!hdr_end) {
        size_t cur_len = strlen(raw_req);
        if (cur_len > SPH_NET_MAX_HEADER_BYTES) return -1;
        const char* first_crlf = strstr(raw_req, "\r\n");
        if (!first_crlf && cur_len > SPH_NET_MAX_REQUEST_LINE) return -1;
        if (first_crlf && (size_t)(first_crlf - raw_req) > SPH_NET_MAX_REQUEST_LINE) return -1;
        for (size_t i = 0; i < cur_len; ++i) {
            unsigned char ch = (unsigned char)raw_req[i];
            if ((ch < 0x20 && ch != '\r' && ch != '\n' && ch != '\t') || ch == 0x7f) return -1;
        }
        return 0; // Incomplete headers, valid prefix so far
    }

    size_t hdr_block_len = (size_t)(hdr_end - raw_req);
    if (hdr_block_len == 0 || hdr_block_len > SPH_NET_MAX_HEADER_BYTES) return -1;

    const char* line_end = strstr(raw_req, "\r\n");
    if (!line_end || line_end > hdr_end) return -1;
    size_t req_line_len = (size_t)(line_end - raw_req);
    if (req_line_len == 0 || req_line_len > SPH_NET_MAX_REQUEST_LINE) return -1;

    // Require "METHOD SP TARGET SP HTTP/1.x" structure cleanly
    const char* sp1 = (const char*)memchr(raw_req, ' ', req_line_len);
    if (!sp1 || sp1 == raw_req) return -1;
    size_t rem_len = req_line_len - (size_t)(sp1 + 1 - raw_req);
    const char* sp2 = (const char*)memchr(sp1 + 1, ' ', rem_len);
    if (!sp2 || sp2 == sp1 + 1) return -1;
    size_t ver_len = (size_t)(line_end - (sp2 + 1));
    if (ver_len != 8 || (strncmp(sp2 + 1, "HTTP/1.1", 8) != 0 && strncmp(sp2 + 1, "HTTP/1.0", 8) != 0)) {
        return -1;
    }
    for (size_t i = 0; i < req_line_len; ++i) {
        unsigned char ch = (unsigned char)raw_req[i];
        if (ch < 0x20 || ch == 0x7f) return -1;
    }

    int header_count = 0;
    int seen_cl = 0;
    int seen_te = 0;
    int64_t content_length = 0;
    const char* cur = line_end + 2;
    while (cur < hdr_end) {
        const char* next_crlf = strstr(cur, "\r\n");
        if (!next_crlf || next_crlf > hdr_end) next_crlf = hdr_end;
        size_t line_len = (size_t)(next_crlf - cur);
        if (line_len == 0) break;
        if (++header_count > SPH_NET_MAX_HEADERS) return -1;

        const char* colon = (const char*)memchr(cur, ':', line_len);
        if (!colon || colon == cur) return -1;
        for (const char* p = cur; p < colon; ++p) {
            unsigned char ch = (unsigned char)*p;
            if (ch <= 0x20 || ch == 0x7f) return -1; // No OWS/ctl in header field-name
        }
        for (const char* p = colon + 1; p < next_crlf; ++p) {
            unsigned char ch = (unsigned char)*p;
            if ((ch < 0x20 && ch != '\t') || ch == 0x7f) return -1;
        }

        size_t name_len = (size_t)(colon - cur);
        const char* val_start = colon + 1;
        const char* val_end = next_crlf;
        while (val_start < val_end && (*val_start == ' ' || *val_start == '\t')) val_start++;
        while (val_end > val_start && (val_end[-1] == ' ' || val_end[-1] == '\t')) val_end--;

        if (name_len == 14 && sph_ascii_strncasecmp(cur, "content-length", 14) == 0) {
            if (val_start == val_end) return -1;
            int64_t parsed = 0;
            for (const char* p = val_start; p < val_end; ++p) {
                if (*p < '0' || *p > '9') return -1;
                int digit = *p - '0';
                if (parsed > (SPH_NET_MAX_REQUEST_BYTES - digit) / 10) return -1;
                parsed = parsed * 10 + digit;
            }
            if (seen_cl && parsed != content_length) return -1; // Conflicting duplicate Content-Length
            seen_cl = 1;
            content_length = parsed;
        } else if (name_len == 17 && sph_ascii_strncasecmp(cur, "transfer-encoding", 17) == 0) {
            seen_te = 1;
        }
        cur = next_crlf + 2;
    }

    if (seen_te) return -1; // Reject Transfer-Encoding smuggling (chunked not supported by fixed-length server reader)
    if (seen_cl && hdr_block_len + 4 + (size_t)content_length > SPH_NET_MAX_REQUEST_BYTES) return -1;

    if (out_content_length) *out_content_length = content_length;
    return 1;
}

static int sph_header_value_is_safe(const char* s) {
    if (!s) return 1;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p == '\r' || *p == '\n' || (*p < 0x20 && *p != '\t') || *p == 0x7f) {
            return 0;
        }
    }
    return 1;
}

static int sph_http_status_reason(int32_t code, const char** out_reason) {
    switch (code) {
        case 200: *out_reason = "OK"; return 1;
        case 201: *out_reason = "Created"; return 1;
        case 204: *out_reason = "No Content"; return 1;
        case 301: *out_reason = "Moved Permanently"; return 1;
        case 302: *out_reason = "Found"; return 1;
        case 400: *out_reason = "Bad Request"; return 1;
        case 401: *out_reason = "Unauthorized"; return 1;
        case 403: *out_reason = "Forbidden"; return 1;
        case 404: *out_reason = "Not Found"; return 1;
        case 413: *out_reason = "Payload Too Large"; return 1;
        case 500: *out_reason = "Internal Server Error"; return 1;
        default: *out_reason = "OK"; return 0;
    }
}

static int sph_parse_http_url(const char* url, int* out_is_https, char* out_host, size_t host_cap,
                              uint16_t* out_port, char* out_path, size_t path_cap) {
    if (!url || !out_is_https || !out_host || !out_port || !out_path) return 0;
    for (const unsigned char* p = (const unsigned char*)url; *p; ++p) {
        if (*p == '\r' || *p == '\n' || *p < 0x20 || *p == 0x7f) return 0;
    }
    int is_https = 0;
    const char* host_start = NULL;
    if (strncmp(url, "https://", 8) == 0) {
        is_https = 1;
        host_start = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        is_https = 0;
        host_start = url + 7;
    } else {
        return 0;
    }
    const char* slash = strchr(host_start, '/');
    const char* query = strchr(host_start, '?');
    const char* authority_end = slash;
    if (!authority_end || (query && query < authority_end)) {
        authority_end = query;
    }
    size_t auth_len = authority_end ? (size_t)(authority_end - host_start) : strlen(host_start);
    if (auth_len == 0 || auth_len >= host_cap) return 0;

    char authority[512];
    if (auth_len >= sizeof(authority)) return 0;
    memcpy(authority, host_start, auth_len);
    authority[auth_len] = '\0';

    uint16_t port = is_https ? 443 : 80;
    if (authority[0] == '[') {
        const char* rbr = strchr(authority, ']');
        if (!rbr || rbr == authority + 1) return 0;
        size_t hlen = (size_t)(rbr - (authority + 1));
        if (hlen >= host_cap) return 0;
        memcpy(out_host, authority + 1, hlen);
        out_host[hlen] = '\0';
        if (rbr[1] == ':') {
            char* endp = NULL;
            long pv = strtol(rbr + 2, &endp, 10);
            if (!rbr[2] || !endp || *endp != '\0' || pv <= 0 || pv > 65535) return 0;
            port = (uint16_t)pv;
        } else if (rbr[1] != '\0') {
            return 0;
        }
    } else {
        const char* colon = strchr(authority, ':');
        if (colon) {
            if (strchr(colon + 1, ':') != NULL) return 0;
            size_t hlen = (size_t)(colon - authority);
            if (hlen == 0 || hlen >= host_cap) return 0;
            memcpy(out_host, authority, hlen);
            out_host[hlen] = '\0';
            char* endp = NULL;
            long pv = strtol(colon + 1, &endp, 10);
            if (!colon[1] || !endp || *endp != '\0' || pv <= 0 || pv > 65535) return 0;
            port = (uint16_t)pv;
        } else {
            memcpy(out_host, authority, auth_len);
            out_host[auth_len] = '\0';
        }
    }

    if (slash) {
        if (strlen(slash) >= path_cap) return 0;
        snprintf(out_path, path_cap, "%s", slash);
    } else if (query) {
        if (strlen(query) + 1 >= path_cap) return 0;
        snprintf(out_path, path_cap, "/%s", query);
    } else {
        snprintf(out_path, path_cap, "/");
    }
    *out_is_https = is_https;
    *out_port = port;
    return 1;
}

#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

static int g_wsa_initialized = 0;
static void sph_ensure_wsa(void) {
    if (!g_wsa_initialized) {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_wsa_initialized = 1;
    }
}

int32_t sph_net_listen(int32_t port) {
    if (port <= 0 || port > 65535) return -1;
    sph_ensure_wsa();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return -1;

    BOOL opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return -1;
    }

    if (listen(s, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(s);
        return -1;
    }

    return (int32_t)s;
}

void sph_net_close(int32_t fd) {
    if (fd >= 0) {
        closesocket((SOCKET)fd);
    }
}

int32_t sph_server_poll_read(int32_t fd, int32_t timeout_ms) {
    if (fd < 0) return 0;
    WSAPOLLFD pfd;
    pfd.fd = (SOCKET)fd;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    int res = WSAPoll(&pfd, 1, timeout_ms);
    return (res > 0 && (pfd.revents & (POLLRDNORM | POLLHUP | POLLERR))) ? 1 : 0;
}

int32_t sph_server_accept(int32_t server_fd, int32_t timeout_ms) {
    if (server_fd < 0) return -1;
    if (timeout_ms >= 0) {
        if (!sph_server_poll_read(server_fd, timeout_ms)) return -1;
    }
    struct sockaddr_in client_addr;
    int addr_len = sizeof(client_addr);
    SOCKET client_sock = accept((SOCKET)server_fd, (struct sockaddr*)&client_addr, &addr_len);
    if (client_sock == INVALID_SOCKET) return -1;
    return (int32_t)client_sock;
}

char* sph_server_read_request(int32_t client_fd, int32_t timeout_ms) {
    if (client_fd < 0) return strdup("");
    int64_t deadline_ms = (timeout_ms >= 0) ? (sph_time_millis() + (int64_t)timeout_ms) : -1;
    size_t cap = 4096;
    size_t total = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return strdup("");
    buf[0] = '\0';

    int headers_done = 0;
    size_t expected_total = 0;

    while (total < SPH_NET_MAX_REQUEST_BYTES) {
        if (deadline_ms >= 0) {
            int64_t rem = deadline_ms - sph_time_millis();
            if (rem <= 0 || !sph_server_poll_read(client_fd, (int32_t)rem)) {
                free(buf);
                return strdup("");
            }
        }
        if (cap - total < 1024 && cap < SPH_NET_MAX_REQUEST_BYTES + 1) {
            size_t next_cap = cap * 2;
            if (next_cap > SPH_NET_MAX_REQUEST_BYTES + 1) next_cap = SPH_NET_MAX_REQUEST_BYTES + 1;
            char* nb = (char*)realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return strdup("");
            }
            buf = nb;
            cap = next_cap;
        }
        if (cap - total <= 1) {
            free(buf);
            return strdup("");
        }
        int r = recv((SOCKET)client_fd, buf + total, (int)(cap - 1 - total), 0);
        if (r <= 0) break;
        if (memchr(buf + total, '\0', (size_t)r) != NULL) {
            free(buf);
            return strdup("");
        }
        total += (size_t)r;
        buf[total] = '\0';

        if (!headers_done) {
            int64_t cl = 0;
            int status = sph_http_validate_request(buf, &cl);
            if (status < 0) {
                free(buf);
                return strdup("");
            }
            if (status == 1) {
                const char* hdr_end = strstr(buf, "\r\n\r\n");
                size_t hdr_bytes = (size_t)(hdr_end - buf) + 4;
                if (cl < 0 || (size_t)cl > SPH_NET_MAX_REQUEST_BYTES - hdr_bytes) {
                    free(buf);
                    return strdup("");
                }
                headers_done = 1;
                expected_total = hdr_bytes + (size_t)cl;
            }
        }
        if (headers_done && total >= expected_total) {
            buf[expected_total] = '\0';
            return buf;
        }
    }
    free(buf);
    return strdup("");
}

int32_t sph_server_write_raw(int32_t client_fd, const uint8_t* data, int64_t len) {
    if (client_fd < 0 || !data || len <= 0) return -1;
    int64_t total = 0;
    while (total < len) {
        int s = send((SOCKET)client_fd, (const char*)(data + total), (int)(len - total), 0);
        if (s <= 0) return -1;
        total += s;
    }
    return 0;
}

int32_t sph_http_raw_request(const char* url, const char* method, const char* headers,
                             const char* body, int32_t timeout_sec,
                             int64_t* out_http_code, char** out_body, int64_t* out_len) {
    if (out_http_code) *out_http_code = 0;
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    if (!url || !url[0]) return -1;

    if (strncmp(url, "mock://", 7) == 0 || strncmp(url, "http://mock/", 12) == 0 || strncmp(url, "https://mock/", 13) == 0) {
        if (out_http_code) *out_http_code = 200;
        char buf[1024];
        if (body && body[0]) {
            snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"post\",\"data\":\"%s\"}", body);
        } else {
            snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"service\":\"SantientPHP Net\"}");
        }
        char* copy = strdup(buf);
        if (!copy) return -1;
        if (out_len) *out_len = (int64_t)strlen(copy);
        if (out_body) *out_body = copy;
        else free(copy);
        return 0;
    }

    int is_https = 0;
    char host[256];
    uint16_t port = 80;
    char path[2048];
    if (!sph_parse_http_url(url, &is_https, host, sizeof(host), &port, path, sizeof(path))) {
        return -1;
    }

    HMODULE hWinHttp = LoadLibraryA("winhttp.dll");
    if (!hWinHttp) return -1;

    typedef void* (WINAPI *pfn_WinHttpOpen)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
    typedef void* (WINAPI *pfn_WinHttpConnect)(void*, LPCWSTR, unsigned short, DWORD);
    typedef void* (WINAPI *pfn_WinHttpOpenRequest)(void*, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
    typedef BOOL (WINAPI *pfn_WinHttpSendRequest)(void*, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
    typedef BOOL (WINAPI *pfn_WinHttpReceiveResponse)(void*, LPVOID);
    typedef BOOL (WINAPI *pfn_WinHttpQueryHeaders)(void*, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
    typedef BOOL (WINAPI *pfn_WinHttpReadData)(void*, LPVOID, DWORD, LPDWORD);
    typedef BOOL (WINAPI *pfn_WinHttpCloseHandle)(void*);
    typedef BOOL (WINAPI *pfn_WinHttpSetTimeouts)(void*, int, int, int, int);

    pfn_WinHttpOpen fn_Open = (pfn_WinHttpOpen)(void*)GetProcAddress(hWinHttp, "WinHttpOpen");
    pfn_WinHttpConnect fn_Connect = (pfn_WinHttpConnect)(void*)GetProcAddress(hWinHttp, "WinHttpConnect");
    pfn_WinHttpOpenRequest fn_OpenRequest = (pfn_WinHttpOpenRequest)(void*)GetProcAddress(hWinHttp, "WinHttpOpenRequest");
    pfn_WinHttpSendRequest fn_SendRequest = (pfn_WinHttpSendRequest)(void*)GetProcAddress(hWinHttp, "WinHttpSendRequest");
    pfn_WinHttpReceiveResponse fn_ReceiveResponse = (pfn_WinHttpReceiveResponse)(void*)GetProcAddress(hWinHttp, "WinHttpReceiveResponse");
    pfn_WinHttpQueryHeaders fn_QueryHeaders = (pfn_WinHttpQueryHeaders)(void*)GetProcAddress(hWinHttp, "WinHttpQueryHeaders");
    pfn_WinHttpReadData fn_ReadData = (pfn_WinHttpReadData)(void*)GetProcAddress(hWinHttp, "WinHttpReadData");
    pfn_WinHttpCloseHandle fn_CloseHandle = (pfn_WinHttpCloseHandle)(void*)GetProcAddress(hWinHttp, "WinHttpCloseHandle");
    pfn_WinHttpSetTimeouts fn_SetTimeouts = (pfn_WinHttpSetTimeouts)(void*)GetProcAddress(hWinHttp, "WinHttpSetTimeouts");

    int32_t rc = -1;
    if (fn_Open && fn_Connect && fn_OpenRequest && fn_SendRequest && fn_ReceiveResponse && fn_ReadData && fn_CloseHandle) {
        wchar_t wHost[256];
        wchar_t wPath[2048];
        wchar_t wVerb[32];
        MultiByteToWideChar(CP_UTF8, 0, host, -1, wHost, 256);
        MultiByteToWideChar(CP_UTF8, 0, path, -1, wPath, 2048);
        const char* verb_cstr = (method && method[0]) ? method : (body ? "POST" : "GET");
        MultiByteToWideChar(CP_UTF8, 0, verb_cstr, -1, wVerb, 32);

        wchar_t* wHdrs = NULL;
        DWORD wHdrLen = 0;
        if (headers && headers[0]) {
            int hl = MultiByteToWideChar(CP_UTF8, 0, headers, -1, NULL, 0);
            if (hl > 0) {
                wHdrs = (wchar_t*)malloc((size_t)hl * sizeof(wchar_t));
                if (wHdrs) {
                    MultiByteToWideChar(CP_UTF8, 0, headers, -1, wHdrs, hl);
                    wHdrLen = (DWORD)(hl - 1);
                }
            }
        } else if (body) {
            wHdrs = L"Content-Type: application/x-www-form-urlencoded\r\n";
            wHdrLen = (DWORD)wcslen(wHdrs);
        }

        void* hSession = fn_Open(L"SantientPHP/0.3.5", 1, NULL, NULL, 0);
        if (hSession) {
            int ms = (timeout_sec > 0) ? (timeout_sec * 1000) : 15000;
            if (fn_SetTimeouts) {
                fn_SetTimeouts(hSession, ms < 5000 ? ms : 5000, ms, ms, ms);
            }
            void* hConnect = fn_Connect(hSession, wHost, port, 0);
            if (hConnect) {
                DWORD flags = is_https ? 0x00800000 : 0;
                void* hRequest = fn_OpenRequest(hConnect, wVerb, wPath, NULL, NULL, NULL, flags);
                if (hRequest) {
                    DWORD body_len = body ? (DWORD)strlen(body) : 0;
                    if (fn_SendRequest(hRequest, wHdrs, wHdrLen, (LPVOID)body, body_len, body_len, 0) &&
                        fn_ReceiveResponse(hRequest, NULL)) {
                        DWORD statusCode = 0;
                        DWORD sz = sizeof(statusCode);
                        if (fn_QueryHeaders) {
                            fn_QueryHeaders(hRequest, 0x20000000 | 19, NULL, &statusCode, &sz, NULL);
                        }
                        size_t total_read = 0;
                        size_t cap = 4096;
                        char* resp_buf = (char*)malloc(cap);
                        if (resp_buf) {
                            DWORD bytes_read = 0;
                            while (total_read < SPH_NET_MAX_RESPONSE_BYTES &&
                                   fn_ReadData(hRequest, resp_buf + total_read, (DWORD)(cap - total_read - 1), &bytes_read) &&
                                   bytes_read > 0) {
                                total_read += bytes_read;
                                if (total_read >= SPH_NET_MAX_RESPONSE_BYTES) break;
                                if (cap - total_read < 1024 && cap < SPH_NET_MAX_RESPONSE_BYTES + 1) {
                                    size_t next_cap = cap * 2;
                                    if (next_cap > SPH_NET_MAX_RESPONSE_BYTES + 1) next_cap = SPH_NET_MAX_RESPONSE_BYTES + 1;
                                    char* new_b = (char*)realloc(resp_buf, next_cap);
                                    if (!new_b) break;
                                    resp_buf = new_b;
                                    cap = next_cap;
                                }
                            }
                            resp_buf[total_read] = '\0';
                            if (out_http_code) *out_http_code = (int64_t)(statusCode ? statusCode : 200);
                            if (out_len) *out_len = (int64_t)total_read;
                            if (out_body) *out_body = resp_buf;
                            else free(resp_buf);
                            rc = 0;
                        }
                    }
                    fn_CloseHandle(hRequest);
                }
                fn_CloseHandle(hConnect);
            }
            fn_CloseHandle(hSession);
        }
        if (headers && headers[0] && wHdrs) {
            free(wHdrs);
        }
    }
    FreeLibrary(hWinHttp);
    return rc;
}

static char* sph_http_request(const char* url, const char* post_body) {
    char* body = NULL;
    int64_t code = 0;
    if (sph_http_raw_request(url, post_body ? "POST" : "GET", NULL, post_body, 15, &code, &body, NULL) == 0 && body) {
        return body;
    }
    if (body) free(body);
    return strdup("");
}

char* sph_http_get(const char* url) {
    return sph_http_request(url, NULL);
}

char* sph_http_post(const char* url, const char* body) {
    return sph_http_request(url, body ? body : "");
}
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

static int sph_posix_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
    return fd;
}

int32_t sph_net_listen(int32_t port) {
    if (port <= 0 || port > 65535) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    sph_posix_set_cloexec(s);
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(s);
        return -1;
    }
    if (listen(s, SOMAXCONN) < 0) {
        close(s);
        return -1;
    }
    return (int32_t)s;
}

void sph_net_close(int32_t fd) {
    if (fd >= 0) {
        close(fd);
    }
}

int32_t sph_server_poll_read(int32_t fd, int32_t timeout_ms) {
    if (fd < 0) return 0;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int res = poll(&pfd, 1, timeout_ms);
    return res > 0 && (pfd.revents & POLLIN) ? 1 : 0;
}

int32_t sph_server_accept(int32_t server_fd, int32_t timeout_ms) {
    if (server_fd < 0) return -1;
    if (timeout_ms >= 0) {
        if (!sph_server_poll_read(server_fd, timeout_ms)) return -1;
    }
    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);
    int client_sock = accept(server_fd, (struct sockaddr*)&client_addr, &addr_len);
    if (client_sock < 0) return -1;
    sph_posix_set_cloexec(client_sock);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(client_sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return client_sock;
}

char* sph_server_read_request(int32_t client_fd, int32_t timeout_ms) {
    if (client_fd < 0) return strdup("");
    int64_t deadline_ms = (timeout_ms >= 0) ? (sph_time_millis() + (int64_t)timeout_ms) : -1;
    size_t cap = 4096;
    size_t total = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return strdup("");
    buf[0] = '\0';

    int headers_done = 0;
    size_t expected_total = 0;

    while (total < SPH_NET_MAX_REQUEST_BYTES) {
        if (deadline_ms >= 0) {
            int64_t rem = deadline_ms - sph_time_millis();
            if (rem <= 0 || !sph_server_poll_read(client_fd, (int32_t)rem)) {
                free(buf);
                return strdup("");
            }
        }
        if (cap - total < 1024 && cap < SPH_NET_MAX_REQUEST_BYTES + 1) {
            size_t next_cap = cap * 2;
            if (next_cap > SPH_NET_MAX_REQUEST_BYTES + 1) next_cap = SPH_NET_MAX_REQUEST_BYTES + 1;
            char* nb = (char*)realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return strdup("");
            }
            buf = nb;
            cap = next_cap;
        }
        if (cap - total <= 1) {
            free(buf);
            return strdup("");
        }
        int r = recv(client_fd, buf + total, (int)(cap - 1 - total), 0);
        if (r <= 0) break;
        if (memchr(buf + total, '\0', (size_t)r) != NULL) {
            free(buf);
            return strdup("");
        }
        total += (size_t)r;
        buf[total] = '\0';

        if (!headers_done) {
            int64_t cl = 0;
            int status = sph_http_validate_request(buf, &cl);
            if (status < 0) {
                free(buf);
                return strdup("");
            }
            if (status == 1) {
                const char* hdr_end = strstr(buf, "\r\n\r\n");
                size_t hdr_bytes = (size_t)(hdr_end - buf) + 4;
                if (cl < 0 || (size_t)cl > SPH_NET_MAX_REQUEST_BYTES - hdr_bytes) {
                    free(buf);
                    return strdup("");
                }
                headers_done = 1;
                expected_total = hdr_bytes + (size_t)cl;
            }
        }
        if (headers_done && total >= expected_total) {
            buf[expected_total] = '\0';
            return buf;
        }
    }
    free(buf);
    return strdup("");
}

int32_t sph_server_write_raw(int32_t client_fd, const uint8_t* data, int64_t len) {
    if (client_fd < 0 || !data || len <= 0) return -1;
    int64_t total = 0;
#ifdef MSG_NOSIGNAL
    int send_flags = MSG_NOSIGNAL;
#else
    int send_flags = 0;
#endif
    while (total < len) {
        ssize_t s = send(client_fd, (const char*)(data + total), (size_t)(len - total), send_flags);
        if (s < 0 && errno == EINTR) continue;
        if (s <= 0) return -1;
        total += s;
    }
    return 0;
}

static int sph_posix_connect_with_timeout(const char* host, uint16_t port, int timeout_ms) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    struct addrinfo* res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }
    int sock = -1;
    for (struct addrinfo* ai = res; ai != NULL; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        sph_posix_set_cloexec(fd);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int cr = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (cr == 0) {
            if (flags >= 0) (void)fcntl(fd, F_SETFL, flags);
            sock = fd;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, timeout_ms > 0 ? timeout_ms : 5000);
            if (pr > 0) {
                int err = 0;
                socklen_t elen = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags);
                    sock = fd;
                    break;
                }
            }
        }
        close(fd);
    }
    freeaddrinfo(res);
    return sock;
}

static int sph_decode_chunked_body(const char* raw, size_t raw_len, char** out_buf, size_t* out_len) {
    char* out = (char*)malloc(raw_len + 1);
    if (!out) return 0;
    size_t pos = 0;
    size_t dst = 0;
    while (pos < raw_len) {
        size_t line_start = pos;
        while (pos + 1 < raw_len && !(raw[pos] == '\r' && raw[pos + 1] == '\n')) pos++;
        if (pos + 1 >= raw_len) {
            free(out);
            return 0;
        }
        size_t chunk_sz = 0;
        int has_digit = 0;
        for (size_t i = line_start; i < pos; ++i) {
            char c = raw[i];
            if (c == ';' || c == ' ' || c == '\t') break;
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            else if (c >= 'A' && c <= 'F') d = 10 + (c - 'A');
            else { free(out); return 0; }
            if (chunk_sz > (SPH_NET_MAX_RESPONSE_BYTES - (size_t)d) / 16) { free(out); return 0; }
            chunk_sz = chunk_sz * 16 + (size_t)d;
            has_digit = 1;
        }
        if (!has_digit) { free(out); return 0; }
        pos += 2;
        if (chunk_sz == 0) {
            out[dst] = '\0';
            *out_buf = out;
            *out_len = dst;
            return 1;
        }
        if (pos + chunk_sz + 2 > raw_len || dst + chunk_sz > SPH_NET_MAX_RESPONSE_BYTES) {
            free(out);
            return 0;
        }
        memcpy(out + dst, raw + pos, chunk_sz);
        dst += chunk_sz;
        pos += chunk_sz;
        if (raw[pos] != '\r' || raw[pos + 1] != '\n') { free(out); return 0; }
        pos += 2;
    }
    free(out);
    return 0;
}

int32_t sph_http_raw_request(const char* url, const char* method, const char* headers,
                             const char* body, int32_t timeout_sec,
                             int64_t* out_http_code, char** out_body, int64_t* out_len) {
    if (out_http_code) *out_http_code = 0;
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    if (!url || !url[0]) return -1;

    if (strncmp(url, "mock://", 7) == 0 || strncmp(url, "http://mock/", 12) == 0 || strncmp(url, "https://mock/", 13) == 0) {
        if (out_http_code) *out_http_code = 200;
        char buf[1024];
        if (body && body[0]) {
            snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"post\",\"data\":\"%s\"}", body);
        } else {
            snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"service\":\"SantientPHP Net\"}");
        }
        char* copy = strdup(buf);
        if (!copy) return -1;
        if (out_len) *out_len = (int64_t)strlen(copy);
        if (out_body) *out_body = copy;
        else free(copy);
        return 0;
    }

    int is_https = 0;
    char host[256];
    uint16_t port = 80;
    char path[2048];
    if (!sph_parse_http_url(url, &is_https, host, sizeof(host), &port, path, sizeof(path))) {
        return -1;
    }
    if (is_https) {
        /* No TLS client in POSIX v0.3 runtime; never downgrade HTTPS to plaintext HTTP */
        return -1;
    }

    int timeout_ms = (timeout_sec > 0) ? (timeout_sec * 1000) : 15000;
    int fd = sph_posix_connect_with_timeout(host, port, timeout_ms);
    if (fd < 0) return -1;

    const char* verb = (method && method[0]) ? method : (body ? "POST" : "GET");
    for (const unsigned char* p = (const unsigned char*)verb; *p; ++p) {
        if (*p <= 0x20 || *p >= 0x7f) { close(fd); return -1; }
    }
    size_t body_len = body ? strlen(body) : 0;

    char host_hdr[300];
    if (strchr(host, ':') != NULL) {
        if (port == 80) snprintf(host_hdr, sizeof(host_hdr), "[%s]", host);
        else snprintf(host_hdr, sizeof(host_hdr), "[%s]:%u", host, (unsigned)port);
    } else {
        if (port == 80) snprintf(host_hdr, sizeof(host_hdr), "%s", host);
        else snprintf(host_hdr, sizeof(host_hdr), "%s:%u", host, (unsigned)port);
    }

    size_t hdr_extra_len = headers ? strlen(headers) : 0;
    size_t req_cap = 1024 + strlen(path) + hdr_extra_len + body_len;
    char* req = (char*)malloc(req_cap);
    if (!req) { close(fd); return -1; }

    int n = snprintf(req, req_cap,
        "%s %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "User-Agent: SantientPHP/0.3.5\r\n"
        "Connection: close\r\n",
        verb, path, host_hdr);
    if (n <= 0 || (size_t)n >= req_cap) { free(req); close(fd); return -1; }
    size_t req_len = (size_t)n;

    int has_ct = 0;
    if (headers && hdr_extra_len > 0) {
        if (strstr(headers, "\r\n\r\n") != NULL || headers[0] == '\r' || headers[0] == '\n') {
            free(req); close(fd); return -1;
        }
        for (size_t i = 0; i < hdr_extra_len; ++i) {
            if (headers[i] == '\0') { free(req); close(fd); return -1; }
            if (i + 13 <= hdr_extra_len && sph_ascii_strncasecmp(headers + i, "content-type:", 13) == 0) {
                has_ct = 1;
            }
        }
        memcpy(req + req_len, headers, hdr_extra_len);
        req_len += hdr_extra_len;
        if (!(hdr_extra_len >= 2 && headers[hdr_extra_len - 2] == '\r' && headers[hdr_extra_len - 1] == '\n')) {
            memcpy(req + req_len, "\r\n", 2);
            req_len += 2;
        }
    }
    if (body) {
        if (!has_ct) {
            int cn = snprintf(req + req_len, req_cap - req_len, "Content-Type: application/x-www-form-urlencoded\r\n");
            if (cn <= 0 || req_len + (size_t)cn >= req_cap) { free(req); close(fd); return -1; }
            req_len += (size_t)cn;
        }
        int ln = snprintf(req + req_len, req_cap - req_len, "Content-Length: %zu\r\n", body_len);
        if (ln <= 0 || req_len + (size_t)ln >= req_cap) { free(req); close(fd); return -1; }
        req_len += (size_t)ln;
    }
    if (req_len + 2 + body_len > req_cap) { free(req); close(fd); return -1; }
    memcpy(req + req_len, "\r\n", 2);
    req_len += 2;
    if (body_len > 0) {
        memcpy(req + req_len, body, body_len);
        req_len += body_len;
    }

    int32_t wrc = sph_server_write_raw(fd, (const uint8_t*)req, (int64_t)req_len);
    free(req);
    if (wrc != 0) { close(fd); return -1; }

    size_t cap = 4096;
    size_t total = 0;
    char* raw_resp = (char*)malloc(cap);
    if (!raw_resp) { close(fd); return -1; }
    int64_t deadline = sph_time_millis() + (int64_t)timeout_ms;
    while (total < SPH_NET_MAX_RESPONSE_BYTES + SPH_NET_MAX_HEADER_BYTES) {
        int64_t rem = deadline - sph_time_millis();
        if (rem <= 0) { free(raw_resp); close(fd); return -1; }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)rem);
        if (pr <= 0) { free(raw_resp); close(fd); return -1; }
        if (cap - total < 1024) {
            size_t next_cap = cap * 2;
            size_t max_cap = SPH_NET_MAX_RESPONSE_BYTES + SPH_NET_MAX_HEADER_BYTES + 1;
            if (next_cap > max_cap) next_cap = max_cap;
            if (next_cap <= cap) break;
            char* nb = (char*)realloc(raw_resp, next_cap);
            if (!nb) { free(raw_resp); close(fd); return -1; }
            raw_resp = nb;
            cap = next_cap;
        }
        ssize_t r = recv(fd, raw_resp + total, cap - 1 - total, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        total += (size_t)r;
    }
    close(fd);
    raw_resp[total] = '\0';

    const char* hdr_end = NULL;
    for (size_t i = 0; i + 4 <= total; ++i) {
        if (raw_resp[i] == '\r' && raw_resp[i + 1] == '\n' && raw_resp[i + 2] == '\r' && raw_resp[i + 3] == '\n') {
            hdr_end = raw_resp + i;
            break;
        }
    }
    if (!hdr_end || strncmp(raw_resp, "HTTP/1.", 7) != 0) {
        free(raw_resp);
        return -1;
    }
    const char* sp = strchr(raw_resp, ' ');
    if (!sp || !isdigit((unsigned char)sp[1]) || !isdigit((unsigned char)sp[2]) || !isdigit((unsigned char)sp[3])) {
        free(raw_resp);
        return -1;
    }
    int64_t status_code = (sp[1] - '0') * 100 + (sp[2] - '0') * 10 + (sp[3] - '0');
    if (status_code < 100 || status_code > 599) {
        free(raw_resp);
        return -1;
    }

    int is_chunked = 0;
    for (const char* p = raw_resp; p < hdr_end; ++p) {
        if ((p == raw_resp || (p[-1] == '\n')) && (size_t)(hdr_end - p) >= 18 &&
            sph_ascii_strncasecmp(p, "transfer-encoding:", 18) == 0) {
            const char* line_end = strstr(p, "\r\n");
            if (!line_end || line_end > hdr_end) line_end = hdr_end;
            for (const char* q = p + 18; q + 7 <= line_end; ++q) {
                if (sph_ascii_strncasecmp(q, "chunked", 7) == 0) {
                    is_chunked = 1;
                    break;
                }
            }
        }
    }

    const char* body_ptr = hdr_end + 4;
    size_t raw_body_len = total - (size_t)(body_ptr - raw_resp);
    char* final_body = NULL;
    size_t final_len = 0;
    if (is_chunked) {
        if (!sph_decode_chunked_body(body_ptr, raw_body_len, &final_body, &final_len)) {
            free(raw_resp);
            return -1;
        }
    } else {
        if (raw_body_len > SPH_NET_MAX_RESPONSE_BYTES) raw_body_len = SPH_NET_MAX_RESPONSE_BYTES;
        final_body = (char*)malloc(raw_body_len + 1);
        if (!final_body) {
            free(raw_resp);
            return -1;
        }
        if (raw_body_len > 0) memcpy(final_body, body_ptr, raw_body_len);
        final_body[raw_body_len] = '\0';
        final_len = raw_body_len;
    }
    free(raw_resp);

    if (out_http_code) *out_http_code = status_code;
    if (out_len) *out_len = (int64_t)final_len;
    if (out_body) *out_body = final_body;
    else free(final_body);
    return 0;
}

char* sph_http_get(const char* url) {
    char* body = NULL;
    int64_t code = 0;
    if (sph_http_raw_request(url, "GET", NULL, NULL, 15, &code, &body, NULL) == 0 && body) {
        return body;
    }
    if (body) free(body);
    return strdup("");
}

char* sph_http_post(const char* url, const char* body) {
    char* resp = NULL;
    int64_t code = 0;
    if (sph_http_raw_request(url, "POST", NULL, body ? body : "", 15, &code, &resp, NULL) == 0 && resp) {
        return resp;
    }
    if (resp) free(resp);
    return strdup("");
}
#endif

int32_t sph_server_write_response_ex(int32_t client_fd, int32_t status_code, const char* content_type, const char* extra_headers, const char* body) {
    if (client_fd < 0) return -1;
    if (!content_type) content_type = "text/plain";
    if (!sph_header_value_is_safe(content_type)) return -1;
    if (status_code < 100 || status_code > 599) status_code = 500;
    if (!body) body = "";

    const char* reason = "OK";
    sph_http_status_reason(status_code, &reason);
    int64_t body_len = (int64_t)strlen(body);

    const char* safe_extra = "";
    if (extra_headers && *extra_headers) {
        if (extra_headers[0] == '\r' || extra_headers[0] == '\n' ||
            strstr(extra_headers, "\r\n\r\n") != NULL || strstr(extra_headers, "\n\n") != NULL) {
            return -1;
        }
        for (const unsigned char* p = (const unsigned char*)extra_headers; *p; ++p) {
            if (*p == '\0' || (*p < 0x20 && *p != '\r' && *p != '\n' && *p != '\t') || *p == 0x7f) {
                return -1;
            }
        }
        safe_extra = extra_headers;
    }

    char header[2048];
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        status_code, reason, content_type, (long long)body_len, safe_extra);
    if (header_len <= 0 || header_len >= (int)sizeof(header)) return -1;
    if (sph_server_write_raw(client_fd, (const uint8_t*)header, (int64_t)header_len) != 0) return -1;
    if (body_len > 0) {
        if (sph_server_write_raw(client_fd, (const uint8_t*)body, body_len) != 0) return -1;
    }
    return 0;
}

int32_t sph_server_write_response(int32_t client_fd, int32_t status_code, const char* content_type, const char* body) {
    return sph_server_write_response_ex(
        client_fd, status_code, content_type,
        "Access-Control-Allow-Origin: *\r\n",
        body);
}

