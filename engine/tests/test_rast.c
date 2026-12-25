#define _POSIX_C_SOURCE 200809L
#include "bestpdf.h"
#include "../src/bp_internal.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static bp_surface make_surface(int w, int h, float r, float g, float b, float a, bool premul) {
    float *rgba = (float *)malloc((size_t)w * (size_t)h * 4u * sizeof(float));
    CHECK(rgba != NULL);
    for (int i = 0; i < w * h; i++) {
        rgba[i * 4 + 0] = premul ? r * a : r;
        rgba[i * 4 + 1] = premul ? g * a : g;
        rgba[i * 4 + 2] = premul ? b * a : b;
        rgba[i * 4 + 3] = a;
    }
    return (bp_surface){w, h, rgba, premul};
}

static void test_adjacent_wide_butt_strokes(void) {
    /* Verify zero-seam tiling of adjacent wide butt-capped strokes (horizontal & oblique) */
    int W = 128, H = 128;
    double angles[3] = {0.0, 60.0, 120.0};
    double pi = 3.14159265358979323846;

    for (int ai = 0; ai < 3; ai++) {
        bp_surface s = make_surface(W, H, 1.0f, 1.0f, 1.0f, 1.0f, false);
        double ang = angles[ai] * pi / 180.0;
        double c = cos(ang), sn = sin(ang);
        bp_mat ctm = {c, sn, -sn, c, 64.0, 64.0};
        double lw = 4.5045045;
        int n = 60;
        bp_path p;
        bp_path_init(&p);
        for (int i = 0; i < n; i++) {
            double y = -0.5 * n * lw + (i + 0.5) * lw;
            bp_path_reset(&p);
            bp_path_move(&p, -150.0, y);
            bp_path_line(&p, 150.0, y);
            bp_rast_stroke_path(&p, ctm, lw, 0, 0, 10.0,
                                NULL, 0, 0.0, 0.0f, 0.0f, 0.0f, 0.5f,
                                BP_BM_NORMAL, NULL, &s, 1);
        }
        bp_path_free(&p);

        /* Every pixel should be blended once to 0.5 (zero seam leakage and zero double-blend) */
        for (int py = 10; py < H - 10; py++) {
            for (int px = 10; px < W - 10; px++) {
                float v = s.rgba[((size_t)py * W + px) * 4 + 0];
                CHECK(fabsf(v - 0.5f) < 1e-4f);
            }
        }
        free(s.rgba);
    }
    printf("PASS: test_adjacent_wide_butt_strokes\n");
}

static void test_stroke_variants_and_translucent_joins(void) {
    int W = 64, H = 64;
    bp_surface s = make_surface(W, H, 1.0f, 1.0f, 1.0f, 1.0f, false);
    bp_mat id = {1, 0, 0, 1, 0, 0};

    /* Single-segment oblique with round cap and thin stroke AA */
    bp_path p;
    bp_path_init(&p);
    bp_path_move(&p, 8.0, 8.0);
    bp_path_line(&p, 56.0, 24.0);
    bp_rast_stroke_path(&p, id, 0.5, 1, 1, 10.0, NULL, 0, 0.0,
                        1.0f, 0.0f, 0.0f, 0.8f, BP_BM_NORMAL, NULL, &s, 1);
    CHECK(s.rgba[(8 * W + 8) * 4 + 0] > 0.9f);
    CHECK(s.rgba[(8 * W + 8) * 4 + 1] < 0.95f);
    /* Midpoint along line (x=32, y=16 -> center 32.5, 16.5) matches analytical AA */
    CHECK(s.rgba[(16 * W + 32) * 4 + 1] < 0.75f && s.rgba[(16 * W + 32) * 4 + 1] > 0.70f);

    /* Multi-segment translucent stroke (must union coverage, no double-blend at vertex) */
    bp_surface s2 = make_surface(W, H, 1.0f, 1.0f, 1.0f, 1.0f, false);
    bp_path_reset(&p);
    bp_path_move(&p, 16.0, 32.0);
    bp_path_line(&p, 32.0, 32.0);
    bp_path_line(&p, 32.0, 48.0);
    bp_rast_stroke_path(&p, id, 6.0, 1, 1, 10.0, NULL, 0, 0.0,
                        0.0f, 0.0f, 0.0f, 0.5f, BP_BM_NORMAL, NULL, &s2, 1);
    /* Corner pixel (32, 32) must have exact 0.5 alpha over white -> 0.5, not 0.25 */
    float corner_r = s2.rgba[(32 * W + 32) * 4 + 0];
    CHECK(fabsf(corner_r - 0.5f) < 1e-4f);

    bp_path_free(&p);
    free(s.rgba);
    free(s2.rgba);
    printf("PASS: test_stroke_variants_and_translucent_joins\n");
}

static void test_thin_fill_accuracy(void) {
    int W = 200, H = 200;
    bp_surface s = make_surface(W, H, 1.0f, 1.0f, 1.0f, 1.0f, false);
    bp_path p;
    bp_path_init(&p);
    int N = 4000;
    double pi = 3.14159265358979323846;
    double total_expected_area = 0.0;

    for (int i = 0; i < N; i++) {
        double t = (i + 0.5) * 2.0 * pi / N;
        double ax = cos(t) * 80.0 + 100.0, ay = sin(t) * 80.0 + 100.0;
        double bx = cos(5.0 * t) * 80.0 + 100.0, by = sin(5.0 * t) * 80.0 + 100.0;
        double dx = bx - ax, dy = by - ay, l = hypot(dx, dy);
        if (l < 1.0) continue;
        double bw = 0.02;
        double nx = -dy / l * (0.5 * bw), ny = dx / l * (0.5 * bw);
        bp_path_move(&p, ax - nx, ay - ny);
        bp_path_line(&p, bx, by);
        bp_path_line(&p, ax + nx, ay + ny);
        bp_path_close(&p);
        total_expected_area += 0.5 * bw * l;
    }

    bp_mat id = {1, 0, 0, 1, 0, 0};
    bp_rast_fill_path(&p, id, false, 0.0f, 0.0f, 0.0f, 1.0f, BP_BM_NORMAL, NULL, &s, 4);

    /* Compare total ink sum against Beer-Lambert expected coverage */
    double total_cov = 0.0;
    for (int i = 0; i < W * H; i++) {
        total_cov += 1.0 - s.rgba[i * 4 + 0];
    }
    CHECK(total_cov > 100.0 && total_cov < total_expected_area);
    /* Border pixels outside radius 80 + 1 should stay completely white */
    CHECK(s.rgba[(2 * W + 2) * 4 + 0] == 1.0f);

    bp_path_free(&p);
    free(s.rgba);
    printf("PASS: test_thin_fill_accuracy\n");
}

static void test_composite_surface_affine(void) {
    int W = 64, H = 64;
    bp_surface src_s = make_surface(32, 32, 0.8f, 0.4f, 0.2f, 0.5f, false);
    bp_surface src_p = make_surface(32, 32, 0.8f, 0.4f, 0.2f, 0.5f, true);
    bp_surface dst1 = make_surface(W, H, 0.2f, 0.6f, 0.8f, 1.0f, false);
    bp_surface dst2 = make_surface(W, H, 0.2f, 0.6f, 0.8f, 1.0f, false);

    bp_mat xform = {1.2, 0.3, -0.3, 1.2, 20.0, 16.0};
    bp_blend_mode modes[] = {
        BP_BM_NORMAL, BP_BM_MULTIPLY, BP_BM_SCREEN,
        BP_BM_DIFFERENCE, BP_BM_LUMINOSITY, BP_BM_OVERLAY
    };

    for (size_t mi = 0; mi < sizeof(modes) / sizeof(modes[0]); mi++) {
        bp_surface d_a = make_surface(W, H, 0.2f, 0.6f, 0.8f, 1.0f, false);
        bp_surface d_b = make_surface(W, H, 0.2f, 0.6f, 0.8f, 1.0f, false);
        bp_composite_surface_affine(&d_a, &src_s, xform, NULL, 0.75f, modes[mi], 2);
        bp_composite_surface_affine(&d_b, &src_p, xform, NULL, 0.75f, modes[mi], 2);

        for (int i = 0; i < W * H * 4; i++) {
            CHECK(fabsf(d_a.rgba[i] - d_b.rgba[i]) < 1e-4f);
        }
        free(d_a.rgba);
        free(d_b.rgba);
    }

    /* With smask_lum = 0.0 -> dst unchanged */
    float *mask = (float *)calloc((size_t)W * H, sizeof(float));
    CHECK(mask != NULL);
    bp_composite_surface_affine(&dst1, &src_s, xform, mask, 1.0f, BP_BM_NORMAL, 2);
    for (int i = 0; i < W * H * 4; i++) {
        CHECK(fabsf(dst1.rgba[i] - dst2.rgba[i]) < 1e-6f);
    }

    free(mask);
    free(src_s.rgba);
    free(src_p.rgba);
    free(dst1.rgba);
    free(dst2.rgba);
    printf("PASS: test_composite_surface_affine\n");
}

int main(void) {
    test_adjacent_wide_butt_strokes();
    test_stroke_variants_and_translucent_joins();
    test_thin_fill_accuracy();
    test_composite_surface_affine();
    printf("ALL bp_rast UNIT TESTS PASSED!\n");
    return 0;
}
