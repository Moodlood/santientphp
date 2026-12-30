// ============================================================================
// SantientPHP (SPH) Modular Runtime Aggregate Implementation
// Aggregates Core, Async/Concurrency, and PHP Compatibility modules
// ============================================================================

#if !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 600
#endif
#endif
#endif

#define WIN32_LEAN_AND_MEAN
#include "core.c"
#include "../async/async.c"
#include "../compat/compat.c"
#include "../net/net.c"
#include "../net/websocket.c"
#include "../net/epoll_engine.c"
