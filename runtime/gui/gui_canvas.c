// ============================================================================
// SantientPHP (SPH) - SIMD Framebuffer Canvas & Hardware Blitting
// Tier 2: 32-bit RGBA Pixel Surface accelerated by 128-bit SIMD & OpenGL
// ============================================================================

#include "gui.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wingdi.h>
#include <GL/gl.h>
#endif

// Include x86 SIMD intrinsics if available
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <emmintrin.h> // SSE2
#define SPH_HAS_SSE2 1
#endif

sph_canvas* sph_canvas_create(void* hwnd, int32_t width, int32_t height) {
    if (width <= 0 || height <= 0 || width > 32768 || height > 32768) return NULL;
    size_t uw = (size_t)width;
    size_t uh = (size_t)height;
    if (uw > SIZE_MAX / uh) return NULL;
    size_t total_pixels = uw * uh;
    if (total_pixels > (128ULL * 1024ULL * 1024ULL)) return NULL;
    if (total_pixels > SIZE_MAX / sizeof(uint32_t)) return NULL;
    size_t pixel_bytes = total_pixels * sizeof(uint32_t);

    sph_canvas* canvas = (sph_canvas*)malloc(sizeof(sph_canvas));
    if (!canvas) return NULL;
    memset(canvas, 0, sizeof(sph_canvas));

    canvas->hwnd = hwnd;
    canvas->width = width;
    canvas->height = height;

#if defined(_WIN32)
    HDC screen_dc = GetDC(NULL);
    canvas->hdc_mem = screen_dc ? CreateCompatibleDC(screen_dc) : NULL;

    void* bits = NULL;
    if (canvas->hdc_mem) {
        BITMAPINFO bmi;
        memset(&bmi, 0, sizeof(bmi));
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height; // Top-down DIB so (0,0) is top-left
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        canvas->hbitmap = CreateDIBSection((HDC)canvas->hdc_mem, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
    }
    if (screen_dc) ReleaseDC(NULL, screen_dc);

    if (canvas->hbitmap && bits) {
        canvas->pixels = (uint32_t*)bits;
        canvas->old_bitmap = SelectObject((HDC)canvas->hdc_mem, (HBITMAP)canvas->hbitmap);
    } else {
        if (canvas->hdc_mem) {
            DeleteDC((HDC)canvas->hdc_mem);
            canvas->hdc_mem = NULL;
        }
        canvas->pixels = (uint32_t*)malloc(pixel_bytes);
    }

    if (!canvas->pixels) {
        free(canvas);
        return NULL;
    }

    if (hwnd) {
        SetPropW((HWND)hwnd, L"SPH_CANVAS", (HANDLE)canvas);
    }
#else
    canvas->pixels = (uint32_t*)malloc(pixel_bytes);
    if (!canvas->pixels) {
        free(canvas);
        return NULL;
    }
#endif

    sph_canvas_clear(canvas, 0xFF000000); // Default black surface

    return canvas;
}

void sph_canvas_destroy(sph_canvas* canvas) {
    if (!canvas) return;

#if defined(_WIN32)
    if (canvas->hwnd) {
        RemovePropW((HWND)canvas->hwnd, L"SPH_CANVAS");
    }
    if (canvas->hdc_mem && canvas->old_bitmap) {
        SelectObject((HDC)canvas->hdc_mem, (HBITMAP)canvas->old_bitmap);
    }
    if (canvas->hbitmap) {
        DeleteObject((HBITMAP)canvas->hbitmap);
    } else if (canvas->pixels) {
        free(canvas->pixels);
    }
    if (canvas->hdc_mem) {
        DeleteDC((HDC)canvas->hdc_mem);
    }
#else
    if (canvas->pixels) {
        free(canvas->pixels);
    }
#endif

    free(canvas);
}

uint32_t* sph_canvas_get_pixels(sph_canvas* canvas) {
    return canvas ? canvas->pixels : NULL;
}

void sph_canvas_clear(sph_canvas* canvas, uint32_t color) {
    if (!canvas || !canvas->pixels) return;

    size_t total_pixels = (size_t)canvas->width * (size_t)canvas->height;
    uint32_t* p = canvas->pixels;
    size_t i = 0;

#if defined(SPH_HAS_SSE2)
    __m128i color_vec = _mm_set1_epi32((int)color);
    size_t vec_count = total_pixels / 4;
    for (; i < vec_count * 4; i += 4) {
        _mm_storeu_si128((__m128i*)(p + i), color_vec);
    }
#endif

    for (; i < total_pixels; ++i) {
        p[i] = color;
    }
}

void sph_canvas_fill_rect(sph_canvas* canvas, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    if (!canvas || !canvas->pixels || canvas->width <= 0 || canvas->height <= 0 || w <= 0 || h <= 0) return;

    int64_t rx0 = (int64_t)x < 0 ? 0 : (int64_t)x;
    int64_t ry0 = (int64_t)y < 0 ? 0 : (int64_t)y;
    int64_t rx1 = (int64_t)x + (int64_t)w;
    int64_t ry1 = (int64_t)y + (int64_t)h;
    if (rx1 > (int64_t)canvas->width) rx1 = (int64_t)canvas->width;
    if (ry1 > (int64_t)canvas->height) ry1 = (int64_t)canvas->height;

    if (rx0 >= rx1 || ry0 >= ry1) return;

    int32_t x0 = (int32_t)rx0;
    int32_t y0 = (int32_t)ry0;
    int32_t y1 = (int32_t)ry1;
    int32_t span = (int32_t)(rx1 - rx0);

#if defined(SPH_HAS_SSE2)
    __m128i color_vec = _mm_set1_epi32((int)color);
#endif

    for (int32_t row = y0; row < y1; ++row) {
        uint32_t* line = canvas->pixels + ((size_t)row * (size_t)canvas->width + (size_t)x0);
        int32_t col = 0;

#if defined(SPH_HAS_SSE2)
        int32_t vec_end = (span / 4) * 4;
        for (; col < vec_end; col += 4) {
            _mm_storeu_si128((__m128i*)(line + col), color_vec);
        }
#endif

        for (; col < span; ++col) {
            line[col] = color;
        }
    }
}

void sph_canvas_draw_rect(sph_canvas* canvas, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    if (!canvas || !canvas->pixels || w <= 0 || h <= 0) return;
    int64_t y_bot = (int64_t)y + (int64_t)h - 1;
    int64_t x_rgt = (int64_t)x + (int64_t)w - 1;
    // Top and bottom horizontal edges
    sph_canvas_fill_rect(canvas, x, y, w, 1, color);
    if (y_bot >= INT32_MIN && y_bot <= INT32_MAX) {
        sph_canvas_fill_rect(canvas, x, (int32_t)y_bot, w, 1, color);
    }
    // Left and right vertical edges
    sph_canvas_fill_rect(canvas, x, y, 1, h, color);
    if (x_rgt >= INT32_MIN && x_rgt <= INT32_MAX) {
        sph_canvas_fill_rect(canvas, (int32_t)x_rgt, y, 1, h, color);
    }
}

// Alpha blend pixel helper (scalar)
static inline uint32_t blend_pixel(uint32_t dst, uint32_t src, uint32_t a) {
    uint32_t inv_a = 255 - a;
    uint32_t r = ((src >> 16 & 0xFF) * a + (dst >> 16 & 0xFF) * inv_a) >> 8;
    uint32_t g = ((src >> 8 & 0xFF) * a + (dst >> 8 & 0xFF) * inv_a) >> 8;
    uint32_t b = ((src & 0xFF) * a + (dst & 0xFF) * inv_a) >> 8;
    return (0xFF000000) | (r << 16) | (g << 8) | b;
}

void sph_canvas_blend_simd(sph_canvas* canvas, const uint32_t* src_pixels, int32_t src_w, int32_t src_h,
                           int32_t dst_x, int32_t dst_y, float alpha) {
    if (!canvas || !canvas->pixels || !src_pixels || src_w <= 0 || src_h <= 0 ||
        canvas->width <= 0 || canvas->height <= 0) return;

    if (!isfinite(alpha) || alpha <= 0.0f) return;
    if (alpha > 1.0f) alpha = 1.0f;
    uint32_t a_val = (uint32_t)(alpha * 255.0f);

    for (int32_t sy = 0; sy < src_h; ++sy) {
        int64_t dy = (int64_t)dst_y + (int64_t)sy;
        if (dy < 0 || dy >= (int64_t)canvas->height) continue;

        for (int32_t sx = 0; sx < src_w; ++sx) {
            int64_t dx = (int64_t)dst_x + (int64_t)sx;
            if (dx < 0 || dx >= (int64_t)canvas->width) continue;

            uint32_t src_col = src_pixels[(size_t)sy * (size_t)src_w + (size_t)sx];
            uint32_t* dst_ptr = &canvas->pixels[(size_t)dy * (size_t)canvas->width + (size_t)dx];
            *dst_ptr = blend_pixel(*dst_ptr, src_col, a_val);
        }
    }
}


void sph_canvas_apply_lighting_simd(sph_canvas* canvas, const sph_light_c* lights, int32_t light_count,
                                    float ambient_r, float ambient_g, float ambient_b) {
    if (!canvas || !canvas->pixels || canvas->width <= 0 || canvas->height <= 0) return;
    if (light_count < 0 || (light_count > 0 && !lights)) return;

    size_t uw = (size_t)canvas->width;
    size_t uh = (size_t)canvas->height;
    if (uw > SIZE_MAX / uh) return;
    size_t total_pixels = uw * uh;
    if (total_pixels > SIZE_MAX / (3 * sizeof(float))) return;
    uint32_t* p = canvas->pixels;

    float* lightmap = (float*)malloc(total_pixels * 3 * sizeof(float));
    if (!lightmap) return;
    float* lightmap_r = lightmap;
    float* lightmap_g = lightmap + total_pixels;
    float* lightmap_b = lightmap + total_pixels * 2;

    float ar = (isfinite(ambient_r) && ambient_r > 0.0f) ? ambient_r : 0.0f;
    float ag = (isfinite(ambient_g) && ambient_g > 0.0f) ? ambient_g : 0.0f;
    float ab = (isfinite(ambient_b) && ambient_b > 0.0f) ? ambient_b : 0.0f;

    for (size_t i = 0; i < total_pixels; ++i) {
        lightmap_r[i] = ar;
        lightmap_g[i] = ag;
        lightmap_b[i] = ab;
    }

    for (int32_t l = 0; l < light_count; ++l) {
        const sph_light_c* light = &lights[l];
        float rad = light->radius;
        if (!isfinite(rad) || rad <= 0.0f) continue;
        if (!isfinite(light->x) || !isfinite(light->y) || !isfinite(light->intensity)) continue;
        float lr_val = (isfinite(light->r) && light->r > 0.0f) ? light->r : 0.0f;
        float lg_val = (isfinite(light->g) && light->g > 0.0f) ? light->g : 0.0f;
        float lb_val = (isfinite(light->b) && light->b > 0.0f) ? light->b : 0.0f;
        if (light->intensity <= 0.0f) continue;

        float rad_sq = rad * rad;
        if (!isfinite(rad_sq) || rad_sq <= 0.0f) continue;
        float inv_rad_sq = 1.0f / rad_sq;

        float fx0 = light->x - rad;
        float fx1 = light->x + rad + 1.0f;
        float fy0 = light->y - rad;
        float fy1 = light->y + rad + 1.0f;

        int32_t min_x = (fx0 <= 0.0f) ? 0 : ((fx0 >= (float)canvas->width) ? canvas->width : (int32_t)fx0);
        int32_t max_x = (fx1 <= 0.0f) ? 0 : ((fx1 >= (float)canvas->width) ? canvas->width : (int32_t)fx1);
        int32_t min_y = (fy0 <= 0.0f) ? 0 : ((fy0 >= (float)canvas->height) ? canvas->height : (int32_t)fy0);
        int32_t max_y = (fy1 <= 0.0f) ? 0 : ((fy1 >= (float)canvas->height) ? canvas->height : (int32_t)fy1);

        for (int32_t y = min_y; y < max_y; ++y) {
            float dy = (float)y - light->y;
            float dy_sq = dy * dy;
            size_t row_idx = (size_t)y * uw;

            for (int32_t x = min_x; x < max_x; ++x) {
                float dx = (float)x - light->x;
                float d_sq = dx * dx + dy_sq;
                if (d_sq < rad_sq) {
                    float att = (1.0f - d_sq * inv_rad_sq) * light->intensity;
                    if (att > 0.0f) {
                        size_t idx = row_idx + (size_t)x;
                        lightmap_r[idx] += lr_val * att;
                        lightmap_g[idx] += lg_val * att;
                        lightmap_b[idx] += lb_val * att;
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < total_pixels; ++i) {
        uint32_t px = p[i];
        float lr = lightmap_r[i];
        float lg = lightmap_g[i];
        float lb = lightmap_b[i];
        if (!isfinite(lr) || lr < 0.0f) lr = 0.0f;
        else if (lr > 1.0f) lr = 1.0f;
        if (!isfinite(lg) || lg < 0.0f) lg = 0.0f;
        else if (lg > 1.0f) lg = 1.0f;
        if (!isfinite(lb) || lb < 0.0f) lb = 0.0f;
        else if (lb > 1.0f) lb = 1.0f;

        uint32_t r = (uint32_t)((float)((px >> 16) & 0xFF) * lr);
        uint32_t g = (uint32_t)((float)((px >> 8) & 0xFF) * lg);
        uint32_t b = (uint32_t)((float)(px & 0xFF) * lb);
        if (r > 255U) r = 255U;
        if (g > 255U) g = 255U;
        if (b > 255U) b = 255U;

        p[i] = (px & 0xFF000000) | (r << 16) | (g << 8) | b;
    }

    free(lightmap);
}

void sph_canvas_present(sph_canvas* canvas) {
    if (!canvas) return;

#if defined(_WIN32)
    if (canvas->hwnd && canvas->hdc_mem) {
        HDC hdc_win = GetDC((HWND)canvas->hwnd);
        if (hdc_win) {
            RECT rc;
            if (GetClientRect((HWND)canvas->hwnd, &rc)) {
                int win_w = rc.right - rc.left;
                int win_h = rc.bottom - rc.top;

                if (win_w <= 0 || win_h <= 0) {
                    ReleaseDC((HWND)canvas->hwnd, hdc_win);
                    return;
                }

                if (win_w == canvas->width && win_h == canvas->height) {
                    BitBlt(hdc_win, 0, 0, canvas->width, canvas->height,
                           (HDC)canvas->hdc_mem, 0, 0, SRCCOPY);
                } else {
                    float scale_x = (float)win_w / (float)canvas->width;
                    float scale_y = (float)win_h / (float)canvas->height;
                    float scale = scale_x < scale_y ? scale_x : scale_y;

                    int dst_w = (int)(canvas->width * scale);
                    int dst_h = (int)(canvas->height * scale);
                    int dst_x = (win_w - dst_w) / 2;
                    int dst_y = (win_h - dst_h) / 2;

                    SetStretchBltMode(hdc_win, COLORONCOLOR);

                    if (dst_x > 0) {
                        RECT left_bar = { 0, 0, dst_x, win_h };
                        RECT right_bar = { dst_x + dst_w, 0, win_w, win_h };
                        FillRect(hdc_win, &left_bar, (HBRUSH)GetStockObject(BLACK_BRUSH));
                        FillRect(hdc_win, &right_bar, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    }
                    if (dst_y > 0) {
                        RECT top_bar = { 0, 0, win_w, dst_y };
                        RECT bottom_bar = { 0, dst_y + dst_h, win_w, win_h };
                        FillRect(hdc_win, &top_bar, (HBRUSH)GetStockObject(BLACK_BRUSH));
                        FillRect(hdc_win, &bottom_bar, (HBRUSH)GetStockObject(BLACK_BRUSH));
                    }

                    StretchBlt(hdc_win, dst_x, dst_y, dst_w, dst_h,
                               (HDC)canvas->hdc_mem, 0, 0, canvas->width, canvas->height, SRCCOPY);
                }
            }
            ReleaseDC((HWND)canvas->hwnd, hdc_win);
        }
    }
#elif defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    sph_x11_canvas_present(canvas);
#endif
}

void sph_canvas_map_mouse(sph_canvas* canvas, int32_t client_x, int32_t client_y, int32_t* out_x, int32_t* out_y) {
    if (!canvas || !out_x || !out_y) return;
#if defined(_WIN32)
    if (canvas->hwnd) {
        RECT rc;
        if (GetClientRect((HWND)canvas->hwnd, &rc)) {
            int win_w = rc.right - rc.left;
            int win_h = rc.bottom - rc.top;
            if (win_w > 0 && win_h > 0 && (win_w != canvas->width || win_h != canvas->height)) {
                float scale_x = (float)win_w / (float)canvas->width;
                float scale_y = (float)win_h / (float)canvas->height;
                float scale = scale_x < scale_y ? scale_x : scale_y;
                int dst_w = (int)(canvas->width * scale);
                int dst_h = (int)(canvas->height * scale);
                int dst_x = (win_w - dst_w) / 2;
                int dst_y = (win_h - dst_h) / 2;

                int cx = (int)((client_x - dst_x) / scale);
                int cy = (int)((client_y - dst_y) / scale);
                if (cx < 0) cx = 0;
                if (cx >= canvas->width) cx = canvas->width - 1;
                if (cy < 0) cy = 0;
                if (cy >= canvas->height) cy = canvas->height - 1;
                *out_x = cx;
                *out_y = cy;
                return;
            }
        }
    }
#elif defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    if (canvas->hwnd) {
        int32_t win_w = 0, win_h = 0;
        if (sph_x11_get_window_size(canvas->hwnd, &win_w, &win_h) && win_w > 0 && win_h > 0) {
            int dst_x = (win_w > canvas->width) ? (win_w - canvas->width) / 2 : 0;
            int dst_y = (win_h > canvas->height) ? (win_h - canvas->height) / 2 : 0;
            int cx = client_x - dst_x;
            int cy = client_y - dst_y;
            if (cx < 0) cx = 0;
            if (cx >= canvas->width) cx = canvas->width - 1;
            if (cy < 0) cy = 0;
            if (cy >= canvas->height) cy = canvas->height - 1;
            *out_x = cx;
            *out_y = cy;
            return;
        }
    }
#endif
    *out_x = client_x;
    *out_y = client_y;
}

// ============================================================================
// Hardware OpenGL Context Acceleration
// ============================================================================

void* sph_gl_context_create(void* hwnd) {
#if defined(_WIN32)
    if (!hwnd) return NULL;
    HDC hdc = GetDC((HWND)hwnd);
    if (!hdc) return NULL;

    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(PIXELFORMATDESCRIPTOR);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int pixel_format = ChoosePixelFormat(hdc, &pfd);
    if (!pixel_format) {
        ReleaseDC((HWND)hwnd, hdc);
        return NULL;
    }
    SetPixelFormat(hdc, pixel_format, &pfd);

    HGLRC hglrc = wglCreateContext(hdc);
    if (hglrc) {
        wglMakeCurrent(hdc, hglrc);
    }
    ReleaseDC((HWND)hwnd, hdc);
    return (void*)hglrc;
#elif defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    return sph_x11_gl_context_create(hwnd);
#else
    (void)hwnd;
    return NULL;
#endif
}

void sph_gl_swap_buffers(void* hwnd) {
#if defined(_WIN32)
    if (hwnd) {
        HDC hdc = GetDC((HWND)hwnd);
        if (hdc) {
            SwapBuffers(hdc);
            ReleaseDC((HWND)hwnd, hdc);
        }
    }
#elif defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    sph_x11_gl_swap_buffers(hwnd);
#else
    (void)hwnd;
#endif
}

void sph_gl_make_current(void* hwnd, void* gl_ctx) {
#if defined(_WIN32)
    if (hwnd && gl_ctx) {
        HDC hdc = GetDC((HWND)hwnd);
        if (hdc) {
            wglMakeCurrent(hdc, (HGLRC)gl_ctx);
            ReleaseDC((HWND)hwnd, hdc);
        }
    } else {
        wglMakeCurrent(NULL, NULL);
    }
#elif defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    sph_x11_gl_make_current(hwnd, gl_ctx);
#else
    (void)hwnd;
    (void)gl_ctx;
#endif
}

