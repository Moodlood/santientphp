#if !defined(SPH_CORE_INCLUDED)
#include "../core/core.h"
#include "../pal.h"
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#define SPH_NET_MAX_REQUEST_BYTES (1024 * 1024)
#define SPH_NET_MAX_RESPONSE_BYTES (16 * 1024 * 1024)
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

    if (seen_cl && seen_te) return -1; // CL+TE HTTP smuggling rejection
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
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET((SOCKET)fd, &fds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int res = select(fd + 1, &fds, NULL, NULL, (timeout_ms >= 0) ? &tv : NULL);
    return res > 0 ? 1 : 0;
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

static char* sph_http_request(const char* url, const char* post_body) {
    if (!url) return strdup("");
    if (strncmp(url, "mock://", 7) == 0 || strncmp(url, "http://mock/", 12) == 0) {
        if (post_body) {
            char buf[512];
            snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"post\",\"data\":\"%s\"}", post_body);
            return strdup(buf);
        }
        return strdup("{\"status\":\"ok\",\"service\":\"SantientPHP Net\"}");
    }

    HMODULE hWinHttp = LoadLibraryA("winhttp.dll");
    if (hWinHttp) {
        typedef void* (*pfn_WinHttpOpen)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
        typedef void* (*pfn_WinHttpConnect)(void*, LPCWSTR, unsigned short, DWORD);
        typedef void* (*pfn_WinHttpOpenRequest)(void*, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
        typedef BOOL (*pfn_WinHttpSendRequest)(void*, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
        typedef BOOL (*pfn_WinHttpReceiveResponse)(void*, LPVOID);
        typedef BOOL (*pfn_WinHttpReadData)(void*, LPVOID, DWORD, LPDWORD);
        typedef BOOL (*pfn_WinHttpCloseHandle)(void*);

        pfn_WinHttpOpen fn_Open = (pfn_WinHttpOpen)(void*)GetProcAddress(hWinHttp, "WinHttpOpen");
        pfn_WinHttpConnect fn_Connect = (pfn_WinHttpConnect)(void*)GetProcAddress(hWinHttp, "WinHttpConnect");
        pfn_WinHttpOpenRequest fn_OpenRequest = (pfn_WinHttpOpenRequest)(void*)GetProcAddress(hWinHttp, "WinHttpOpenRequest");
        pfn_WinHttpSendRequest fn_SendRequest = (pfn_WinHttpSendRequest)(void*)GetProcAddress(hWinHttp, "WinHttpSendRequest");
        pfn_WinHttpReceiveResponse fn_ReceiveResponse = (pfn_WinHttpReceiveResponse)(void*)GetProcAddress(hWinHttp, "WinHttpReceiveResponse");
        pfn_WinHttpReadData fn_ReadData = (pfn_WinHttpReadData)(void*)GetProcAddress(hWinHttp, "WinHttpReadData");
        typedef BOOL (WINAPI *pfn_WinHttpSetTimeouts)(void*, int, int, int, int);
        pfn_WinHttpCloseHandle fn_CloseHandle = (pfn_WinHttpCloseHandle)(void*)GetProcAddress(hWinHttp, "WinHttpCloseHandle");
        pfn_WinHttpSetTimeouts fn_SetTimeouts = (pfn_WinHttpSetTimeouts)(void*)GetProcAddress(hWinHttp, "WinHttpSetTimeouts");

        if (fn_Open && fn_Connect && fn_OpenRequest && fn_SendRequest && fn_ReceiveResponse && fn_ReadData && fn_CloseHandle) {
            int is_https = (strncmp(url, "https://", 8) == 0);
            const char* host_start = url + (is_https ? 8 : (strncmp(url, "http://", 7) == 0 ? 7 : 0));
            const char* slash = strchr(host_start, '/');
            char host[256];
            char path[1024];
            if (slash) {
                size_t host_len = (size_t)(slash - host_start);
                if (host_len >= sizeof(host)) host_len = sizeof(host) - 1;
                strncpy(host, host_start, host_len);
                host[host_len] = '\0';
                strncpy(path, slash, sizeof(path) - 1);
                path[sizeof(path) - 1] = '\0';
            } else {
                strncpy(host, host_start, sizeof(host) - 1);
                host[sizeof(host) - 1] = '\0';
                strcpy(path, "/");
            }

            wchar_t wHost[256];
            wchar_t wPath[1024];
            MultiByteToWideChar(CP_UTF8, 0, host, -1, wHost, 256);
            MultiByteToWideChar(CP_UTF8, 0, path, -1, wPath, 1024);

            void* hSession = fn_Open(L"SantientPHP/1.0", 1, NULL, NULL, 0);
            if (hSession) {
                if (fn_SetTimeouts) {
                    fn_SetTimeouts(hSession, 5000, 10000, 15000, 15000);
                }
                void* hConnect = fn_Connect(hSession, wHost, is_https ? 443 : 80, 0);
                if (hConnect) {
                    LPCWSTR verb = post_body ? L"POST" : L"GET";
                    DWORD flags = is_https ? 0x00800000 : 0;
                    void* hRequest = fn_OpenRequest(hConnect, verb, wPath, NULL, NULL, NULL, flags);
                    if (hRequest) {
                        LPCWSTR hdrs = post_body ? L"Content-Type: application/x-www-form-urlencoded\r\n" : NULL;
                        DWORD hdr_len = hdrs ? (DWORD)wcslen(hdrs) : 0;
                        DWORD body_len = post_body ? (DWORD)strlen(post_body) : 0;
                        if (fn_SendRequest(hRequest, hdrs, hdr_len, (LPVOID)post_body, body_len, body_len, 0)) {
                            if (fn_ReceiveResponse(hRequest, NULL)) {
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
                                    fn_CloseHandle(hRequest);
                                    fn_CloseHandle(hConnect);
                                    fn_CloseHandle(hSession);
                                    FreeLibrary(hWinHttp);
                                    return resp_buf;
                                }
                            }
                        }
                        fn_CloseHandle(hRequest);
                    }
                    fn_CloseHandle(hConnect);
                }
                fn_CloseHandle(hSession);
            }
            FreeLibrary(hWinHttp);
        }
    }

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
#include <poll.h>

int32_t sph_net_listen(int32_t port) {
    if (port <= 0 || port > 65535) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int opt = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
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
        ssize_t s = send(client_fd, (const char*)(data + total), (size_t)(len - total), 0);
        if (s <= 0) return -1;
        total += s;
    }
    return 0;
}

char* sph_http_get(const char* url) {
    if (!url) return strdup("");
    if (strncmp(url, "mock://", 7) == 0 || strncmp(url, "http://mock/", 12) == 0) {
        return strdup("{\"status\":\"ok\",\"service\":\"SantientPHP Net\"}");
    }
    return strdup("");
}

char* sph_http_post(const char* url, const char* body) {
    if (!url) return strdup("");
    if (strncmp(url, "mock://", 7) == 0 || strncmp(url, "http://mock/", 12) == 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "{\"status\":\"ok\",\"action\":\"post\",\"data\":\"%s\"}", body ? body : "");
        return strdup(buf);
    }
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

