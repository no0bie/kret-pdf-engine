#include "engine/include/bestpdf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static size_t read_cg_peak(void) {
    FILE *f = fopen("/sys/fs/cgroup/memory.peak", "r");
    if (!f) return 0;
    unsigned long long v = 0;
    if (fscanf(f, "%llu", &v) != 1) v = 0;
    fclose(f);
    return (size_t)v;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "usage: %s <pdf> <page0> <w> <h> [vx0 vy0 vx1 vy1]\n", argv[0]);
        return 2;
    }
    const char *path = argv[1];
    int page0 = atoi(argv[2]);
    int w = atoi(argv[3]);
    int h = atoi(argv[4]);
    bp_render_opts opts = {0};
    if (argc >= 9) {
        opts.use_viewport = 1;
        opts.vx0 = atof(argv[5]);
        opts.vy0 = atof(argv[6]);
        opts.vx1 = atof(argv[7]);
        opts.vy1 = atof(argv[8]);
    }
    char err[256] = {0};
    double t0 = now_ms();
    bp_doc *doc = bp_open_file(path, err, sizeof(err));
    double open_ms = now_ms() - t0;
    if (!doc) {
        fprintf(stderr, "OPEN FAIL: %s\n", err);
        return 1;
    }
    uint8_t *rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    double t1 = now_ms();
    int rc = bp_render_page(doc, page0, w, h, &opts, rgba);
    double draw_ms = now_ms() - t1;
    double t2 = now_ms();
    bp_text_span *spans = NULL;
    int nsp = 0;
    bp_extract_text(doc, page0, &spans, &nsp);
    double text_ms = now_ms() - t2;
    bp_free_text_spans(spans, nsp);
    free(rgba);
    bp_close(doc);
    double cg_mb = (double)read_cg_peak() / (1024.0 * 1024.0);
    printf("rc=%d open=%.2fms draw=%.1fms text=%.2fms(%dsp) cg_peak=%.2fMiB\n",
           rc, open_ms, draw_ms, text_ms, nsp, cg_mb);
    return rc == 0 ? 0 : 1;
}
