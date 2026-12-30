#include "epoll_engine.h"
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <sys/epoll.h>
#include <unistd.h>
#include <errno.h>

static inline uint32_t sph_map_epoll_events(uint32_t events) {
    uint32_t ev = 0;
    if (events & SPH_EPOLLIN)  ev |= EPOLLIN;
    if (events & SPH_EPOLLPRI) ev |= EPOLLPRI;
    if (events & SPH_EPOLLOUT) ev |= EPOLLOUT;
    if (events & SPH_EPOLLERR) ev |= EPOLLERR;
    if (events & SPH_EPOLLHUP) ev |= EPOLLHUP;
    if (events & SPH_EPOLLET)  ev |= EPOLLET;
    return ev;
}

int32_t sph_epoll_create(void) {
    return epoll_create1(EPOLL_CLOEXEC);
}

int32_t sph_epoll_add(int32_t epfd, int32_t fd, uint32_t events) {
    if (epfd < 0 || fd < 0) return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = sph_map_epoll_events(events);
    ev.data.fd = fd;
    return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

int32_t sph_epoll_mod(int32_t epfd, int32_t fd, uint32_t events) {
    if (epfd < 0 || fd < 0) return -1;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = sph_map_epoll_events(events);
    ev.data.fd = fd;
    return epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
}

int32_t sph_epoll_del(int32_t epfd, int32_t fd) {
    if (epfd < 0 || fd < 0) return -1;
    return epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
}

int32_t sph_epoll_wait(int32_t epfd, int32_t* ready_fds, int32_t max_events, int32_t timeout_ms) {
    if (epfd < 0 || !ready_fds || max_events <= 0) return -1;
    struct epoll_event events[64];
    int count = (max_events > 64) ? 64 : max_events;
    int n = epoll_wait(epfd, events, count, timeout_ms);
    if (n < 0) return -1;
    for (int i = 0; i < n; ++i) {
        ready_fds[i] = events[i].data.fd;
    }
    return n;
}

void sph_epoll_close(int32_t epfd) {
    if (epfd >= 0) {
        close(epfd);
    }
}

#elif defined(_WIN32)
// Windows fallback emulation via poll/select structure
#include <winsock2.h>
#include <windows.h>

#define MAX_EMULATED_EPOLL_FDS 256

typedef struct {
    int in_use;
    int count;
    int fds[MAX_EMULATED_EPOLL_FDS];
    uint32_t events[MAX_EMULATED_EPOLL_FDS];
} sph_win_epoll_ctx;

static sph_win_epoll_ctx g_win_epoll_table[16] = {0};
static CRITICAL_SECTION g_win_epoll_cs;
static volatile int g_win_epoll_cs_state = 0;

static void sph_win_epoll_lock(void) {
    if (__atomic_load_n(&g_win_epoll_cs_state, __ATOMIC_ACQUIRE) != 2) {
        int exp = 0;
        if (__atomic_compare_exchange_n(&g_win_epoll_cs_state, &exp, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            InitializeCriticalSection(&g_win_epoll_cs);
            __atomic_store_n(&g_win_epoll_cs_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_win_epoll_cs_state, __ATOMIC_ACQUIRE) != 2) {
                Sleep(0);
            }
        }
    }
    EnterCriticalSection(&g_win_epoll_cs);
}

static void sph_win_epoll_unlock(void) {
    LeaveCriticalSection(&g_win_epoll_cs);
}

int32_t sph_epoll_create(void) {
    sph_win_epoll_lock();
    for (int i = 0; i < 16; ++i) {
        if (!g_win_epoll_table[i].in_use) {
            memset(&g_win_epoll_table[i], 0, sizeof(sph_win_epoll_ctx));
            g_win_epoll_table[i].in_use = 1;
            sph_win_epoll_unlock();
            return i + 1000;
        }
    }
    sph_win_epoll_unlock();
    return -1;
}

int32_t sph_epoll_add(int32_t epfd, int32_t fd, uint32_t events) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16 || fd < 0) return -1;
    sph_win_epoll_lock();
    sph_win_epoll_ctx* ctx = &g_win_epoll_table[idx];
    if (!ctx->in_use || ctx->count >= MAX_EMULATED_EPOLL_FDS) {
        sph_win_epoll_unlock();
        return -1;
    }
    for (int i = 0; i < ctx->count; ++i) {
        if (ctx->fds[i] == fd) {
            sph_win_epoll_unlock();
            return -1;
        }
    }
    ctx->fds[ctx->count] = fd;
    ctx->events[ctx->count] = events;
    ctx->count++;
    sph_win_epoll_unlock();
    return 0;
}

int32_t sph_epoll_mod(int32_t epfd, int32_t fd, uint32_t events) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16) return -1;
    sph_win_epoll_lock();
    sph_win_epoll_ctx* ctx = &g_win_epoll_table[idx];
    if (ctx->in_use) {
        for (int i = 0; i < ctx->count; ++i) {
            if (ctx->fds[i] == fd) {
                ctx->events[i] = events;
                sph_win_epoll_unlock();
                return 0;
            }
        }
    }
    sph_win_epoll_unlock();
    return -1;
}

int32_t sph_epoll_del(int32_t epfd, int32_t fd) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16) return -1;
    sph_win_epoll_lock();
    sph_win_epoll_ctx* ctx = &g_win_epoll_table[idx];
    if (ctx->in_use) {
        for (int i = 0; i < ctx->count; ++i) {
            if (ctx->fds[i] == fd) {
                ctx->fds[i] = ctx->fds[ctx->count - 1];
                ctx->events[i] = ctx->events[ctx->count - 1];
                ctx->count--;
                sph_win_epoll_unlock();
                return 0;
            }
        }
    }
    sph_win_epoll_unlock();
    return -1;
}

int32_t sph_epoll_wait(int32_t epfd, int32_t* ready_fds, int32_t max_events, int32_t timeout_ms) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16 || !ready_fds || max_events <= 0) return -1;
    WSAPOLLFD pfds[MAX_EMULATED_EPOLL_FDS];
    int snapshot_count = 0;
    sph_win_epoll_lock();
    sph_win_epoll_ctx* ctx = &g_win_epoll_table[idx];
    if (!ctx->in_use) {
        sph_win_epoll_unlock();
        return -1;
    }
    snapshot_count = ctx->count;
    for (int i = 0; i < snapshot_count; ++i) {
        pfds[i].fd = (SOCKET)ctx->fds[i];
        pfds[i].events = 0;
        pfds[i].revents = 0;
        if (ctx->events[i] & SPH_EPOLLIN) pfds[i].events |= POLLRDNORM;
        if (ctx->events[i] & SPH_EPOLLPRI) pfds[i].events |= POLLRDBAND;
        if (ctx->events[i] & SPH_EPOLLOUT) pfds[i].events |= POLLWRNORM;
    }
    sph_win_epoll_unlock();
    if (snapshot_count == 0) return 0;

    int res = WSAPoll(pfds, (ULONG)snapshot_count, timeout_ms);
    if (res <= 0) return res;

    int ready_count = 0;
    for (int i = 0; i < snapshot_count && ready_count < max_events; ++i) {
        if (pfds[i].revents != 0) {
            ready_fds[ready_count++] = (int32_t)pfds[i].fd;
        }
    }
    return ready_count;
}

void sph_epoll_close(int32_t epfd) {
    int idx = epfd - 1000;
    if (idx >= 0 && idx < 16) {
        sph_win_epoll_lock();
        g_win_epoll_table[idx].in_use = 0;
        g_win_epoll_table[idx].count = 0;
        sph_win_epoll_unlock();
    }
}
#else
// POSIX poll() fallback emulation for macOS / BSD
#include <poll.h>
#include <pthread.h>

#define MAX_EMULATED_EPOLL_FDS 256

typedef struct {
    int in_use;
    int count;
    int fds[MAX_EMULATED_EPOLL_FDS];
    uint32_t events[MAX_EMULATED_EPOLL_FDS];
} sph_posix_epoll_ctx;

static sph_posix_epoll_ctx g_posix_epoll_table[16] = {0};
static pthread_mutex_t g_posix_epoll_mtx = PTHREAD_MUTEX_INITIALIZER;

int32_t sph_epoll_create(void) {
    pthread_mutex_lock(&g_posix_epoll_mtx);
    for (int i = 0; i < 16; ++i) {
        if (!g_posix_epoll_table[i].in_use) {
            memset(&g_posix_epoll_table[i], 0, sizeof(sph_posix_epoll_ctx));
            g_posix_epoll_table[i].in_use = 1;
            pthread_mutex_unlock(&g_posix_epoll_mtx);
            return i + 1000;
        }
    }
    pthread_mutex_unlock(&g_posix_epoll_mtx);
    return -1;
}

int32_t sph_epoll_add(int32_t epfd, int32_t fd, uint32_t events) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16 || fd < 0) return -1;
    pthread_mutex_lock(&g_posix_epoll_mtx);
    sph_posix_epoll_ctx* ctx = &g_posix_epoll_table[idx];
    if (!ctx->in_use || ctx->count >= MAX_EMULATED_EPOLL_FDS) {
        pthread_mutex_unlock(&g_posix_epoll_mtx);
        return -1;
    }
    for (int i = 0; i < ctx->count; ++i) {
        if (ctx->fds[i] == fd) {
            pthread_mutex_unlock(&g_posix_epoll_mtx);
            return -1;
        }
    }
    ctx->fds[ctx->count] = fd;
    ctx->events[ctx->count] = events;
    ctx->count++;
    pthread_mutex_unlock(&g_posix_epoll_mtx);
    return 0;
}

int32_t sph_epoll_mod(int32_t epfd, int32_t fd, uint32_t events) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16) return -1;
    pthread_mutex_lock(&g_posix_epoll_mtx);
    sph_posix_epoll_ctx* ctx = &g_posix_epoll_table[idx];
    if (ctx->in_use) {
        for (int i = 0; i < ctx->count; ++i) {
            if (ctx->fds[i] == fd) {
                ctx->events[i] = events;
                pthread_mutex_unlock(&g_posix_epoll_mtx);
                return 0;
            }
        }
    }
    pthread_mutex_unlock(&g_posix_epoll_mtx);
    return -1;
}

int32_t sph_epoll_del(int32_t epfd, int32_t fd) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16) return -1;
    pthread_mutex_lock(&g_posix_epoll_mtx);
    sph_posix_epoll_ctx* ctx = &g_posix_epoll_table[idx];
    if (ctx->in_use) {
        for (int i = 0; i < ctx->count; ++i) {
            if (ctx->fds[i] == fd) {
                ctx->fds[i] = ctx->fds[ctx->count - 1];
                ctx->events[i] = ctx->events[ctx->count - 1];
                ctx->count--;
                pthread_mutex_unlock(&g_posix_epoll_mtx);
                return 0;
            }
        }
    }
    pthread_mutex_unlock(&g_posix_epoll_mtx);
    return -1;
}

int32_t sph_epoll_wait(int32_t epfd, int32_t* ready_fds, int32_t max_events, int32_t timeout_ms) {
    int idx = epfd - 1000;
    if (idx < 0 || idx >= 16 || !ready_fds || max_events <= 0) return -1;
    struct pollfd pfds[MAX_EMULATED_EPOLL_FDS];
    int snapshot_count = 0;
    pthread_mutex_lock(&g_posix_epoll_mtx);
    sph_posix_epoll_ctx* ctx = &g_posix_epoll_table[idx];
    if (!ctx->in_use) {
        pthread_mutex_unlock(&g_posix_epoll_mtx);
        return -1;
    }
    snapshot_count = ctx->count;
    for (int i = 0; i < snapshot_count; ++i) {
        pfds[i].fd = ctx->fds[i];
        pfds[i].events = 0;
        pfds[i].revents = 0;
        if (ctx->events[i] & SPH_EPOLLIN)  pfds[i].events |= POLLIN;
        if (ctx->events[i] & SPH_EPOLLPRI) pfds[i].events |= POLLPRI;
        if (ctx->events[i] & SPH_EPOLLOUT) pfds[i].events |= POLLOUT;
    }
    pthread_mutex_unlock(&g_posix_epoll_mtx);
    if (snapshot_count == 0) return 0;

    int res = poll(pfds, (nfds_t)snapshot_count, timeout_ms);
    if (res <= 0) return res;

    int ready_count = 0;
    for (int i = 0; i < snapshot_count && ready_count < max_events; ++i) {
        if (pfds[i].revents != 0) {
            ready_fds[ready_count++] = pfds[i].fd;
        }
    }
    return ready_count;
}

void sph_epoll_close(int32_t epfd) {
    int idx = epfd - 1000;
    if (idx >= 0 && idx < 16) {
        pthread_mutex_lock(&g_posix_epoll_mtx);
        g_posix_epoll_table[idx].in_use = 0;
        g_posix_epoll_table[idx].count = 0;
        pthread_mutex_unlock(&g_posix_epoll_mtx);
    }
}
#endif

