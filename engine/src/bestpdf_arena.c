#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "bestpdf.h"
#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#endif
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
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static int write_ppm_rgb_from_rgba(const char *path, const uint8_t *rgba, int w, int h,
                                   uint8_t **rgb_buf, size_t *rgb_cap) {
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", w, h);
    if (hlen <= 0 || hlen >= (int)sizeof(hdr)) return -1;

    size_t npx = (size_t)w * (size_t)h;
    size_t need = (size_t)hlen + npx * 3u;
    if (need > *rgb_cap) {
        uint8_t *nb = (uint8_t *)realloc(*rgb_buf, need);
        if (nb) {
            *rgb_buf = nb;
            *rgb_cap = need;
        }
    }
    if (*rgb_buf && *rgb_cap >= need) {
        uint8_t *buf = *rgb_buf;
        for (int k = 0; k < hlen; k++) buf[k] = (uint8_t)hdr[k];
        const uint8_t *s = rgba;
        uint8_t *d = buf + hlen;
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
#ifndef _WIN32
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return -1;
        size_t off = 0;
        while (off < need) {
            ssize_t wr = write(fd, buf + off, need - off);
            if (wr <= 0) { close(fd); return -1; }
            off += (size_t)wr;
        }
        close(fd);
        return 0;
#else
        FILE *f = fopen(path, "wb");
        if (!f) return -1;
        fwrite(buf, 1, need, f);
        fclose(f);
        return 0;
#endif
    }

    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fwrite(hdr, 1, (size_t)hlen, f);
    for (size_t i = 0; i < npx; i++) {
        fwrite(rgba + i * 4u, 1, 3, f);
    }
    fclose(f);
    return 0;
}

int main(int argc, char **argv) {
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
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
    uint8_t *rgb = NULL;
    size_t rgb_cap = 0;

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
        write_ppm_rgb_from_rgba(ppm_path, rgba, wpx, hpx, &rgb, &rgb_cap);
    }

    free(rgb);
    free(rgba);
    bp_close(doc);
    return 0;
}
