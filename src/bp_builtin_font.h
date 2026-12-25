/* SPDX-License-Identifier: AGPL-3.0-only */
/* Compact built-in sans-serif vector stroke fallback font for ASCII 0x20..0x7E.
 * Used ONLY when no system TrueType font is available on disk (e.g. minimal
 * containers without /usr/share/fonts), so PDF text never renders blank. */
#ifndef BP_BUILTIN_FONT_H
#define BP_BUILTIN_FONT_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Each glyph is a NUL-terminated string of polyline coordinates in a 0..10 (X)
 * by 0..14 (Y, baseline at y=3, x-height at y=9, cap-height at y=13) grid.
 * Coordinates are encoded as pairs of characters:
 *   x = c0 - 'a' (0..10), y = c1 - 'a' (0..14).
 * A space ' ' starts a new disconnected stroke (pen up). */
static const char * const bp_bf_strokes[95] = {
    /* 0x20 ' ' */ "",
    /* 0x21 '!' */ "cn cg cd cc",
    /* 0x22 '"' */ "bn bk dn dk",
    /* 0x23 '#' */ "cb dn gb hn ak ik ag ig",
    /* 0x24 '$' */ "hm fl dl cj ck el gk hl gm fm el dk cj bi cn cm",
    /* 0x25 '%' */ "bd hm cm bm bl cl cm gm fm fl gl gm",
    /* 0x26 '&' */ "gd cd bi bj ck dl em fl fl em dn cn bm bl ck di eh fg gd hd",
    /* 0x27 ''' */ "cn bk",
    /* 0x28 '(' */ "en dl ck cg df eb",
    /* 0x29 ')' */ "bn cl dk dg cf bb",
    /* 0x2A '*' */ "dl dh bi fm bm fi",
    /* 0x2B '+' */ "dh dj bh fh",
    /* 0x2C ',' */ "cd cc bb",
    /* 0x2D '-' */ "bh fh",
    /* 0x2E '.' */ "cd cc",
    /* 0x2F '/' */ "bc gn",
    /* 0x30 '0' */ "cm bm al ae bd ed fd ge gm fl el cm",
    /* 0x31 '1' */ "bl dn dd bd fd",
    /* 0x32 '2' */ "al bm em fl fm gl fk ej di bd gd",
    /* 0x33 '3' */ "bm cm em fl fm gj fi ei di fi gh gg fd ed cd bd",
    /* 0x34 '4' */ "en ag hg ed em",
    /* 0x35 '5' */ "fn bn bi ci ei fj gg gf fd ed cd bd",
    /* 0x36 '6' */ "fm em cm bl ae bd ed fd ge gf fj ei ci bi",
    /* 0x37 '7' */ "an gn cd",
    /* 0x38 '8' */ "cm bm al ak bi di ej fl fm em cm di bh bg cd ed fd gg gh fj ei",
    /* 0x39 '9' */ "fd ed cd bd al bi di ei fj gm fm em cm bl ak bi",
    /* 0x3A ':' */ "cj ci cd cc",
    /* 0x3B ';' */ "cj ci cd cc bb",
    /* 0x3C '<' */ "fk bg fd",
    /* 0x3D '=' */ "bj gj bf gf",
    /* 0x3E '>' */ "bk fg bd",
    /* 0x3F '?' */ "al bm em fl fm gk ej di dg dd dc",
    /* 0x40 '@' */ "fd ed bd ae al bm em fm gl gf ed dd ce cg di ei fj fg fd",
    /* 0x41 'A' */ "ad dn gd bf ff",
    /* 0x42 'B' */ "ad an en fl fk ej di bi di ej fh gg fd ed ad",
    /* 0x43 'C' */ "gl fm dm bl ae bd ed fd ge",
    /* 0x44 'D' */ "ad an dn fl gk gg fd dd ad",
    /* 0x45 'E' */ "fn an ad fd ai ei",
    /* 0x46 'F' */ "fn an ad ai ei",
    /* 0x47 'G' */ "gl fm dm bl ae bd ed fd gg dg",
    /* 0x48 'H' */ "ad an gd gn ai gi",
    /* 0x49 'I' */ "bn dn cn cd bd dd",
    /* 0x4A 'J' */ "en ed dc cd bd ae",
    /* 0x4B 'K' */ "ad an gn ah cg gd",
    /* 0x4C 'L' */ "an ad fd",
    /* 0x4D 'M' */ "ad an dh gn gd",
    /* 0x4E 'N' */ "ad an gd gn",
    /* 0x4F 'O' */ "cm bm al ae bd ed fd ge gm fl em cm",
    /* 0x50 'P' */ "ad an en fl fk ej di ai",
    /* 0x51 'Q' */ "cm bm al ae bd ed fd ge gm fl em cm ef gd",
    /* 0x52 'R' */ "ad an en fl fk ej di ai di gd",
    /* 0x53 'S' */ "fm em cm bl ak bi ei fj gg gf fd ed cd bd",
    /* 0x54 'T' */ "an gn dn dd",
    /* 0x55 'U' */ "an ae bd ed fd ge gn",
    /* 0x56 'V' */ "an dd gn",
    /* 0x57 'W' */ "an cd ei fd hn",
    /* 0x58 'X' */ "an gd gn ad",
    /* 0x59 'Y' */ "an di gn di dd",
    /* 0x5A 'Z' */ "an gn ad gd",
    /* 0x5B '[' */ "dn bn bb db",
    /* 0x5C '\' */ "an gc",
    /* 0x5D ']' */ "bn dn db bb",
    /* 0x5E '^' */ "bk dn fk",
    /* 0x5F '_' */ "ab gb",
    /* 0x60 '`' */ "cm dl",
    /* 0x61 'a' */ "bi cj ej fj fd fg eg cf be bd cd ed fd",
    /* 0x62 'b' */ "an ad bi cj ej fj ge fd ed cd bi",
    /* 0x63 'c' */ "fj ej cj bi be cd ed fd",
    /* 0x64 'd' */ "fn fd fj ej cj bi be cd ed fd",
    /* 0x65 'e' */ "bg fg fh ej cj bi be cd ed fd",
    /* 0x66 'f' */ "em dm cl cd ai ei",
    /* 0x67 'g' */ "fj fd ec db bb fj ej cj bi be cd ed fd",
    /* 0x68 'h' */ "an ad bi cj ej fj fd",
    /* 0x69 'i' */ "cm cl cj cd",
    /* 0x6A 'j' */ "cm cl cj cc bb",
    /* 0x6B 'k' */ "an ad fj bf cg fd",
    /* 0x6C 'l' */ "cn cd",
    /* 0x6D 'm' */ "aj ad bi cj dj ej ed ej fj gj hj hd",
    /* 0x6E 'n' */ "aj ad bi cj ej fj fd",
    /* 0x6F 'o' */ "cj bi be cd ed fd ge gi fj ej cj",
    /* 0x70 'p' */ "aj aa bi cj ej fj ge fd ed cd bi",
    /* 0x71 'q' */ "fj fa fj ej cj bi be cd ed fd",
    /* 0x72 'r' */ "aj ad bi cj ej",
    /* 0x73 's' */ "fj ej cj bi bh eg fg ff ed cd bd",
    /* 0x74 't' */ "cm cd dd ai ei",
    /* 0x75 'u' */ "aj ae bd ed fd fj fd",
    /* 0x76 'v' */ "aj dd gj",
    /* 0x77 'w' */ "aj cd eh fd hj",
    /* 0x78 'x' */ "aj fd fj ad",
    /* 0x79 'y' */ "aj dd gj db ba",
    /* 0x7A 'z' */ "aj fj ad fd",
    /* 0x7B '{' */ "dn cm ci bh bg cf cb db",
    /* 0x7C '|' */ "cn cb",
    /* 0x7D '}' */ "bn cm ci dh dg cf cb bb",
    /* 0x7E '~' */ "bh ci ei fh gi",
};

/* Approximate Helvetica-like advance widths in em units for ASCII 0x20..0x7E. */
static const uint8_t bp_bf_adv100[95] = {
    28, 28, 35, 56, 56, 89, 67, 19, 33, 33, 39, 58, 28, 33, 28, 28,
    56, 56, 56, 56, 56, 56, 56, 56, 56, 56, 28, 28, 58, 58, 58, 56,
    102, 67, 67, 72, 72, 67, 61, 78, 72, 28, 50, 67, 56, 83, 72, 78,
    67, 78, 72, 67, 61, 72, 67, 94, 67, 67, 61, 28, 28, 28, 47, 56,
    33, 56, 56, 50, 56, 56, 28, 56, 56, 22, 22, 50, 22, 83, 56, 56,
    56, 56, 33, 50, 28, 56, 50, 72, 50, 50, 50, 33, 26, 33, 58
};

static inline double bp_builtin_adv_em(uint32_t cp, bool is_mono) {
    if (is_mono) return 0.60;
    if (cp >= 0x20u && cp <= 0x7Eu) return (double)bp_bf_adv100[cp - 0x20u] * 0.01;
    return 0.56;
}

/* Rasterize a single built-in vector glyph into a newly malloc'd 8-bit alpha
 * bitmap. Returns NULL for whitespace or empty glyphs. Caller must free(). */
static uint8_t *bp_builtin_raster_glyph(uint32_t cp, double px_w, double px_h,
                                        bool is_bold, bool is_italic,
                                        int *out_w, int *out_h,
                                        int *out_xoff, int *out_yoff) {
    *out_w = 0; *out_h = 0; *out_xoff = 0; *out_yoff = 0;
    if (cp < 0x21u || cp > 0x7Eu) {
        if (cp <= 0x20u) return NULL;
        cp = '?'; /* replacement glyph for non-ASCII when no system font exists */
    }
    const char *s = bp_bf_strokes[cp - 0x20u];
    if (!s || !s[0]) return NULL;

    /* Grid coordinates: x in [0..8], y in [0..14] with baseline at y=3,
     * cap height at y=13 (span 10 units = 0.72 em). */
    float sx = (float)(px_w * 0.072);
    float sy = (float)(px_h * 0.072);
    float rad = (float)(fmax(px_w, px_h) * (is_bold ? 0.068 : 0.048));
    if (rad < 0.65f) rad = 0.65f;
    float shear = is_italic ? 0.20f : 0.0f;

    /* Parse segments and compute pixel bounding box. */
    float segs[64][4];
    int nseg = 0;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    bool have_prev = false;
    float px0 = 0.0f, py0 = 0.0f;
    for (const char *p = s; *p; ) {
        if (*p == ' ') { have_prev = false; p++; continue; }
        if (!p[1]) break;
        float gx = (float)(p[0] - 'a');
        float gy = (float)(p[1] - 'a') - 3.0f; /* baseline = 0, up = +y */
        float x = (gx + gy * shear) * sx;
        float y = -gy * sy; /* device y grows downward */
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
        if (have_prev && nseg < 64) {
            segs[nseg][0] = px0; segs[nseg][1] = py0;
            segs[nseg][2] = x;   segs[nseg][3] = y;
            nseg++;
        }
        px0 = x; py0 = y; have_prev = true;
        p += 2;
    }
    if (nseg == 0) {
        /* Single-point dot */
        segs[0][0] = px0; segs[0][1] = py0;
        segs[0][2] = px0; segs[0][3] = py0;
        nseg = 1;
    }

    int x0 = (int)floorf(minx - rad - 1.0f);
    int y0 = (int)floorf(miny - rad - 1.0f);
    int x1 = (int)ceilf(maxx + rad + 1.0f);
    int y1 = (int)ceilf(maxy + rad + 1.0f);
    int gw = x1 - x0;
    int gh = y1 - y0;
    if (gw <= 0 || gh <= 0 || gw > 512 || gh > 512) return NULL;

    uint8_t *bmp = (uint8_t *)calloc((size_t)gw * (size_t)gh, 1u);
    if (!bmp) return NULL;

    for (int iy = 0; iy < gh; iy++) {
        float py = (float)(y0 + iy) + 0.5f;
        uint8_t *row = bmp + (size_t)iy * (size_t)gw;
        for (int ix = 0; ix < gw; ix++) {
            float px = (float)(x0 + ix) + 0.5f;
            float best_d2 = 1e9f;
            for (int k = 0; k < nseg; k++) {
                float ax = segs[k][0], ay = segs[k][1];
                float bx = segs[k][2], by = segs[k][3];
                float dx = bx - ax, dy = by - ay;
                float l2 = dx * dx + dy * dy;
                float t = (l2 > 1e-6f) ? ((px - ax) * dx + (py - ay) * dy) / l2 : 0.0f;
                if (t < 0.0f) t = 0.0f;
                else if (t > 1.0f) t = 1.0f;
                float cx = ax + t * dx - px;
                float cy = ay + t * dy - py;
                float d2 = cx * cx + cy * cy;
                if (d2 < best_d2) best_d2 = d2;
            }
            float d = sqrtf(best_d2);
            float cov = rad + 0.5f - d;
            if (cov > 0.0f) {
                if (cov > 1.0f) cov = 1.0f;
                row[ix] = (uint8_t)(cov * 255.0f + 0.5f);
            }
        }
    }

    *out_w = gw;
    *out_h = gh;
    *out_xoff = x0;
    *out_yoff = y0;
    return bmp;
}

#endif /* BP_BUILTIN_FONT_H */
