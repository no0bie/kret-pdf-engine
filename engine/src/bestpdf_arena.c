#define _POSIX_C_SOURCE 200809L
#include "bestpdf.h"
#include "comun.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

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
        for (size_t i = 0; i < npx; i++) {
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

    evento_motor("BestPDF", bp_version());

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

        uint8_t *rgba = (uint8_t *)malloc((size_t)wpx * (size_t)hpx * 4u);
        if (!rgba) {
            evento_error("pagina", p, "out of memory");
            continue;
        }

        bp_render_opts opts = {0};
        opts.bg_rgba = 0xFFFFFFFFu;
        int rc = bp_render_page(doc, p - 1, wpx, hpx, &opts, rgba);
        double dt_page = ahora() - tp0;

        if (rc != 0) {
            free(rgba);
            evento_error("pagina", p, "bp_render_page failed");
            continue;
        }

        evento_pagina(p, dt_page, w, h, wpx, hpx);

        char ppm_path[1024];
        ruta_ppm(ppm_path, sizeof(ppm_path), prefijo, p);
        write_ppm_rgb_from_rgba(ppm_path, rgba, wpx, hpx);
        free(rgba);
    }

    bp_close(doc);
    return 0;
}
