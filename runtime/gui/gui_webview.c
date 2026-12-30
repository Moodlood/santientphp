// ============================================================================
// SantientPHP (SPH) - Native WebView Bridge (v0.3 Baseline Stub)
//
// Limitation (v0.3.x): Embedded browser rendering (Edge WebView2 / WebKitGTK /
// WKWebView) is not implemented in v0.3.x. sph_webview_create probes without
// leaking module handles and returns NULL cleanly to indicate unsupported status.
// ============================================================================

#include "gui.h"
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

struct sph_webview {
    void* parent_hwnd;
};

sph_webview* sph_webview_create(void* parent_hwnd, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)x;
    (void)y;
    if (!parent_hwnd || w <= 0 || h <= 0) {
        return NULL;
    }

#if defined(_WIN32)
    /* Probe only; immediately release module handle to avoid HMODULE leaks. */
    HMODULE hLoader = LoadLibraryW(L"WebView2Loader.dll");
    if (hLoader) {
        FreeLibrary(hLoader);
    }
#endif

    /* Embedded WebView host engine is deferred beyond v0.3; fail cleanly with NULL. */
    return NULL;
}

void sph_webview_destroy(sph_webview* wv) {
    if (!wv) return;
    free(wv);
}

void sph_webview_navigate(sph_webview* wv, const char* url) {
    if (!wv || !url) return;
    // Navigation command
}

void sph_webview_set_html(sph_webview* wv, const char* html) {
    if (!wv || !html) return;
    // Set HTML content string
}

void sph_webview_execute_script(sph_webview* wv, const char* js) {
    if (!wv || !js) return;
    // Execute JS string in webview runtime
}

void sph_webview_bind_callback(sph_webview* wv, const char* name, void* callback_fn) {
    (void)wv;
    (void)name;
    (void)callback_fn;
}

