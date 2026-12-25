#define _POSIX_C_SOURCE 200809L
#include "bestpdf.h"
#if defined(__has_include) && __has_include("comun.h")
#include "comun.h"
#else
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
static inline double ahora(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}
#else
static inline double ahora(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#endif
static inline void encajar(double w, double h, int lado, int *wpx, int *hpx) {
    if (w >= h) {
        *wpx = lado;
        *hpx = (int)llround((double)lado * (h / w));
    } else {
        *hpx = lado;
        *wpx = (int)llround((double)lado * (w / h));
    }
    if (*wpx < 1) *wpx = 1;
    if (*hpx < 1) *hpx = 1;
}
static inline void ruta_ppm(char *buf, size_t cap, const char *prefijo, int p) {
    snprintf(buf, cap, "%s_p%d.ppm", prefijo, p);
}
static inline void evento_motor(const char *nombre, const char *version) {
    printf("{\"paso\":\"motor\",\"nombre\":\"%s\",\"version\":\"%s\"}\n", nombre, version);
    fflush(stdout);
}
static inline void evento_abrir(double s, int paginas) {
    printf("{\"paso\":\"abrir\",\"s\":%.6f,\"paginas\":%d}\n", s, paginas);
    fflush(stdout);
}
static inline void evento_pagina(int n, double s, double w, double h, int wpx, int hpx) {
    printf("{\"paso\":\"pagina\",\"n\":%d,\"s\":%.6f,\"pt\":[%.3f,%.3f],\"px\":[%d,%d]}\n",
           n, s, w, h, wpx, hpx);
    fflush(stdout);
}
static inline void evento_error(const char *paso, int n, const char *msg) {
    if (n > 0) printf("{\"paso\":\"%s\",\"n\":%d,\"error\":\"%s\"}\n", paso, n, msg);
    else printf("{\"paso\":\"%s\",\"error\":\"%s\"}\n", paso, msg);
    fflush(stdout);
}
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static int write_ppm_rgb_from_rgba(const char *path, const uint8_t *rgba, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    int chunk_rows = 64;
    if (chunk_rows > h) chunk_rows = h;
    size_t chunk_px = (size_t)w * (size_t)chunk_rows;
    uint8_t *rgb = (uint8_t *)malloc(chunk_px * 3u);
    if (!rgb) {
        size_t npx = (size_t)w * (size_t)h;
        for (size_t i = 0; i < npx; i++) {
            fwrite(rgba + i * 4u, 1, 3, f);
        }
        fclose(f);
        return 0;
    }
    for (int y = 0; y < h; y += chunk_rows) {
        int rows = h - y;
        if (rows > chunk_rows) rows = chunk_rows;
        size_t npx = (size_t)w * (size_t)rows;
        const uint8_t *s = rgba + (size_t)y * (size_t)w * 4u;
        uint8_t *d = rgb;
        size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
        for (; i + 16u <= npx; i += 16u, s += 64u, d += 48u) {
            uint8x16x4_t px = vld4q_u8(s);
            uint8x16x3_t out = { { px.val[0], px.val[1], px.val[2] } };
            vst3q_u8(d, out);
        }
#endif
        for (; i < npx; i++) {
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
            s += 4;
            d += 3;
        }
        fwrite(rgb, 1, npx * 3u, f);
    }
    free(rgb);
    fclose(f);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s FILE.pdf LADO_PX PREFIJO PAGINA [PAGINA...]\n", argv[0]);
        return 1;
    }

    const char *pdf_path = argv[1];
    int lado = atoi(argv[2]);
    if (lado < 1) lado = 1;
    const char *prefijo = argv[3];

    evento_motor("kret-pdf-engine", bp_version());

    char err_buf[256] = {0};
    double t0 = ahora();
    bp_doc *doc = bp_open_file(pdf_path, err_buf, sizeof(err_buf));
    double dt_open = ahora() - t0;
    if (!doc) {
        evento_error("abrir", 0, err_buf[0] ? err_buf : "bp_open_file failed");
        return 1;
    }

    int n_pages = bp_page_count(doc);
    evento_abrir(dt_open, n_pages);

    uint8_t *rgba = NULL;
    size_t rgba_cap = 0;

    for (int i = 4; i < argc; i++) {
        int p = atoi(argv[i]);
        if (p < 1 || p > n_pages) {
            evento_error("pagina", p, "page out of range");
            continue;
        }

        double tp0 = ahora();
        bp_page_box box;
        if (bp_page_info(doc, p - 1, &box) != 0) {
            evento_error("pagina", p, "bp_page_info failed");
            continue;
        }

        double uu = (box.user_unit > 0.0) ? box.user_unit : 1.0;
        double w = fabs(box.x1 - box.x0) * uu;
        double h = fabs(box.y1 - box.y0) * uu;
        int rot = ((box.rotate % 360) + 360) % 360;
        if (rot == 90 || rot == 270) {
            double tmp = w;
            w = h;
            h = tmp;
        }
        if (w <= 0.0) w = 612.0;
        if (h <= 0.0) h = 792.0;

        int wpx = 0, hpx = 0;
        encajar(w, h, lado, &wpx, &hpx);

        size_t need_rgba = (size_t)wpx * (size_t)hpx * 4u;
        if (need_rgba > rgba_cap) {
            uint8_t *nr = (uint8_t *)realloc(rgba, need_rgba);
            if (!nr) {
                evento_error("pagina", p, "out of memory");
                continue;
            }
            rgba = nr;
            rgba_cap = need_rgba;
        }

        bp_render_opts opts = {0};
        opts.bg_rgba = 0xFFFFFFFFu;
        int rc = bp_render_page(doc, p - 1, wpx, hpx, &opts, rgba);
        double dt_page = ahora() - tp0;

        if (rc != 0) {
            evento_error("pagina", p, "bp_render_page failed");
            continue;
        }

        evento_pagina(p, dt_page, w, h, wpx, hpx);

        char ppm_path[1024];
        ruta_ppm(ppm_path, sizeof(ppm_path), prefijo, p);
        write_ppm_rgb_from_rgba(ppm_path, rgba, wpx, hpx);
    }

    free(rgba);
    bp_close(doc);
    return 0;
}
