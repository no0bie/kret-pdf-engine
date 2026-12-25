/* SPDX-License-Identifier: AGPL-3.0-only */
/* Self-contained, memory-bounded ITU-T T.88 (ISO/IEC 14492) JBIG2 decoder
 * for PDF /JBIG2Decode streams. See bp_jbig2.h for API and limits. */
#include "bp_jbig2.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ==================== Bounded Allocator ==================== */

typedef struct {
    size_t used;
    size_t limit;
    bool oom;
    bool error;
} jb2_mem;

static void *jb2_alloc(jb2_mem *m, size_t n) {
    if (n == 0) n = 1;
    if (m->oom || n > m->limit || m->used > m->limit - n) {
        m->oom = true;
        return NULL;
    }
    void *p = malloc(n);
    if (!p) {
        m->oom = true;
        return NULL;
    }
    m->used += n;
    return p;
}

static void *jb2_calloc(jb2_mem *m, size_t count, size_t elem) {
    if (count == 0 || elem == 0) return jb2_alloc(m, 1);
    if (count > SIZE_MAX / elem) {
        m->oom = true;
        return NULL;
    }
    size_t n = count * elem;
    if (m->oom || n > m->limit || m->used > m->limit - n) {
        m->oom = true;
        return NULL;
    }
    void *p = calloc(count, elem);
    if (!p) {
        m->oom = true;
        return NULL;
    }
    m->used += n;
    return p;
}

static void jb2_free(jb2_mem *m, void *p, size_t n) {
    if (!p) return;
    if (n == 0) n = 1;
    if (n <= m->used) m->used -= n;
    else m->used = 0;
    free(p);
}

/* ==================== Big-Endian Readers ==================== */

static inline uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t rd_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline int32_t rd_i32(const uint8_t *p) {
    return (int32_t)rd_u32(p);
}

/* ==================== 1-Bit Bitmap ==================== */

typedef struct {
    int w;
    int h;
    size_t stride;
    uint8_t *data; /* 1 = black/foreground, 0 = white/background, MSB first */
} jb2_bm;

static jb2_bm *jb2_bm_new(jb2_mem *m, int w, int h, int def_val) {
    if (w < 0 || h < 0) {
        m->error = true;
        return NULL;
    }
    if ((uint64_t)w * (uint64_t)h > BP_JBIG2_MAX_PIXELS) {
        m->oom = true;
        return NULL;
    }
    jb2_bm *bm = (jb2_bm *)jb2_calloc(m, 1, sizeof(jb2_bm));
    if (!bm) return NULL;
    bm->w = w;
    bm->h = h;
    bm->stride = ((size_t)w + 7u) / 8u;
    size_t bytes = bm->stride * (size_t)h;
    if (bytes > 0) {
        bm->data = (uint8_t *)jb2_alloc(m, bytes);
        if (!bm->data) {
            jb2_free(m, bm, sizeof(jb2_bm));
            return NULL;
        }
        memset(bm->data, def_val ? 0xFF : 0x00, bytes);
        if (def_val && (w & 7)) {
            uint8_t mask = (uint8_t)(0xFFu << (8u - (unsigned)(w & 7)));
            for (int y = 0; y < h; y++) bm->data[(size_t)y * bm->stride + bm->stride - 1] &= mask;
        }
    }
    return bm;
}

static void jb2_bm_free(jb2_mem *m, jb2_bm *bm) {
    if (!bm) return;
    if (bm->data) jb2_free(m, bm->data, bm->stride * (size_t)bm->h);
    jb2_free(m, bm, sizeof(jb2_bm));
}

static bool jb2_bm_grow_h(jb2_mem *m, jb2_bm *bm, int new_h, int def_val) {
    if (new_h <= bm->h) return true;
    if (new_h > BP_JBIG2_MAX_DIM || (uint64_t)bm->w * (uint64_t)new_h > BP_JBIG2_MAX_PIXELS) {
        m->oom = true;
        return false;
    }
    size_t old_bytes = bm->stride * (size_t)bm->h;
    size_t new_bytes = bm->stride * (size_t)new_h;
    uint8_t *nd = (uint8_t *)jb2_alloc(m, new_bytes);
    if (!nd) return false;
    if (old_bytes > 0 && bm->data) memcpy(nd, bm->data, old_bytes);
    memset(nd + old_bytes, def_val ? 0xFF : 0x00, new_bytes - old_bytes);
    if (def_val && (bm->w & 7) && bm->stride > 0) {
        uint8_t mask = (uint8_t)(0xFFu << (8u - (unsigned)(bm->w & 7)));
        for (int y = bm->h; y < new_h; y++) nd[(size_t)y * bm->stride + bm->stride - 1] &= mask;
    }
    if (bm->data) jb2_free(m, bm->data, old_bytes);
    bm->data = nd;
    bm->h = new_h;
    return true;
}

static inline int jb2_get(const jb2_bm *bm, int x, int y) {
    if ((unsigned)x >= (unsigned)bm->w || (unsigned)y >= (unsigned)bm->h) return 0;
    return (bm->data[(size_t)y * bm->stride + ((unsigned)x >> 3)] >> (7 - (x & 7))) & 1;
}

static inline void jb2_set(jb2_bm *bm, int x, int y, int v) {
    if ((unsigned)x >= (unsigned)bm->w || (unsigned)y >= (unsigned)bm->h) return;
    uint8_t *b = &bm->data[(size_t)y * bm->stride + ((unsigned)x >> 3)];
    uint8_t mask = (uint8_t)(1u << (7 - (x & 7)));
    if (v) *b |= mask;
    else *b &= (uint8_t)~mask;
}

/* Combination operators (ISO 14492 Table 2):
 * 0=OR, 1=AND, 2=XOR, 3=XNOR, 4=REPLACE */
static void jb2_compose(jb2_bm *dst, const jb2_bm *src, int dx, int dy, int op) {
    if (!dst || !src || !dst->data || !src->data || src->w <= 0 || src->h <= 0) return;
    int sx0 = dx < 0 ? -dx : 0;
    int sy0 = dy < 0 ? -dy : 0;
    int sx1 = src->w;
    int sy1 = src->h;
    if (dx + sx1 > dst->w) sx1 = dst->w - dx;
    if (dy + sy1 > dst->h) sy1 = dst->h - dy;
    if (sx0 >= sx1 || sy0 >= sy1) return;

    for (int sy = sy0; sy < sy1; sy++) {
        int ty = dy + sy;
        const uint8_t *srow = src->data + (size_t)sy * src->stride;
        uint8_t *drow = dst->data + (size_t)ty * dst->stride;
        for (int sx = sx0; sx < sx1; sx++) {
            int tx = dx + sx;
            int sv = (srow[(unsigned)sx >> 3] >> (7 - (sx & 7))) & 1;
            uint8_t *db = &drow[(unsigned)tx >> 3];
            uint8_t shift = (uint8_t)(7 - (tx & 7));
            int dv = (*db >> shift) & 1;
            int rv;
            switch (op) {
            case 0: rv = dv | sv; break;
            case 1: rv = dv & sv; break;
            case 2: rv = dv ^ sv; break;
            case 3: rv = !(dv ^ sv); break;
            default: rv = sv; break; /* 4 = REPLACE */
            }
            if (rv) *db |= (uint8_t)(1u << shift);
            else *db &= (uint8_t)~(1u << shift);
        }
    }
}

/* ==================== Bitstream Reader ==================== */

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;  /* byte index */
    int bit;     /* next bit to read: 7 down to 0 */
} jb2_bits;

static void jb2_bits_init(jb2_bits *b, const uint8_t *data, size_t len) {
    b->data = data;
    b->len = len;
    b->pos = 0;
    b->bit = 7;
}

static inline int jb2_bits_get1(jb2_bits *b) {
    if (b->pos >= b->len) return 0;
    int v = (b->data[b->pos] >> b->bit) & 1;
    if (--b->bit < 0) {
        b->bit = 7;
        b->pos++;
    }
    return v;
}

static inline uint32_t jb2_bits_get(jb2_bits *b, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | (uint32_t)jb2_bits_get1(b);
    return v;
}

static inline void jb2_bits_align(jb2_bits *b) {
    if (b->bit != 7) {
        b->bit = 7;
        b->pos++;
    }
}

static inline uint32_t jb2_bits_peek(const jb2_bits *b, int n) {
    jb2_bits tmp = *b;
    return jb2_bits_get(&tmp, n);
}

/* ==================== ITU-T T.6 MMR Decoder ==================== */

typedef struct {
    uint16_t code;
    uint8_t len;
    int16_t run;
} mmr_vlc;

static const mmr_vlc k_mmr_white_term[64] = {
    {0x35,8,0},{0x07,6,1},{0x07,4,2},{0x08,4,3},{0x0B,4,4},{0x0C,4,5},{0x0E,4,6},{0x0F,4,7},
    {0x13,5,8},{0x14,5,9},{0x07,5,10},{0x08,5,11},{0x08,6,12},{0x03,6,13},{0x34,6,14},{0x35,6,15},
    {0x2A,6,16},{0x2B,6,17},{0x27,7,18},{0x0C,7,19},{0x08,7,20},{0x17,7,21},{0x03,7,22},{0x04,7,23},
    {0x28,7,24},{0x2B,7,25},{0x13,7,26},{0x24,7,27},{0x18,7,28},{0x02,8,29},{0x03,8,30},{0x1A,8,31},
    {0x1B,8,32},{0x12,8,33},{0x13,8,34},{0x14,8,35},{0x15,8,36},{0x16,8,37},{0x17,8,38},{0x28,8,39},
    {0x29,8,40},{0x2A,8,41},{0x2B,8,42},{0x2C,8,43},{0x2D,8,44},{0x04,8,45},{0x05,8,46},{0x0A,8,47},
    {0x0B,8,48},{0x52,8,49},{0x53,8,50},{0x54,8,51},{0x55,8,52},{0x24,8,53},{0x25,8,54},{0x58,8,55},
    {0x59,8,56},{0x5A,8,57},{0x5B,8,58},{0x4A,8,59},{0x4B,8,60},{0x32,8,61},{0x33,8,62},{0x34,8,63}
};

static const mmr_vlc k_mmr_white_make[40] = {
    {0x1B,5,64},{0x12,5,128},{0x17,6,192},{0x37,7,256},{0x36,8,320},{0x37,8,384},
    {0x64,8,448},{0x65,8,512},{0x68,8,576},{0x67,8,640},{0xCC,9,704},{0xCD,9,768},
    {0xD2,9,832},{0xD3,9,896},{0xD4,9,960},{0xD5,9,1024},{0xD6,9,1088},{0xD7,9,1152},
    {0xD8,9,1216},{0xD9,9,1280},{0xDA,9,1344},{0xDB,9,1408},{0x98,9,1472},{0x99,9,1536},
    {0x9A,9,1600},{0x18,6,1664},{0x9B,9,1728},
    {0x08,11,1792},{0x0C,11,1856},{0x0D,11,1920},{0x12,12,1984},{0x13,12,2048},
    {0x14,12,2112},{0x15,12,2176},{0x16,12,2240},{0x17,12,2304},{0x1C,12,2368},
    {0x1D,12,2432},{0x1E,12,2496},{0x1F,12,2560}
};

static const mmr_vlc k_mmr_black_term[64] = {
    {0x37,10,0},{0x02,3,1},{0x03,2,2},{0x02,2,3},{0x03,3,4},{0x03,4,5},{0x02,4,6},{0x03,5,7},
    {0x05,6,8},{0x04,6,9},{0x04,7,10},{0x05,7,11},{0x07,7,12},{0x04,8,13},{0x07,8,14},{0x18,9,15},
    {0x17,10,16},{0x18,10,17},{0x08,10,18},{0x67,11,19},{0x68,11,20},{0x6C,11,21},{0x37,11,22},{0x28,11,23},
    {0x17,11,24},{0x18,11,25},{0xCA,12,26},{0xCB,12,27},{0xCC,12,28},{0xCD,12,29},{0x68,12,30},{0x69,12,31},
    {0x6A,12,32},{0x6B,12,33},{0xD2,12,34},{0xD3,12,35},{0xD4,12,36},{0xD5,12,37},{0xD6,12,38},{0xD7,12,39},
    {0x6C,12,40},{0x6D,12,41},{0xDA,12,42},{0xDB,12,43},{0x54,12,44},{0x55,12,45},{0x56,12,46},{0x57,12,47},
    {0x64,12,48},{0x65,12,49},{0x52,12,50},{0x53,12,51},{0x24,12,52},{0x37,12,53},{0x38,12,54},{0x27,12,55},
    {0x28,12,56},{0x58,12,57},{0x59,12,58},{0x2B,12,59},{0x2C,12,60},{0x5A,12,61},{0x66,12,62},{0x67,12,63}
};

static const mmr_vlc k_mmr_black_make[40] = {
    {0x0F,10,64},{0xC8,12,128},{0xC9,12,192},{0x5B,12,256},{0x33,12,320},{0x34,12,384},
    {0x35,12,448},{0x6C,13,512},{0x6D,13,576},{0x4A,13,640},{0x4B,13,704},{0x4C,13,768},
    {0x4D,13,832},{0x72,13,896},{0x73,13,960},{0x74,13,1024},{0x75,13,1088},{0x76,13,1152},
    {0x77,13,1216},{0x52,13,1280},{0x53,13,1344},{0x54,13,1408},{0x55,13,1472},{0x5A,13,1536},
    {0x5B,13,1600},{0x64,13,1664},{0x65,13,1728},
    {0x08,11,1792},{0x0C,11,1856},{0x0D,11,1920},{0x12,12,1984},{0x13,12,2048},
    {0x14,12,2112},{0x15,12,2176},{0x16,12,2240},{0x17,12,2304},{0x1C,12,2368},
    {0x1D,12,2432},{0x1E,12,2496},{0x1F,12,2560}
};

static int mmr_read_run(jb2_bits *b, bool is_black) {
    const mmr_vlc *term = is_black ? k_mmr_black_term : k_mmr_white_term;
    const mmr_vlc *make = is_black ? k_mmr_black_make : k_mmr_white_make;
    int total = 0;
    for (;;) {
        uint32_t acc = 0;
        int matched = -1;
        bool is_make = false;
        for (int len = 1; len <= 13; len++) {
            acc = (acc << 1) | (uint32_t)jb2_bits_get1(b);
            for (int i = 0; i < 64; i++) {
                if (term[i].len == len && term[i].code == acc) {
                    matched = term[i].run;
                    is_make = false;
                    goto got;
                }
            }
            for (int i = 0; i < 40; i++) {
                if (make[i].len == len && make[i].code == acc) {
                    matched = make[i].run;
                    is_make = true;
                    goto got;
                }
            }
        }
        return -1;
    got:
        total += matched;
        if (!is_make) return total;
        if (total > BP_JBIG2_MAX_DIM * 2) return -1;
    }
}

static int mmr_find_changing(const uint8_t *row, int w, int start, int cur_color) {
    if (!row) return w;
    int x = start;
    if (x < 0) x = 0;
    while (x < w) {
        int px = (row[(unsigned)x >> 3] >> (7 - (x & 7))) & 1;
        if (px != cur_color) return x;
        x++;
    }
    return w;
}

static bool jb2_decode_mmr(jb2_bm *bm, const uint8_t *data, size_t len, size_t *consumed) {
    jb2_bits b;
    jb2_bits_init(&b, data, len);
    int w = bm->w, h = bm->h;
    const uint8_t *ref_row = NULL;
    for (int y = 0; y < h; y++) {
        uint8_t *cur_row = bm->data + (size_t)y * bm->stride;
        memset(cur_row, 0, bm->stride);
        int a0 = -1;
        int color = 0; /* 0 = white, 1 = black */
        while (a0 < w) {
            /* Compute b1 and b2 on reference line */
            int b1, b2;
            if (!ref_row) {
                b1 = w;
                b2 = w;
            } else {
                int search = a0 < 0 ? 0 : a0;
                int ref_c0 = (search < w) ? ((ref_row[(unsigned)search >> 3] >> (7 - (search & 7))) & 1) : 0;
                if (a0 < 0) {
                    /* Imaginary white pixel at -1 */
                    b1 = (ref_c0 == 1) ? 0 : mmr_find_changing(ref_row, w, 0, 0);
                } else {
                    int pos = a0;
                    if (ref_c0 != color) {
                        /* Skip opposite color first, then find changing element to !color */
                        pos = mmr_find_changing(ref_row, w, a0, ref_c0);
                    }
                    b1 = mmr_find_changing(ref_row, w, pos, color);
                }
                b2 = (b1 < w) ? mmr_find_changing(ref_row, w, b1, !color) : w;
            }

            /* Decode 2D mode */
            int bit = jb2_bits_get1(&b);
            if (bit == 1) {
                /* V(0) */
                int a1 = b1;
                if (a1 > w) a1 = w;
                int start = a0 < 0 ? 0 : a0;
                if (color) {
                    for (int x = start; x < a1; x++) jb2_set(bm, x, y, 1);
                }
                a0 = a1;
                color ^= 1;
            } else {
                int b_next = jb2_bits_get1(&b);
                if (b_next == 1) {
                    /* 01x: VR(1) = 011, VL(1) = 010 */
                    int dir = jb2_bits_get1(&b) ? 1 : -1;
                    int a1 = b1 + dir;
                    if (a1 < 0) a1 = 0;
                    if (a1 > w) a1 = w;
                    int start = a0 < 0 ? 0 : a0;
                    if (color) {
                        for (int x = start; x < a1; x++) jb2_set(bm, x, y, 1);
                    }
                    a0 = a1;
                    color ^= 1;
                } else {
                    int b3 = jb2_bits_get1(&b);
                    if (b3 == 1) {
                        /* 001: Horizontal mode */
                        int r1 = mmr_read_run(&b, color != 0);
                        int r2 = mmr_read_run(&b, color == 0);
                        if (r1 < 0 || r2 < 0) return false;
                        int start = a0 < 0 ? 0 : a0;
                        int a1 = start + r1;
                        if (a1 > w) a1 = w;
                        if (color) {
                            for (int x = start; x < a1; x++) jb2_set(bm, x, y, 1);
                        }
                        int a2 = a1 + r2;
                        if (a2 > w) a2 = w;
                        if (!color) {
                            for (int x = a1; x < a2; x++) jb2_set(bm, x, y, 1);
                        }
                        a0 = a2;
                    } else {
                        int b4 = jb2_bits_get1(&b);
                        if (b4 == 1) {
                            /* 0001: Pass mode */
                            int start = a0 < 0 ? 0 : a0;
                            int end = b2 > w ? w : b2;
                            if (color) {
                                for (int x = start; x < end; x++) jb2_set(bm, x, y, 1);
                            }
                            a0 = end;
                        } else {
                            /* 0000... : V(+/-2), V(+/-3), or EOFB */
                            int b5 = jb2_bits_get1(&b);
                            if (b5 == 1) {
                                /* 00001x: VR(2)=000011, VL(2)=000010 */
                                int dir = jb2_bits_get1(&b) ? 2 : -2;
                                int a1 = b1 + dir;
                                if (a1 < 0) a1 = 0;
                                if (a1 > w) a1 = w;
                                int start = a0 < 0 ? 0 : a0;
                                if (color) {
                                    for (int x = start; x < a1; x++) jb2_set(bm, x, y, 1);
                                }
                                a0 = a1;
                                color ^= 1;
                            } else {
                                int b6 = jb2_bits_get1(&b);
                                if (b6 == 1) {
                                    /* 000001x: VR(3)=0000011, VL(3)=0000010 */
                                    int dir = jb2_bits_get1(&b) ? 3 : -3;
                                    int a1 = b1 + dir;
                                    if (a1 < 0) a1 = 0;
                                    if (a1 > w) a1 = w;
                                    int start = a0 < 0 ? 0 : a0;
                                    if (color) {
                                        for (int x = start; x < a1; x++) jb2_set(bm, x, y, 1);
                                    }
                                    a0 = a1;
                                    color ^= 1;
                                } else {
                                    /* EOFB or invalid */
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
        }
        ref_row = cur_row;
    }
    /* Optional 24-bit EOFB (000000000001 000000000001) */
    if (b.pos < b.len && jb2_bits_peek(&b, 24) == 0x001001u) {
        (void)jb2_bits_get(&b, 24);
    }
    jb2_bits_align(&b);
    if (consumed) *consumed = b.pos;
    return true;
}

/* ==================== MQ Arithmetic Decoder (Annex E) ==================== */

typedef struct {
    uint16_t qe;
    uint8_t nmps;
    uint8_t nlps;
    uint8_t sw;
} jb2_mq_state;

static const jb2_mq_state k_mq_states[47] = {
    {0x5601,  1,  1, 1}, {0x3401,  2,  6, 0}, {0x1801,  3,  9, 0}, {0x0AC1,  4, 12, 0},
    {0x0521,  5, 29, 0}, {0x0221, 38, 33, 0}, {0x5601,  7,  6, 1}, {0x5401,  8, 14, 0},
    {0x4801,  9, 14, 0}, {0x3801, 10, 14, 0}, {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0},
    {0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1}, {0x5401, 16, 14, 0},
    {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
    {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0},
    {0x1C01, 25, 22, 0}, {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0},
    {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0}, {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0},
    {0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0}, {0x02A1, 36, 33, 0},
    {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
    {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0},
    {0x0005, 45, 42, 0}, {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0}
};

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    uint32_t c;
    uint32_t a;
    int ct;
} jb2_mq;

static inline uint8_t mq_byte_at(const jb2_mq *mq, size_t idx) {
    return idx < mq->len ? mq->data[idx] : 0xFFu;
}

static void jb2_mq_bytein(jb2_mq *mq) {
    uint8_t b = mq_byte_at(mq, mq->pos);
    if (b == 0xFFu) {
        uint8_t b1 = mq_byte_at(mq, mq->pos + 1);
        if (b1 > 0x8Fu) {
            mq->c += 0xFF00u;
            mq->ct = 8;
        } else {
            mq->pos++;
            mq->c += (uint32_t)b1 << 9;
            mq->ct = 7;
        }
    } else {
        mq->pos++;
        uint8_t next = mq_byte_at(mq, mq->pos);
        mq->c += (uint32_t)next << 8;
        mq->ct = 8;
    }
}

static void jb2_mq_init(jb2_mq *mq, const uint8_t *data, size_t len) {
    mq->data = data;
    mq->len = len;
    mq->pos = 0;
    uint8_t b0 = mq_byte_at(mq, 0);
    mq->c = (uint32_t)b0 << 16;
    jb2_mq_bytein(mq);
    mq->c <<= 7;
    mq->ct -= 7;
    mq->a = 0x8000u;
}

static inline int jb2_mq_decode(jb2_mq *mq, uint8_t *cx) {
    uint8_t idx = *cx & 0x7Fu;
    int mps = (*cx >> 7) & 1;
    uint32_t qe = k_mq_states[idx].qe;
    mq->a -= qe;
    int d;
    if ((mq->c >> 16) < qe) {
        /* LPS exchange */
        if (mq->a < qe) {
            mq->a = qe;
            d = mps;
            idx = k_mq_states[idx].nmps;
        } else {
            mq->a = qe;
            d = mps ^ 1;
            if (k_mq_states[idx].sw) mps ^= 1;
            idx = k_mq_states[idx].nlps;
        }
        *cx = (uint8_t)((mps << 7) | idx);
        do {
            if (mq->ct == 0) jb2_mq_bytein(mq);
            mq->a <<= 1;
            mq->c <<= 1;
            mq->ct--;
        } while (mq->a < 0x8000u);
    } else {
        mq->c -= qe << 16;
        if ((mq->a & 0x8000u) == 0) {
            /* MPS exchange */
            if (mq->a < qe) {
                d = mps ^ 1;
                if (k_mq_states[idx].sw) mps ^= 1;
                idx = k_mq_states[idx].nlps;
            } else {
                d = mps;
                idx = k_mq_states[idx].nmps;
            }
            *cx = (uint8_t)((mps << 7) | idx);
            do {
                if (mq->ct == 0) jb2_mq_bytein(mq);
                mq->a <<= 1;
                mq->c <<= 1;
                mq->ct--;
            } while (mq->a < 0x8000u);
        } else {
            d = mps;
        }
    }
    return d;
}

/* Arithmetic integer decoder (Annex A.2), 512 contexts per procedure */
typedef struct {
    uint8_t cx[512];
} jb2_int_ctx;

/* Returns true if an integer was decoded, false if OOB. */
static bool jb2_arith_int(jb2_mq *mq, jb2_int_ctx *ic, int32_t *out) {
    uint32_t prev = 1;
    int s = jb2_mq_decode(mq, &ic->cx[prev]);
    prev = (prev << 1) | (uint32_t)s;

    int nbits;
    uint32_t offset;
    if (jb2_mq_decode(mq, &ic->cx[prev]) == 0) {
        prev = (prev << 1);
        nbits = 2; offset = 0;
    } else {
        prev = (prev << 1) | 1u;
        if (jb2_mq_decode(mq, &ic->cx[prev]) == 0) {
            prev = (prev << 1);
            nbits = 4; offset = 4;
        } else {
            prev = (prev << 1) | 1u;
            if (jb2_mq_decode(mq, &ic->cx[prev]) == 0) {
                prev = (prev << 1);
                nbits = 6; offset = 20;
            } else {
                prev = (prev << 1) | 1u;
                if (jb2_mq_decode(mq, &ic->cx[prev]) == 0) {
                    prev = (prev << 1);
                    nbits = 8; offset = 84;
                } else {
                    prev = (prev << 1) | 1u;
                    if (jb2_mq_decode(mq, &ic->cx[prev]) == 0) {
                        prev = (prev << 1);
                        nbits = 12; offset = 340;
                    } else {
                        prev = (prev << 1) | 1u;
                        nbits = 32; offset = 4436;
                    }
                }
            }
        }
    }

    uint32_t v = 0;
    for (int i = 0; i < nbits; i++) {
        int d = jb2_mq_decode(mq, &ic->cx[prev]);
        v = (v << 1) | (uint32_t)d;
        if (prev < 256u) prev = (prev << 1) | (uint32_t)d;
        else prev = (((prev << 1) | (uint32_t)d) & 511u) | 256u;
    }
    uint64_t mag = (uint64_t)v + (uint64_t)offset;
    if (s == 1 && mag == 0) return false; /* OOB */
    if (s == 1) *out = (int32_t)(-(int64_t)mag);
    else *out = (int32_t)mag;
    return true;
}

/* IAID decoder (Annex A.3) */
static uint32_t jb2_arith_iaid(jb2_mq *mq, uint8_t *cx, int code_len) {
    uint32_t prev = 1;
    for (int i = 0; i < code_len; i++) {
        int d = jb2_mq_decode(mq, &cx[prev]);
        prev = (prev << 1) | (uint32_t)d;
    }
    return prev - (1u << code_len);
}

/* ==================== Huffman Tables (Annex B) ==================== */

typedef struct {
    int32_t range_low;
    uint8_t pref_len;
    uint8_t range_len;
    uint8_t flags; /* bit0 = OOB, bit1 = lower range (subtract) */
    uint32_t prefix;
} jb2_huff_line;

typedef struct {
    jb2_huff_line *lines;
    jb2_huff_line *sorted;
    int nlines;
    int max_len;
    bool has_oob;
    uint32_t first_code[33];
    int len_count[33];
    int len_offset[33];
} jb2_huff;

static void jb2_huff_free(jb2_mem *m, jb2_huff *h) {
    if (!h) return;
    if (h->lines) jb2_free(m, h->lines, (size_t)h->nlines * sizeof(jb2_huff_line));
    if (h->sorted) jb2_free(m, h->sorted, (size_t)h->nlines * sizeof(jb2_huff_line));
    jb2_free(m, h, sizeof(jb2_huff));
}

/* Assign canonical prefix codes per ISO 14492 B.3 and build O(1) lookup arrays */
static bool jb2_huff_assign_codes(jb2_mem *m, jb2_huff *h) {
    int max_len = 0;
    memset(h->len_count, 0, sizeof(h->len_count));
    for (int i = 0; i < h->nlines; i++) {
        if (h->lines[i].pref_len > 32) return false;
        if (h->lines[i].pref_len > max_len) max_len = h->lines[i].pref_len;
        if (h->lines[i].pref_len > 0) h->len_count[h->lines[i].pref_len]++;
    }
    h->max_len = max_len;
    uint32_t code = 0;
    uint32_t next_code[33];
    h->first_code[0] = 0;
    next_code[0] = 0;
    int off = 0;
    for (int l = 1; l <= max_len; l++) {
        code = (code + (uint32_t)h->len_count[l - 1]) << 1;
        h->first_code[l] = code;
        next_code[l] = code;
        h->len_offset[l] = off;
        off += h->len_count[l];
    }
    if (h->sorted) {
        jb2_free(m, h->sorted, (size_t)h->nlines * sizeof(jb2_huff_line));
        h->sorted = NULL;
    }
    if (h->nlines > 0 && m) {
        h->sorted = (jb2_huff_line *)jb2_calloc(m, (size_t)h->nlines, sizeof(jb2_huff_line));
        if (!h->sorted) return false;
    }
    int write_pos[33];
    for (int l = 1; l <= max_len; l++) write_pos[l] = h->len_offset[l];
    for (int i = 0; i < h->nlines; i++) {
        int l = h->lines[i].pref_len;
        if (l > 0) {
            h->lines[i].prefix = next_code[l]++;
            if (h->sorted) h->sorted[write_pos[l]++] = h->lines[i];
        } else {
            h->lines[i].prefix = 0;
        }
    }
    return true;
}

/* Decode one value using O(1)-per-length canonical Huffman lookup.
 * Returns true if value decoded, false if OOB, sets *err = true on malformed prefix. */
static bool jb2_huff_decode(jb2_bits *b, const jb2_huff *h, int32_t *out, bool *err) {
    uint32_t acc = 0;
    int mlen = h->max_len;
    if (h->sorted) {
        for (int len = 1; len <= mlen; len++) {
            acc = (acc << 1) | (uint32_t)jb2_bits_get1(b);
            int cnt = h->len_count[len];
            if (cnt > 0) {
                uint32_t diff = acc - h->first_code[len];
                if (diff < (uint32_t)cnt) {
                    const jb2_huff_line *ln = &h->sorted[h->len_offset[len] + (int)diff];
                    if (ln->flags & 1u) return false; /* OOB */
                    uint32_t off = ln->range_len ? jb2_bits_get(b, ln->range_len) : 0u;
                    if (ln->flags & 2u) *out = ln->range_low - (int32_t)off;
                    else *out = ln->range_low + (int32_t)off;
                    return true;
                }
            }
        }
    } else {
        for (int len = 1; len <= mlen; len++) {
            acc = (acc << 1) | (uint32_t)jb2_bits_get1(b);
            for (int i = 0; i < h->nlines; i++) {
                const jb2_huff_line *ln = &h->lines[i];
                if (ln->pref_len == len && ln->prefix == acc) {
                    if (ln->flags & 1u) return false; /* OOB */
                    uint32_t off = ln->range_len ? jb2_bits_get(b, ln->range_len) : 0u;
                    if (ln->flags & 2u) *out = ln->range_low - (int32_t)off;
                    else *out = ln->range_low + (int32_t)off;
                    return true;
                }
            }
        }
    }
    if (err) *err = true;
    return false;
}

typedef struct {
    int32_t low;
    uint8_t plen;
    uint8_t rlen;
    uint8_t flags;
} jb2_std_line;

static const jb2_std_line k_tab_b1[] = {
    {0,1,4,0},{16,2,8,0},{272,3,16,0},{65808,3,32,0}
};
static const jb2_std_line k_tab_b2[] = {
    {0,1,0,0},{1,2,0,0},{2,3,0,0},{3,4,3,0},{11,5,6,0},{75,6,32,0},{0,6,0,1}
};
static const jb2_std_line k_tab_b3[] = {
    {-256,8,8,0},{0,1,0,0},{1,2,0,0},{2,3,0,0},{3,4,3,0},{11,5,6,0},
    {-257,8,32,2},{75,7,32,0},{0,6,0,1}
};
static const jb2_std_line k_tab_b4[] = {
    {1,1,0,0},{2,2,0,0},{3,3,0,0},{4,4,3,0},{12,5,6,0},{76,5,32,0}
};
static const jb2_std_line k_tab_b5[] = {
    {-255,7,8,0},{1,1,0,0},{2,2,0,0},{3,3,0,0},{4,4,3,0},{12,5,6,0},
    {-256,7,32,2},{76,6,32,0}
};
static const jb2_std_line k_tab_b6[] = {
    {-2048,5,10,0},{-1024,4,9,0},{-512,4,8,0},{-256,4,7,0},{-128,5,6,0},{-64,5,5,0},
    {-32,4,5,0},{0,2,7,0},{128,3,7,0},{256,3,8,0},{512,4,9,0},{1024,4,10,0},
    {-2049,6,32,2},{2048,6,32,0}
};
static const jb2_std_line k_tab_b7[] = {
    {-1024,4,9,0},{-512,3,8,0},{-256,4,7,0},{-128,5,6,0},{-64,5,5,0},{-32,4,5,0},
    {0,4,5,0},{32,5,5,0},{64,5,6,0},{128,4,7,0},{256,3,8,0},{512,3,9,0},{1024,3,10,0},
    {-1025,5,32,2},{2048,5,32,0}
};
static const jb2_std_line k_tab_b8[] = {
    {-15,8,3,0},{-7,9,1,0},{-5,8,1,0},{-3,9,0,0},{-2,7,0,0},{-1,4,0,0},
    {0,2,1,0},{2,5,0,0},{3,6,0,0},{4,3,4,0},{20,6,1,0},{22,4,4,0},
    {38,4,5,0},{70,5,6,0},{134,5,7,0},{262,6,7,0},{390,7,8,0},{646,6,10,0},
    {-16,9,32,2},{1670,9,32,0},{0,2,0,1}
};
static const jb2_std_line k_tab_b9[] = {
    {-31,8,4,0},{-15,9,2,0},{-11,8,2,0},{-7,9,1,0},{-5,7,1,0},{-3,4,1,0},
    {-1,3,1,0},{1,3,1,0},{3,5,1,0},{5,6,1,0},{7,3,5,0},{39,6,2,0},
    {43,4,5,0},{75,4,6,0},{139,5,7,0},{267,5,8,0},{523,6,8,0},{779,7,9,0},{1291,6,11,0},
    {-32,9,32,2},{3339,9,32,0},{0,2,0,1}
};
static const jb2_std_line k_tab_b10[] = {
    {-21,7,4,0},{-5,8,0,0},{-4,7,0,0},{-3,5,0,0},{-2,2,2,0},{2,5,0,0},
    {3,6,0,0},{4,7,0,0},{5,8,0,0},{6,2,6,0},{70,5,5,0},{102,6,5,0},
    {134,6,6,0},{198,6,7,0},{326,6,8,0},{582,6,9,0},{1094,6,10,0},{2118,7,11,0},
    {-22,8,32,2},{4166,8,32,0},{0,2,0,1}
};
static const jb2_std_line k_tab_b11[] = {
    {1,1,0,0},{2,2,1,0},{4,4,0,0},{5,4,1,0},{7,5,1,0},{9,5,2,0},
    {13,6,2,0},{17,7,2,0},{21,7,3,0},{29,7,4,0},{45,7,5,0},{77,7,6,0},{141,7,32,0}
};
static const jb2_std_line k_tab_b12[] = {
    {1,1,0,0},{2,2,0,0},{3,3,1,0},{5,5,0,0},{6,5,1,0},{8,6,1,0},
    {10,7,0,0},{11,7,1,0},{13,7,2,0},{17,7,3,0},{25,7,4,0},{41,8,5,0},{73,8,32,0}
};
static const jb2_std_line k_tab_b13[] = {
    {1,1,0,0},{2,3,0,0},{3,4,0,0},{4,5,0,0},{5,4,1,0},{7,3,3,0},
    {15,6,1,0},{17,6,2,0},{21,6,3,0},{29,6,4,0},{45,6,5,0},{77,7,6,0},{141,7,32,0}
};
static const jb2_std_line k_tab_b14[] = {
    {-2,3,0,0},{-1,3,0,0},{0,1,0,0},{1,3,0,0},{2,3,0,0}
};
static const jb2_std_line k_tab_b15[] = {
    {-24,7,4,0},{-8,6,2,0},{-4,5,1,0},{-2,4,0,0},{-1,3,0,0},{0,1,0,0},
    {1,3,0,0},{2,4,0,0},{3,5,1,0},{5,6,2,0},{9,7,4,0},{-25,7,32,2},{25,7,32,0}
};

static jb2_huff *jb2_huff_std(jb2_mem *m, int table_num) {
    const jb2_std_line *src = NULL;
    int n = 0;
    switch (table_num) {
    case 1: src = k_tab_b1; n = (int)(sizeof(k_tab_b1)/sizeof(k_tab_b1[0])); break;
    case 2: src = k_tab_b2; n = (int)(sizeof(k_tab_b2)/sizeof(k_tab_b2[0])); break;
    case 3: src = k_tab_b3; n = (int)(sizeof(k_tab_b3)/sizeof(k_tab_b3[0])); break;
    case 4: src = k_tab_b4; n = (int)(sizeof(k_tab_b4)/sizeof(k_tab_b4[0])); break;
    case 5: src = k_tab_b5; n = (int)(sizeof(k_tab_b5)/sizeof(k_tab_b5[0])); break;
    case 6: src = k_tab_b6; n = (int)(sizeof(k_tab_b6)/sizeof(k_tab_b6[0])); break;
    case 7: src = k_tab_b7; n = (int)(sizeof(k_tab_b7)/sizeof(k_tab_b7[0])); break;
    case 8: src = k_tab_b8; n = (int)(sizeof(k_tab_b8)/sizeof(k_tab_b8[0])); break;
    case 9: src = k_tab_b9; n = (int)(sizeof(k_tab_b9)/sizeof(k_tab_b9[0])); break;
    case 10: src = k_tab_b10; n = (int)(sizeof(k_tab_b10)/sizeof(k_tab_b10[0])); break;
    case 11: src = k_tab_b11; n = (int)(sizeof(k_tab_b11)/sizeof(k_tab_b11[0])); break;
    case 12: src = k_tab_b12; n = (int)(sizeof(k_tab_b12)/sizeof(k_tab_b12[0])); break;
    case 13: src = k_tab_b13; n = (int)(sizeof(k_tab_b13)/sizeof(k_tab_b13[0])); break;
    case 14: src = k_tab_b14; n = (int)(sizeof(k_tab_b14)/sizeof(k_tab_b14[0])); break;
    case 15: src = k_tab_b15; n = (int)(sizeof(k_tab_b15)/sizeof(k_tab_b15[0])); break;
    default: return NULL;
    }
    jb2_huff *h = (jb2_huff *)jb2_calloc(m, 1, sizeof(jb2_huff));
    if (!h) return NULL;
    h->lines = (jb2_huff_line *)jb2_calloc(m, (size_t)n, sizeof(jb2_huff_line));
    if (!h->lines) { jb2_free(m, h, sizeof(jb2_huff)); return NULL; }
    h->nlines = n;
    for (int i = 0; i < n; i++) {
        h->lines[i].range_low = src[i].low;
        h->lines[i].pref_len = src[i].plen;
        h->lines[i].range_len = src[i].rlen;
        h->lines[i].flags = src[i].flags;
        if (src[i].flags & 1u) h->has_oob = true;
    }
    jb2_huff_assign_codes(m, h);
    return h;
}

/* Custom Huffman table (segment type 53, ISO 14492 B.2) */
static jb2_huff *jb2_huff_parse_custom(jb2_mem *m, const uint8_t *data, size_t len) {
    if (len < 9) return NULL;
    uint8_t flags = data[0];
    bool has_oob = (flags & 1u) != 0;
    int htps = ((flags >> 1) & 7u) + 1;
    int htrs = ((flags >> 4) & 7u) + 1;
    int32_t htlow = rd_i32(data + 1);
    int32_t hthigh = rd_i32(data + 5);
    if (htlow > hthigh) return NULL;

    jb2_bits b;
    jb2_bits_init(&b, data + 9, len - 9);

    int cap = 32, n = 0;
    jb2_huff_line *lines = (jb2_huff_line *)jb2_calloc(m, (size_t)cap, sizeof(jb2_huff_line));
    if (!lines) return NULL;

    int64_t cur = htlow;
    while (cur < (int64_t)hthigh) {
        if (b.pos >= b.len) { jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line)); return NULL; }
        uint32_t plen = jb2_bits_get(&b, htps);
        uint32_t rlen = jb2_bits_get(&b, htrs);
        if (n + 4 > cap) {
            int ncap = cap * 2;
            jb2_huff_line *nl = (jb2_huff_line *)jb2_calloc(m, (size_t)ncap, sizeof(jb2_huff_line));
            if (!nl) { jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line)); return NULL; }
            memcpy(nl, lines, (size_t)n * sizeof(jb2_huff_line));
            jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line));
            lines = nl; cap = ncap;
        }
        lines[n].range_low = (int32_t)cur;
        lines[n].pref_len = (uint8_t)plen;
        lines[n].range_len = (uint8_t)rlen;
        lines[n].flags = 0;
        n++;
        cur += (int64_t)1 << rlen;
    }
    /* Lower range line */
    lines[n].range_low = htlow - 1;
    lines[n].pref_len = (uint8_t)jb2_bits_get(&b, htps);
    lines[n].range_len = 32;
    lines[n].flags = 2;
    n++;
    /* Upper range line */
    lines[n].range_low = (int32_t)cur;
    lines[n].pref_len = (uint8_t)jb2_bits_get(&b, htps);
    lines[n].range_len = 32;
    lines[n].flags = 0;
    n++;
    if (has_oob) {
        lines[n].range_low = 0;
        lines[n].pref_len = (uint8_t)jb2_bits_get(&b, htps);
        lines[n].range_len = 0;
        lines[n].flags = 1;
        n++;
    }

    jb2_huff *h = (jb2_huff *)jb2_calloc(m, 1, sizeof(jb2_huff));
    if (!h) { jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line)); return NULL; }
    /* Shrink to exact n so jb2_huff_free accounts cleanly */
    jb2_huff_line *exact = (jb2_huff_line *)jb2_calloc(m, (size_t)n, sizeof(jb2_huff_line));
    if (!exact) {
        jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line));
        jb2_free(m, h, sizeof(jb2_huff));
        return NULL;
    }
    memcpy(exact, lines, (size_t)n * sizeof(jb2_huff_line));
    jb2_free(m, lines, (size_t)cap * sizeof(jb2_huff_line));
    h->lines = exact;
    h->nlines = n;
    h->has_oob = has_oob;
    if (!jb2_huff_assign_codes(m, h)) {
        jb2_huff_free(m, h);
        return NULL;
    }
    return h;
}

/* ==================== Generic Region Decoder (Section 6.2) ==================== */

static bool jb2_decode_generic(jb2_mem *m, jb2_bm *bm, jb2_mq *mq, uint8_t *gb_stats,
                               int tmpl, bool tpgdon, const int8_t at[8]) {
    int w = bm->w, h = bm->h;
    int ltp = 0;
    for (int y = 0; y < h; y++) {
        if (tpgdon) {
            uint32_t sltp_cx;
            if (tmpl == 0) sltp_cx = 0x9B25u;
            else if (tmpl == 1) sltp_cx = 0x0795u;
            else if (tmpl == 2) sltp_cx = 0x00E5u;
            else sltp_cx = 0x0195u;
            ltp ^= jb2_mq_decode(mq, &gb_stats[sltp_cx]);
            if (ltp) {
                if (y > 0) {
                    memcpy(bm->data + (size_t)y * bm->stride,
                           bm->data + (size_t)(y - 1) * bm->stride, bm->stride);
                } else {
                    memset(bm->data, 0, bm->stride);
                }
                continue;
            }
        }
        for (int x = 0; x < w; x++) {
            uint32_t cx = 0;
            if (tmpl == 0) {
                /* ISO 14492 Figure 3: top-to-bottom, left-to-right */
                cx |= (uint32_t)jb2_get(bm, x + at[6], y + at[7]) << 15; /* A4 (-2,-2) */
                cx |= (uint32_t)jb2_get(bm, x - 1,     y - 2)     << 14;
                cx |= (uint32_t)jb2_get(bm, x,         y - 2)     << 13;
                cx |= (uint32_t)jb2_get(bm, x + 1,     y - 2)     << 12;
                cx |= (uint32_t)jb2_get(bm, x + at[4], y + at[5]) << 11; /* A3 (+2,-2) */
                cx |= (uint32_t)jb2_get(bm, x + at[2], y + at[3]) << 10; /* A2 (-3,-1) */
                cx |= (uint32_t)jb2_get(bm, x - 2,     y - 1)     << 9;
                cx |= (uint32_t)jb2_get(bm, x - 1,     y - 1)     << 8;
                cx |= (uint32_t)jb2_get(bm, x,         y - 1)     << 7;
                cx |= (uint32_t)jb2_get(bm, x + 1,     y - 1)     << 6;
                cx |= (uint32_t)jb2_get(bm, x + 2,     y - 1)     << 5;
                cx |= (uint32_t)jb2_get(bm, x + at[0], y + at[1]) << 4;  /* A1 (+3,-1) */
                cx |= (uint32_t)jb2_get(bm, x - 4,     y)         << 3;
                cx |= (uint32_t)jb2_get(bm, x - 3,     y)         << 2;
                cx |= (uint32_t)jb2_get(bm, x - 2,     y)         << 1;
                cx |= (uint32_t)jb2_get(bm, x - 1,     y);
            } else if (tmpl == 1) {
                cx |= (uint32_t)jb2_get(bm, x - 1, y - 2) << 12;
                cx |= (uint32_t)jb2_get(bm, x,     y - 2) << 11;
                cx |= (uint32_t)jb2_get(bm, x + 1, y - 2) << 10;
                cx |= (uint32_t)jb2_get(bm, x + 2, y - 2) << 9;
                cx |= (uint32_t)jb2_get(bm, x - 2, y - 1) << 8;
                cx |= (uint32_t)jb2_get(bm, x - 1, y - 1) << 7;
                cx |= (uint32_t)jb2_get(bm, x,     y - 1) << 6;
                cx |= (uint32_t)jb2_get(bm, x + 1, y - 1) << 5;
                cx |= (uint32_t)jb2_get(bm, x + 2, y - 1) << 4;
                cx |= (uint32_t)jb2_get(bm, x + at[0], y + at[1]) << 3;
                cx |= (uint32_t)jb2_get(bm, x - 3, y) << 2;
                cx |= (uint32_t)jb2_get(bm, x - 2, y) << 1;
                cx |= (uint32_t)jb2_get(bm, x - 1, y);
            } else if (tmpl == 2) {
                cx |= (uint32_t)jb2_get(bm, x - 1, y - 2) << 9;
                cx |= (uint32_t)jb2_get(bm, x,     y - 2) << 8;
                cx |= (uint32_t)jb2_get(bm, x + 1, y - 2) << 7;
                cx |= (uint32_t)jb2_get(bm, x - 2, y - 1) << 6;
                cx |= (uint32_t)jb2_get(bm, x - 1, y - 1) << 5;
                cx |= (uint32_t)jb2_get(bm, x,     y - 1) << 4;
                cx |= (uint32_t)jb2_get(bm, x + 1, y - 1) << 3;
                cx |= (uint32_t)jb2_get(bm, x + at[0], y + at[1]) << 2;
                cx |= (uint32_t)jb2_get(bm, x - 2, y) << 1;
                cx |= (uint32_t)jb2_get(bm, x - 1, y);
            } else {
                /* ISO 14492 Figure 6: Template 3 (10-bit) */
                cx |= (uint32_t)jb2_get(bm, x - 3, y - 1) << 9;
                cx |= (uint32_t)jb2_get(bm, x - 2, y - 1) << 8;
                cx |= (uint32_t)jb2_get(bm, x - 1, y - 1) << 7;
                cx |= (uint32_t)jb2_get(bm, x,     y - 1) << 6;
                cx |= (uint32_t)jb2_get(bm, x + 1, y - 1) << 5;
                cx |= (uint32_t)jb2_get(bm, x + at[0], y + at[1]) << 4;
                cx |= (uint32_t)jb2_get(bm, x - 4, y) << 3;
                cx |= (uint32_t)jb2_get(bm, x - 3, y) << 2;
                cx |= (uint32_t)jb2_get(bm, x - 2, y) << 1;
                cx |= (uint32_t)jb2_get(bm, x - 1, y);
            }
            int d = jb2_mq_decode(mq, &gb_stats[cx]);
            if (d) jb2_set(bm, x, y, 1);
        }
    }
    (void)m;
    return true;
}

/* ==================== Generic Refinement Decoder (Section 6.3) ==================== */

static bool jb2_decode_refinement(jb2_bm *bm, const jb2_bm *ref, int rdx, int rdy,
                                  jb2_mq *mq, uint8_t *gr_stats,
                                  int tmpl, bool tpgron, const int8_t at[4]) {
    int w = bm->w, h = bm->h;
    int ltp = 0;
    for (int y = 0; y < h; y++) {
        if (tpgron) {
            uint32_t sltp_cx = (tmpl == 0) ? 0x0010u : 0x0008u;
            ltp ^= jb2_mq_decode(mq, &gr_stats[sltp_cx]);
        }
        for (int x = 0; x < w; x++) {
            int rx = x - rdx;
            int ry = y - rdy;
            if (tpgron && ltp) {
                int p0 = jb2_get(ref, rx, ry);
                bool same = true;
                for (int dy = -1; dy <= 1 && same; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        if (jb2_get(ref, rx + dx, ry + dy) != p0) { same = false; break; }
                    }
                }
                if (same) {
                    if (p0) jb2_set(bm, x, y, 1);
                    continue;
                }
            }
            uint32_t cx = 0;
            if (tmpl == 0) {
                /* 13-bit context (Figure 12) */
                cx |= (uint32_t)jb2_get(bm,  x + at[0], y + at[1]) << 12; /* RA1 */
                cx |= (uint32_t)jb2_get(bm,  x,         y - 1)     << 11;
                cx |= (uint32_t)jb2_get(bm,  x + 1,     y - 1)     << 10;
                cx |= (uint32_t)jb2_get(bm,  x - 1,     y)         << 9;
                cx |= (uint32_t)jb2_get(ref, rx + at[2], ry + at[3]) << 8; /* RA2 */
                cx |= (uint32_t)jb2_get(ref, rx,         ry - 1)   << 7;
                cx |= (uint32_t)jb2_get(ref, rx + 1,     ry - 1)   << 6;
                cx |= (uint32_t)jb2_get(ref, rx - 1,     ry)       << 5;
                cx |= (uint32_t)jb2_get(ref, rx,         ry)       << 4;
                cx |= (uint32_t)jb2_get(ref, rx + 1,     ry)       << 3;
                cx |= (uint32_t)jb2_get(ref, rx - 1,     ry + 1)   << 2;
                cx |= (uint32_t)jb2_get(ref, rx,         ry + 1)   << 1;
                cx |= (uint32_t)jb2_get(ref, rx + 1,     ry + 1);
            } else {
                /* 10-bit context (Figure 13) */
                cx |= (uint32_t)jb2_get(bm,  x - 1, y - 1) << 9;
                cx |= (uint32_t)jb2_get(bm,  x,     y - 1) << 8;
                cx |= (uint32_t)jb2_get(bm,  x + 1, y - 1) << 7;
                cx |= (uint32_t)jb2_get(bm,  x - 1, y)     << 6;
                cx |= (uint32_t)jb2_get(ref, rx,     ry - 1) << 5;
                cx |= (uint32_t)jb2_get(ref, rx - 1, ry)     << 4;
                cx |= (uint32_t)jb2_get(ref, rx,     ry)     << 3;
                cx |= (uint32_t)jb2_get(ref, rx + 1, ry)     << 2;
                cx |= (uint32_t)jb2_get(ref, rx,     ry + 1) << 1;
                cx |= (uint32_t)jb2_get(ref, rx + 1, ry + 1);
            }
            int d = jb2_mq_decode(mq, &gr_stats[cx]);
            if (d) jb2_set(bm, x, y, 1);
        }
    }
    return true;
}

/* ==================== Stored Segment Results ==================== */

typedef struct {
    jb2_bm **syms;
    int nsyms;
    uint8_t *gb_stats; /* optional retained generic stats (65536 bytes) */
    uint8_t *gr_stats; /* optional retained refinement stats (8192 bytes) */
} jb2_symdict;

typedef struct {
    jb2_bm **pats;
    int npats;
} jb2_patdict;

enum {
    JB2_RES_NONE = 0,
    JB2_RES_SYMDICT = 1,
    JB2_RES_PATDICT = 2,
    JB2_RES_BITMAP = 3,
    JB2_RES_HUFF = 4
};

typedef struct {
    uint32_t number;
    uint8_t type;
    int res_kind;
    void *res;
} jb2_seg_entry;

typedef struct {
    jb2_mem mem;
    jb2_seg_entry *segs;
    int nsegs;
    int cap_segs;

    bool have_page_info;
    bool page_complete;
    int page_w;
    int page_h;
    bool unknown_h;
    int def_pixel;
    int def_combop;
    int max_stripe;
    int cur_y;
    jb2_bm *page_bm;
} jb2_doc;

static void jb2_symdict_free(jb2_mem *m, jb2_symdict *sd) {
    if (!sd) return;
    if (sd->syms) {
        for (int i = 0; i < sd->nsyms; i++) jb2_bm_free(m, sd->syms[i]);
        jb2_free(m, sd->syms, (size_t)sd->nsyms * sizeof(jb2_bm *));
    }
    if (sd->gb_stats) jb2_free(m, sd->gb_stats, 65536);
    if (sd->gr_stats) jb2_free(m, sd->gr_stats, 8192);
    jb2_free(m, sd, sizeof(jb2_symdict));
}

static void jb2_patdict_free(jb2_mem *m, jb2_patdict *pd) {
    if (!pd) return;
    if (pd->pats) {
        for (int i = 0; i < pd->npats; i++) jb2_bm_free(m, pd->pats[i]);
        jb2_free(m, pd->pats, (size_t)pd->npats * sizeof(jb2_bm *));
    }
    jb2_free(m, pd, sizeof(jb2_patdict));
}

static void jb2_doc_cleanup(jb2_doc *doc) {
    for (int i = 0; i < doc->nsegs; i++) {
        jb2_seg_entry *e = &doc->segs[i];
        if (!e->res) continue;
        if (e->res_kind == JB2_RES_SYMDICT) jb2_symdict_free(&doc->mem, (jb2_symdict *)e->res);
        else if (e->res_kind == JB2_RES_PATDICT) jb2_patdict_free(&doc->mem, (jb2_patdict *)e->res);
        else if (e->res_kind == JB2_RES_BITMAP) jb2_bm_free(&doc->mem, (jb2_bm *)e->res);
        else if (e->res_kind == JB2_RES_HUFF) jb2_huff_free(&doc->mem, (jb2_huff *)e->res);
    }
    if (doc->segs) jb2_free(&doc->mem, doc->segs, (size_t)doc->cap_segs * sizeof(jb2_seg_entry));
    jb2_bm_free(&doc->mem, doc->page_bm);
}

static jb2_seg_entry *jb2_find_seg(jb2_doc *doc, uint32_t num) {
    for (int i = doc->nsegs - 1; i >= 0; i--) {
        if (doc->segs[i].number == num) return &doc->segs[i];
    }
    return NULL;
}

static bool jb2_add_seg(jb2_doc *doc, uint32_t num, uint8_t type, int kind, void *res) {
    if (doc->nsegs >= doc->cap_segs) {
        int ncap = doc->cap_segs ? doc->cap_segs * 2 : 32;
        jb2_seg_entry *ns = (jb2_seg_entry *)jb2_calloc(&doc->mem, (size_t)ncap, sizeof(jb2_seg_entry));
        if (!ns) return false;
        if (doc->segs) {
            memcpy(ns, doc->segs, (size_t)doc->nsegs * sizeof(jb2_seg_entry));
            jb2_free(&doc->mem, doc->segs, (size_t)doc->cap_segs * sizeof(jb2_seg_entry));
        }
        doc->segs = ns;
        doc->cap_segs = ncap;
    }
    doc->segs[doc->nsegs].number = num;
    doc->segs[doc->nsegs].type = type;
    doc->segs[doc->nsegs].res_kind = kind;
    doc->segs[doc->nsegs].res = res;
    doc->nsegs++;
    return true;
}

/* ==================== Text Region Decoder (Section 6.4) ==================== */

typedef struct {
    bool huff;
    bool refine;
    int log_strips;
    int ref_corner;
    bool transposed;
    int combop;
    int def_pixel;
    int ds_offset;
    int rtemplate;
    int8_t rat[4];
    uint32_t num_instances;
    bool consume_strip_oob;
    const jb2_huff *h_fs;
    const jb2_huff *h_ds;
    const jb2_huff *h_dt;
    const jb2_huff *h_rdw;
    const jb2_huff *h_rdh;
    const jb2_huff *h_rdx;
    const jb2_huff *h_rdy;
    const jb2_huff *h_rsize;
} jb2_text_params;

/* Decode symbol ID Huffman table from bitstream (Section 7.4.3.1.7) */
static jb2_huff *jb2_decode_symid_huff(jb2_mem *m, jb2_bits *b, int nsyms) {
    jb2_huff_line rc_lines[35];
    for (int i = 0; i < 35; i++) {
        rc_lines[i].range_low = i;
        rc_lines[i].pref_len = (uint8_t)jb2_bits_get(b, 4);
        rc_lines[i].range_len = 0;
        rc_lines[i].flags = 0;
        rc_lines[i].prefix = 0;
    }
    jb2_huff rc_tab;
    memset(&rc_tab, 0, sizeof(rc_tab));
    rc_tab.lines = rc_lines;
    rc_tab.nlines = 35;
    if (!jb2_huff_assign_codes(NULL, &rc_tab)) return NULL;

    jb2_huff *h = (jb2_huff *)jb2_calloc(m, 1, sizeof(jb2_huff));
    if (!h) return NULL;
    h->lines = (jb2_huff_line *)jb2_calloc(m, (size_t)(nsyms > 0 ? nsyms : 1), sizeof(jb2_huff_line));
    if (!h->lines) { jb2_free(m, h, sizeof(jb2_huff)); return NULL; }
    h->nlines = nsyms;

    int i = 0;
    uint8_t prev_len = 0;
    bool err = false;
    while (i < nsyms) {
        int32_t code = 0;
        if (!jb2_huff_decode(b, &rc_tab, &code, &err) || err) {
            jb2_huff_free(m, h);
            return NULL;
        }
        if (code < 32) {
            h->lines[i].range_low = i;
            h->lines[i].pref_len = (uint8_t)code;
            h->lines[i].range_len = 0;
            h->lines[i].flags = 0;
            prev_len = (uint8_t)code;
            i++;
        } else if (code == 32) {
            if (i == 0) { jb2_huff_free(m, h); return NULL; }
            int rep = (int)jb2_bits_get(b, 2) + 3;
            for (int k = 0; k < rep && i < nsyms; k++, i++) {
                h->lines[i].range_low = i;
                h->lines[i].pref_len = prev_len;
                h->lines[i].range_len = 0;
                h->lines[i].flags = 0;
            }
        } else if (code == 33) {
            int rep = (int)jb2_bits_get(b, 3) + 3;
            for (int k = 0; k < rep && i < nsyms; k++, i++) {
                h->lines[i].range_low = i;
                h->lines[i].pref_len = 0;
                h->lines[i].range_len = 0;
                h->lines[i].flags = 0;
            }
            prev_len = 0;
        } else if (code == 34) {
            int rep = (int)jb2_bits_get(b, 7) + 11;
            for (int k = 0; k < rep && i < nsyms; k++, i++) {
                h->lines[i].range_low = i;
                h->lines[i].pref_len = 0;
                h->lines[i].range_len = 0;
                h->lines[i].flags = 0;
            }
            prev_len = 0;
        } else {
            jb2_huff_free(m, h);
            return NULL;
        }
    }
    jb2_bits_align(b);
    if (!jb2_huff_assign_codes(m, h)) { jb2_huff_free(m, h); return NULL; }
    return h;
}

/* Shared text region decoder (used by both Text Region segments AND Symbol Dict SDREFAGG) */
static bool jb2_decode_text_body(jb2_mem *m, jb2_bm *bm,
                                 const jb2_text_params *tp,
                                 jb2_bm *const *syms, int nsyms,
                                 jb2_mq *mq, jb2_bits *bits,
                                 const jb2_huff *symid_huff,
                                 uint8_t *gr_stats,
                                 jb2_int_ctx *iadt, jb2_int_ctx *iafs,
                                 jb2_int_ctx *iads, jb2_int_ctx *iait,
                                 jb2_int_ctx *iari, jb2_int_ctx *iardw,
                                 jb2_int_ctx *iardh, jb2_int_ctx *iardx,
                                 jb2_int_ctx *iardy, uint8_t *iaid_cx, int iaid_len) {
    int strips = 1 << tp->log_strips;
    bool err = false;

    int32_t dt_val = 0;
    if (tp->huff) {
        if (!jb2_huff_decode(bits, tp->h_dt, &dt_val, &err) || err) return false;
    } else {
        if (!jb2_arith_int(mq, iadt, &dt_val)) return false;
    }
    int32_t stript = -(dt_val * strips);
    int32_t firsts = 0;
    uint32_t ninst = 0;

    while (ninst < tp->num_instances) {
        if (tp->huff) {
            if (!jb2_huff_decode(bits, tp->h_dt, &dt_val, &err) || err) return false;
        } else {
            if (!jb2_arith_int(mq, iadt, &dt_val)) return false;
        }
        stript += dt_val * strips;

        bool first_in_strip = true;
        int32_t curs = 0;
        while (ninst < tp->num_instances || tp->consume_strip_oob) {
            if (first_in_strip) {
                if (ninst >= tp->num_instances) break;
                int32_t dfs = 0;
                if (tp->huff) {
                    if (!jb2_huff_decode(bits, tp->h_fs, &dfs, &err) || err) return false;
                } else {
                    if (!jb2_arith_int(mq, iafs, &dfs)) return false;
                }
                firsts += dfs;
                curs = firsts;
                first_in_strip = false;
            } else {
                int32_t ids = 0;
                bool ok;
                if (tp->huff) {
                    ok = jb2_huff_decode(bits, tp->h_ds, &ids, &err);
                    if (err) return false;
                } else {
                    ok = jb2_arith_int(mq, iads, &ids);
                }
                if (!ok) break; /* OOB: end of strip */
                if (ninst >= tp->num_instances) break;
                curs += ids + tp->ds_offset;
            }

            int32_t curt = 0;
            if (strips > 1) {
                if (tp->huff) curt = (int32_t)jb2_bits_get(bits, tp->log_strips);
                else if (!jb2_arith_int(mq, iait, &curt)) return false;
            }
            int32_t ti = stript + curt;

            uint32_t symid = 0;
            if (tp->huff) {
                int32_t sv = 0;
                if (!jb2_huff_decode(bits, symid_huff, &sv, &err) || err) return false;
                symid = (uint32_t)sv;
            } else {
                symid = jb2_arith_iaid(mq, iaid_cx, iaid_len);
            }
            if ((int)symid >= nsyms || !syms[symid]) return false;

            int32_t ri = 0;
            if (tp->refine) {
                if (tp->huff) ri = jb2_bits_get1(bits);
                else if (!jb2_arith_int(mq, iari, &ri)) return false;
            }

            const jb2_bm *glyph = syms[symid];
            jb2_bm *ref_glyph = NULL;
            if (ri) {
                int32_t rdw = 0, rdh = 0, rdx = 0, rdy = 0;
                if (tp->huff) {
                    if (!jb2_huff_decode(bits, tp->h_rdw, &rdw, &err) || err) return false;
                    if (!jb2_huff_decode(bits, tp->h_rdh, &rdh, &err) || err) return false;
                    if (!jb2_huff_decode(bits, tp->h_rdx, &rdx, &err) || err) return false;
                    if (!jb2_huff_decode(bits, tp->h_rdy, &rdy, &err) || err) return false;
                    int32_t rsize = 0;
                    if (!jb2_huff_decode(bits, tp->h_rsize, &rsize, &err) || err || rsize < 0) return false;
                    jb2_bits_align(bits);
                    if (bits->pos + (size_t)rsize > bits->len) return false;
                    int gw = glyph->w + rdw;
                    int gh = glyph->h + rdh;
                    if (gw < 0 || gh < 0) return false;
                    ref_glyph = jb2_bm_new(m, gw, gh, 0);
                    if (!ref_glyph) return false;
                    int dx_off = (rdw >> 1) + rdx;
                    int dy_off = (rdh >> 1) + rdy;
                    /* Floor division for negative odd rdw/rdh per ISO 14492 6.4.11 */
                    if (rdw < 0 && (rdw & 1)) dx_off = ((rdw - 1) / 2) + rdx;
                    if (rdh < 0 && (rdh & 1)) dy_off = ((rdh - 1) / 2) + rdy;
                    jb2_mq rmq;
                    jb2_mq_init(&rmq, bits->data + bits->pos, (size_t)rsize);
                    jb2_decode_refinement(ref_glyph, glyph, dx_off, dy_off,
                                          &rmq, gr_stats, tp->rtemplate, false, tp->rat);
                    bits->pos += (size_t)rsize;
                } else {
                    if (!jb2_arith_int(mq, iardw, &rdw)) return false;
                    if (!jb2_arith_int(mq, iardh, &rdh)) return false;
                    if (!jb2_arith_int(mq, iardx, &rdx)) return false;
                    if (!jb2_arith_int(mq, iardy, &rdy)) return false;
                    int gw = glyph->w + rdw;
                    int gh = glyph->h + rdh;
                    if (gw < 0 || gh < 0) return false;
                    ref_glyph = jb2_bm_new(m, gw, gh, 0);
                    if (!ref_glyph) return false;
                    int dx_off = (rdw >= 0 ? (rdw / 2) : ((rdw - 1) / 2)) + rdx;
                    int dy_off = (rdh >= 0 ? (rdh / 2) : ((rdh - 1) / 2)) + rdy;
                    jb2_decode_refinement(ref_glyph, glyph, dx_off, dy_off,
                                          mq, gr_stats, tp->rtemplate, false, tp->rat);
                }
                glyph = ref_glyph;
            }

            int wi = glyph->w, hi = glyph->h;
            if (!tp->transposed && (tp->ref_corner == 1 || tp->ref_corner == 3)) {
                curs += wi - 1;
            } else if (tp->transposed && (tp->ref_corner == 0 || tp->ref_corner == 2)) {
                curs += hi - 1;
            }

            int32_t si = curs;
            int gx, gy;
            if (!tp->transposed) {
                if (tp->ref_corner == 0)      { gx = si;          gy = ti - hi + 1; } /* BOTTOMLEFT */
                else if (tp->ref_corner == 1) { gx = si;          gy = ti;          } /* TOPLEFT */
                else if (tp->ref_corner == 2) { gx = si - wi + 1; gy = ti - hi + 1; } /* BOTTOMRIGHT */
                else                          { gx = si - wi + 1; gy = ti;          } /* TOPRIGHT */
            } else {
                if (tp->ref_corner == 0)      { gx = ti;          gy = si;          }
                else if (tp->ref_corner == 1) { gx = ti - wi + 1; gy = si;          }
                else if (tp->ref_corner == 2) { gx = ti;          gy = si - hi + 1; }
                else                          { gx = ti - wi + 1; gy = si - hi + 1; }
            }
            /* Note: wait - recheck ISO 14492 6.4.5 step 3.c.vi-ix!
             * Actually:
             * !transposed:
             *   ref_corner == TOPLEFT (1) or BOTTOMLEFT (0): before draw curs unchanged; after draw curs += wi - 1
             *   ref_corner == TOPRIGHT (3) or BOTTOMRIGHT (2): before draw curs += wi - 1; after draw unchanged!
             * Let's fix the pre/post curs adjustment cleanly right below! */
            (void)gx; (void)gy;
            if (!tp->transposed) {
                /* Undo our speculative pre-adjust above and apply exact ISO 14492 6.4.5 */
                if (tp->ref_corner == 1 || tp->ref_corner == 3) curs -= wi - 1;
                if (tp->ref_corner == 2 || tp->ref_corner == 3) curs += wi - 1;
                si = curs;
                if (tp->ref_corner == 0)      { gx = si;          gy = ti - hi + 1; } /* BOTTOMLEFT */
                else if (tp->ref_corner == 1) { gx = si;          gy = ti;          } /* TOPLEFT */
                else if (tp->ref_corner == 2) { gx = si - wi + 1; gy = ti - hi + 1; } /* BOTTOMRIGHT */
                else                          { gx = si - wi + 1; gy = ti;          } /* TOPRIGHT */
                if (tp->ref_corner == 0 || tp->ref_corner == 1) curs += wi - 1;
            } else {
                if (tp->ref_corner == 0 || tp->ref_corner == 2) curs -= hi - 1;
                if (tp->ref_corner == 0 || tp->ref_corner == 2) curs += hi - 1;
                si = curs;
                if (tp->ref_corner == 0)      { gx = ti;          gy = si - hi + 1; } /* BOTTOMLEFT */
                else if (tp->ref_corner == 1) { gx = ti;          gy = si;          } /* TOPLEFT */
                else if (tp->ref_corner == 2) { gx = ti - wi + 1; gy = si - hi + 1; } /* BOTTOMRIGHT */
                else                          { gx = ti - wi + 1; gy = si;          } /* TOPRIGHT */
                if (tp->ref_corner == 1 || tp->ref_corner == 3) curs += hi - 1;
            }

            jb2_compose(bm, glyph, gx, gy, tp->combop);
            if (ref_glyph) jb2_bm_free(m, ref_glyph);
            ninst++;
        }
    }
    return true;
}

/* ==================== Symbol Dictionary Segment (Type 0) ==================== */

static jb2_symdict *jb2_decode_symdict(jb2_doc *doc, const uint8_t *data, size_t len,
                                       const uint32_t *refs, int nrefs) {
    jb2_mem *m = &doc->mem;
    if (len < 10) return NULL;
    uint16_t flags = rd_u16(data);
    bool sdhuff = (flags & 1u) != 0;
    bool sdrefagg = (flags & 2u) != 0;
    int huff_dh_sel = (flags >> 2) & 3;
    int huff_dw_sel = (flags >> 4) & 3;
    int huff_bmsize_sel = (flags >> 6) & 1;
    int huff_agginst_sel = (flags >> 7) & 1;
    bool ctx_used = (flags & 0x0100u) != 0;
    bool ctx_retained = (flags & 0x0200u) != 0;
    int sdtemplate = (flags >> 10) & 3;
    int sdrtemplate = (flags >> 12) & 1;

    size_t pos = 2;
    int8_t sdat[8] = {0};
    if (!sdhuff) {
        int nat = (sdtemplate == 0) ? 8 : 2;
        if (pos + (size_t)nat > len) return NULL;
        for (int i = 0; i < nat; i++) sdat[i] = (int8_t)data[pos++];
    }
    int8_t sdrat[4] = {0};
    if (sdrefagg && sdrtemplate == 0) {
        if (pos + 4 > len) return NULL;
        for (int i = 0; i < 4; i++) sdrat[i] = (int8_t)data[pos++];
    }
    if (pos + 8 > len) return NULL;
    uint32_t num_ex_syms = rd_u32(data + pos); pos += 4;
    uint32_t num_new_syms = rd_u32(data + pos); pos += 4;
    if (num_new_syms > 1000000u || num_ex_syms > 1000000u) return NULL;

    /* Collect input symbols, custom Huffman tables, and last referred symdict for context reuse */
    int n_in_syms = 0;
    const jb2_symdict *last_sd = NULL;
    const jb2_huff *custom_tabs[16];
    int n_custom = 0;
    for (int i = 0; i < nrefs; i++) {
        jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
        if (!se || !se->res) continue;
        if (se->res_kind == JB2_RES_SYMDICT) {
            const jb2_symdict *sd = (const jb2_symdict *)se->res;
            n_in_syms += sd->nsyms;
            last_sd = sd;
        } else if (se->res_kind == JB2_RES_HUFF && n_custom < 16) {
            custom_tabs[n_custom++] = (const jb2_huff *)se->res;
        }
    }

    int total_syms = n_in_syms + (int)num_new_syms;
    if (total_syms > 2000000 || (int)num_ex_syms > total_syms) return NULL;

    jb2_bm **all_syms = (jb2_bm **)jb2_calloc(m, (size_t)(total_syms > 0 ? total_syms : 1), sizeof(jb2_bm *));
    if (!all_syms) return NULL;
    int idx = 0;
    for (int i = 0; i < nrefs; i++) {
        jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
        if (!se || se->res_kind != JB2_RES_SYMDICT || !se->res) continue;
        const jb2_symdict *sd = (const jb2_symdict *)se->res;
        for (int j = 0; j < sd->nsyms; j++) all_syms[idx++] = sd->syms[j];
    }

    uint8_t *gb_stats = (uint8_t *)jb2_calloc(m, 65536, 1);
    uint8_t *gr_stats = (uint8_t *)jb2_calloc(m, 8192, 1);
    if (!gb_stats || !gr_stats) {
        jb2_free(m, gb_stats, 65536);
        jb2_free(m, gr_stats, 8192);
        jb2_free(m, all_syms, (size_t)(total_syms > 0 ? total_syms : 1) * sizeof(jb2_bm *));
        return NULL;
    }
    if (ctx_used && last_sd) {
        if (last_sd->gb_stats) memcpy(gb_stats, last_sd->gb_stats, 65536);
        if (last_sd->gr_stats) memcpy(gr_stats, last_sd->gr_stats, 8192);
    }

    jb2_huff *owned_h[6] = {NULL};
    int n_owned_h = 0;
    const jb2_huff *h_dh = NULL, *h_dw = NULL, *h_bmsize = NULL, *h_agginst = NULL;
    const jb2_huff *h_b1 = NULL;
    int cidx = 0;
    if (sdhuff) {
        if (huff_dh_sel == 0) h_dh = owned_h[n_owned_h++] = jb2_huff_std(m, 4);
        else if (huff_dh_sel == 1) h_dh = owned_h[n_owned_h++] = jb2_huff_std(m, 5);
        else if (huff_dh_sel == 3 && cidx < n_custom) h_dh = custom_tabs[cidx++];
        if (huff_dw_sel == 0) h_dw = owned_h[n_owned_h++] = jb2_huff_std(m, 2);
        else if (huff_dw_sel == 1) h_dw = owned_h[n_owned_h++] = jb2_huff_std(m, 3);
        else if (huff_dw_sel == 3 && cidx < n_custom) h_dw = custom_tabs[cidx++];
        if (huff_bmsize_sel == 0) h_bmsize = owned_h[n_owned_h++] = jb2_huff_std(m, 1);
        else if (cidx < n_custom) h_bmsize = custom_tabs[cidx++];
        if (huff_agginst_sel == 0) h_agginst = owned_h[n_owned_h++] = jb2_huff_std(m, 1);
        else if (cidx < n_custom) h_agginst = custom_tabs[cidx++];
        h_b1 = owned_h[n_owned_h++] = jb2_huff_std(m, 1);
        if (!h_dh || !h_dw || !h_bmsize || !h_agginst || !h_b1) goto fail;
    }

    jb2_mq mq;
    jb2_bits bits;
    if (sdhuff) jb2_bits_init(&bits, data + pos, len - pos);
    else jb2_mq_init(&mq, data + pos, len - pos);

    jb2_int_ctx iadh, iadw, iaex, iaai, iadt, iafs, iads, iait, iari, iardw, iardh, iardx, iardy;
    memset(&iadh, 0, sizeof(iadh)); memset(&iadw, 0, sizeof(iadw));
    memset(&iaex, 0, sizeof(iaex)); memset(&iaai, 0, sizeof(iaai));
    memset(&iadt, 0, sizeof(iadt)); memset(&iafs, 0, sizeof(iafs));
    memset(&iads, 0, sizeof(iads)); memset(&iait, 0, sizeof(iait));
    memset(&iari, 0, sizeof(iari)); memset(&iardw, 0, sizeof(iardw));
    memset(&iardh, 0, sizeof(iardh)); memset(&iardx, 0, sizeof(iardx));
    memset(&iardy, 0, sizeof(iardy));

    int sym_code_len = 0;
    while ((1 << sym_code_len) < total_syms) sym_code_len++;
    if (sym_code_len == 0) sym_code_len = 1;
    uint8_t *iaid_cx = NULL;
    size_t iaid_sz = (size_t)1u << (sym_code_len + 1);
    if (!sdhuff && sdrefagg) {
        iaid_cx = (uint8_t *)jb2_calloc(m, iaid_sz, 1);
        if (!iaid_cx) goto fail;
    }

    int32_t hcheight = 0;
    uint32_t ns_decoded = 0;
    bool err = false;

    while (ns_decoded < num_new_syms) {
        int32_t dh = 0;
        if (sdhuff) {
            if (!jb2_huff_decode(&bits, h_dh, &dh, &err) || err) goto fail;
        } else {
            if (!jb2_arith_int(&mq, &iadh, &dh)) goto fail;
        }
        hcheight += dh;
        if (hcheight <= 0 || hcheight > BP_JBIG2_MAX_DIM) goto fail;

        int32_t symwidth = 0;
        int32_t totwidth = 0;
        uint32_t hcf_sym = ns_decoded;

        for (;;) {
            int32_t dw = 0;
            bool ok;
            if (sdhuff) {
                ok = jb2_huff_decode(&bits, h_dw, &dw, &err);
                if (err) goto fail;
            } else {
                ok = jb2_arith_int(&mq, &iadw, &dw);
            }
            if (!ok) break; /* OOB: end of height class */
            if (ns_decoded >= num_new_syms) goto fail;

            symwidth += dw;
            if (symwidth < 0 || symwidth > BP_JBIG2_MAX_DIM) goto fail;
            totwidth += symwidth;

            if (!sdhuff || sdrefagg) {
                jb2_bm *sbm = jb2_bm_new(m, symwidth, hcheight, 0);
                if (!sbm) goto fail;
                if (!sdrefagg) {
                    jb2_decode_generic(m, sbm, &mq, gb_stats, sdtemplate, false, sdat);
                } else {
                    int32_t refagg_ninst = 0;
                    if (sdhuff) {
                        if (!jb2_huff_decode(&bits, h_agginst, &refagg_ninst, &err) || err) {
                            jb2_bm_free(m, sbm); goto fail;
                        }
                    } else {
                        if (!jb2_arith_int(&mq, &iaai, &refagg_ninst)) {
                            jb2_bm_free(m, sbm); goto fail;
                        }
                    }
                    if (refagg_ninst <= 0) { jb2_bm_free(m, sbm); goto fail; }
                    if (refagg_ninst == 1) {
                        uint32_t id = 0;
                        int32_t rdx = 0, rdy = 0;
                        int cur_ns = n_in_syms + (int)ns_decoded;
                        if (sdhuff) {
                            int id_bits = 0;
                            while ((1 << id_bits) < total_syms) id_bits++;
                            if (id_bits > 0) id = jb2_bits_get(&bits, id_bits);
                            jb2_huff *h_b15 = jb2_huff_std(m, 15);
                            if (!h_b15) { jb2_bm_free(m, sbm); goto fail; }
                            bool ok1 = jb2_huff_decode(&bits, h_b15, &rdx, &err) && !err;
                            bool ok2 = ok1 && jb2_huff_decode(&bits, h_b15, &rdy, &err) && !err;
                            jb2_huff_free(m, h_b15);
                            int32_t bmsize = 0;
                            bool ok3 = ok2 && jb2_huff_decode(&bits, h_b1, &bmsize, &err) && !err && bmsize >= 0;
                            if (!ok3 || (int)id >= cur_ns || !all_syms[id]) { jb2_bm_free(m, sbm); goto fail; }
                            jb2_bits_align(&bits);
                            if (bits.pos + (size_t)bmsize > bits.len) { jb2_bm_free(m, sbm); goto fail; }
                            jb2_mq rmq;
                            jb2_mq_init(&rmq, bits.data + bits.pos, (size_t)bmsize);
                            jb2_decode_refinement(sbm, all_syms[id], rdx, rdy,
                                                  &rmq, gr_stats, sdrtemplate, false, sdrat);
                            bits.pos += (size_t)bmsize;
                        } else {
                            id = jb2_arith_iaid(&mq, iaid_cx, sym_code_len);
                            if (!jb2_arith_int(&mq, &iardx, &rdx) ||
                                !jb2_arith_int(&mq, &iardy, &rdy) ||
                                (int)id >= cur_ns || !all_syms[id]) {
                                jb2_bm_free(m, sbm); goto fail;
                            }
                            jb2_decode_refinement(sbm, all_syms[id], rdx, rdy,
                                                  &mq, gr_stats, sdrtemplate, false, sdrat);
                        }
                    } else {
                        /* Multi-symbol aggregate: decode embedded text region (ISO 14492 6.5.8.2.2) */
                        int cur_ns = n_in_syms + (int)ns_decoded;
                        jb2_text_params tp;
                        memset(&tp, 0, sizeof(tp));
                        tp.huff = sdhuff;
                        tp.refine = true;
                        tp.log_strips = 0;
                        tp.ref_corner = 1; /* TOPLEFT */
                        tp.transposed = false;
                        tp.combop = 0; /* OR */
                        tp.def_pixel = 0;
                        tp.ds_offset = 0;
                        tp.rtemplate = sdrtemplate;
                        memcpy(tp.rat, sdrat, 4);
                        tp.num_instances = (uint32_t)refagg_ninst;
                        tp.consume_strip_oob = true;

                        jb2_huff *th_fs = NULL, *th_ds = NULL, *th_dt = NULL, *th_r = NULL, *th_sym = NULL;
                        bool tok = false;
                        if (sdhuff) {
                            th_fs = jb2_huff_std(m, 6);
                            th_ds = jb2_huff_std(m, 8);
                            th_dt = jb2_huff_std(m, 11);
                            th_r  = jb2_huff_std(m, 15);
                            /* Fixed-length SBSYMCODES of ceil(log2(total_syms)) bits (6.5.8.2.2.1) */
                            int id_bits = 0;
                            while ((1 << id_bits) < total_syms) id_bits++;
                            if (id_bits == 0) id_bits = 1;
                            th_sym = (jb2_huff *)jb2_calloc(m, 1, sizeof(jb2_huff));
                            if (th_sym) {
                                th_sym->lines = (jb2_huff_line *)jb2_calloc(m, (size_t)total_syms, sizeof(jb2_huff_line));
                                if (th_sym->lines) {
                                    th_sym->nlines = total_syms;
                                    for (int si = 0; si < total_syms; si++) {
                                        th_sym->lines[si].range_low = si;
                                        th_sym->lines[si].pref_len = (uint8_t)id_bits;
                                    }
                                    jb2_huff_assign_codes(m, th_sym);
                                }
                            }
                            tp.h_fs = th_fs; tp.h_ds = th_ds; tp.h_dt = th_dt;
                            tp.h_rdw = th_r; tp.h_rdh = th_r; tp.h_rdx = th_r; tp.h_rdy = th_r;
                            tp.h_rsize = h_b1;
                            if (th_fs && th_ds && th_dt && th_r && th_sym && th_sym->lines) {
                                tok = jb2_decode_text_body(m, sbm, &tp, all_syms, cur_ns,
                                                           NULL, &bits, th_sym, gr_stats,
                                                           NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0);
                            }
                            jb2_huff_free(m, th_fs); jb2_huff_free(m, th_ds);
                            jb2_huff_free(m, th_dt); jb2_huff_free(m, th_r);
                            jb2_huff_free(m, th_sym);
                        } else {
                            tok = jb2_decode_text_body(m, sbm, &tp, all_syms, cur_ns,
                                                       &mq, NULL, NULL, gr_stats,
                                                       &iadt, &iafs, &iads, &iait, &iari,
                                                       &iardw, &iardh, &iardx, &iardy,
                                                       iaid_cx, sym_code_len);
                        }
                        if (!tok) { jb2_bm_free(m, sbm); goto fail; }
                    }
                }
                all_syms[n_in_syms + (int)ns_decoded] = sbm;
            } else {
                /* sdhuff && !sdrefagg: remember width, slice from collective bitmap after loop */
                jb2_bm *sbm = jb2_bm_new(m, symwidth, hcheight, 0);
                if (!sbm) goto fail;
                all_syms[n_in_syms + (int)ns_decoded] = sbm;
            }
            ns_decoded++;
        }

        if (sdhuff && !sdrefagg) {
            int32_t bmsize = 0;
            if (!jb2_huff_decode(&bits, h_bmsize, &bmsize, &err) || err || bmsize < 0) goto fail;
            jb2_bits_align(&bits);
            jb2_bm *coll = jb2_bm_new(m, totwidth, hcheight, 0);
            if (!coll) goto fail;
            if (bmsize == 0) {
                /* Uncompressed collective bitmap */
                size_t need = coll->stride * (size_t)hcheight;
                if (bits.pos + need > bits.len) { jb2_bm_free(m, coll); goto fail; }
                if (need > 0) memcpy(coll->data, bits.data + bits.pos, need);
                bits.pos += need;
            } else {
                if (bits.pos + (size_t)bmsize > bits.len) { jb2_bm_free(m, coll); goto fail; }
                if (!jb2_decode_mmr(coll, bits.data + bits.pos, (size_t)bmsize, NULL)) {
                    jb2_bm_free(m, coll); goto fail;
                }
                bits.pos += (size_t)bmsize;
            }
            int xoff = 0;
            for (uint32_t k = hcf_sym; k < ns_decoded; k++) {
                jb2_bm *sbm = all_syms[n_in_syms + (int)k];
                for (int sy = 0; sy < hcheight; sy++) {
                    for (int sx = 0; sx < sbm->w; sx++) {
                        if (jb2_get(coll, xoff + sx, sy)) jb2_set(sbm, sx, sy, 1);
                    }
                }
                xoff += sbm->w;
            }
            jb2_bm_free(m, coll);
        }
    }

    /* Export flags (Section 6.5.10) */
    uint8_t *ex_flags = (uint8_t *)jb2_calloc(m, (size_t)(total_syms > 0 ? total_syms : 1), 1);
    if (!ex_flags) goto fail;
    int ex_i = 0;
    uint8_t ex_cur = 0;
    while (ex_i < total_syms) {
        int32_t run = 0;
        if (sdhuff) {
            if (!jb2_huff_decode(&bits, h_b1, &run, &err) || err || run < 0) {
                jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1)); goto fail;
            }
        } else {
            if (!jb2_arith_int(&mq, &iaex, &run) || run < 0) {
                jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1)); goto fail;
            }
        }
        if (run > total_syms - ex_i) {
            jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1)); goto fail;
        }
        for (int k = 0; k < run; k++) ex_flags[ex_i++] = ex_cur;
        ex_cur ^= 1;
    }

    jb2_symdict *out = (jb2_symdict *)jb2_calloc(m, 1, sizeof(jb2_symdict));
    if (!out) { jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1)); goto fail; }
    out->nsyms = (int)num_ex_syms;
    if (num_ex_syms > 0) {
        out->syms = (jb2_bm **)jb2_calloc(m, (size_t)num_ex_syms, sizeof(jb2_bm *));
        if (!out->syms) {
            jb2_free(m, out, sizeof(jb2_symdict));
            jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1));
            goto fail;
        }
    }
    int oi = 0;
    for (int i = 0; i < total_syms; i++) {
        if (ex_flags[i]) {
            if (oi >= (int)num_ex_syms) break;
            if (i < n_in_syms) {
                /* Clone input symbol so each symdict owns its bitmaps cleanly */
                const jb2_bm *src = all_syms[i];
                jb2_bm *cp = jb2_bm_new(m, src->w, src->h, 0);
                if (!cp) {
                    jb2_symdict_free(m, out);
                    jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1));
                    goto fail;
                }
                if (src->data && cp->data) memcpy(cp->data, src->data, src->stride * (size_t)src->h);
                out->syms[oi++] = cp;
            } else {
                out->syms[oi++] = all_syms[i];
                all_syms[i] = NULL; /* transferred ownership */
            }
        }
    }
    jb2_free(m, ex_flags, (size_t)(total_syms > 0 ? total_syms : 1));
    /* Free any unexported new symbols */
    for (int i = n_in_syms; i < total_syms; i++) {
        if (all_syms[i]) jb2_bm_free(m, all_syms[i]);
    }
    jb2_free(m, all_syms, (size_t)(total_syms > 0 ? total_syms : 1) * sizeof(jb2_bm *));
    if (iaid_cx) jb2_free(m, iaid_cx, iaid_sz);
    for (int i = 0; i < n_owned_h; i++) jb2_huff_free(m, owned_h[i]);
    if (ctx_retained) {
        out->gb_stats = gb_stats;
        out->gr_stats = gr_stats;
    } else {
        jb2_free(m, gb_stats, 65536);
        jb2_free(m, gr_stats, 8192);
    }
    return out;

fail:
    for (int i = n_in_syms; i < total_syms; i++) {
        if (all_syms[i]) jb2_bm_free(m, all_syms[i]);
    }
    jb2_free(m, all_syms, (size_t)(total_syms > 0 ? total_syms : 1) * sizeof(jb2_bm *));
    if (iaid_cx) jb2_free(m, iaid_cx, iaid_sz);
    for (int i = 0; i < n_owned_h; i++) jb2_huff_free(m, owned_h[i]);
    jb2_free(m, gb_stats, 65536);
    jb2_free(m, gr_stats, 8192);
    return NULL;
}

/* ==================== Pattern Dictionary (Type 16) & Halftone (20/22/23) ==================== */

static jb2_patdict *jb2_decode_patdict(jb2_doc *doc, const uint8_t *data, size_t len) {
    jb2_mem *m = &doc->mem;
    if (len < 7) return NULL;
    uint8_t flags = data[0];
    bool hdmmr = (flags & 1u) != 0;
    int hdtmpl = (flags >> 1) & 3;
    int hdpw = data[1];
    int hdph = data[2];
    uint32_t graymax = rd_u32(data + 3);
    if (hdpw <= 0 || hdph <= 0 || graymax > 65535u) return NULL;
    int npats = (int)graymax + 1;
    int cw = npats * hdpw;
    if (cw > BP_JBIG2_MAX_DIM) return NULL;

    jb2_bm *coll = jb2_bm_new(m, cw, hdph, 0);
    if (!coll) return NULL;
    if (hdmmr) {
        if (!jb2_decode_mmr(coll, data + 7, len - 7, NULL)) { jb2_bm_free(m, coll); return NULL; }
    } else {
        uint8_t *gb_stats = (uint8_t *)jb2_calloc(m, 65536, 1);
        if (!gb_stats) { jb2_bm_free(m, coll); return NULL; }
        int8_t at[8] = {(int8_t)(-hdpw), 0, -3, -1, 2, -2, -2, -2};
        jb2_mq mq;
        jb2_mq_init(&mq, data + 7, len - 7);
        jb2_decode_generic(m, coll, &mq, gb_stats, hdtmpl, false, at);
        jb2_free(m, gb_stats, 65536);
    }

    jb2_patdict *pd = (jb2_patdict *)jb2_calloc(m, 1, sizeof(jb2_patdict));
    if (!pd) { jb2_bm_free(m, coll); return NULL; }
    pd->pats = (jb2_bm **)jb2_calloc(m, (size_t)npats, sizeof(jb2_bm *));
    if (!pd->pats) { jb2_free(m, pd, sizeof(jb2_patdict)); jb2_bm_free(m, coll); return NULL; }
    pd->npats = npats;
    for (int i = 0; i < npats; i++) {
        pd->pats[i] = jb2_bm_new(m, hdpw, hdph, 0);
        if (!pd->pats[i]) { jb2_patdict_free(m, pd); jb2_bm_free(m, coll); return NULL; }
        for (int y = 0; y < hdph; y++) {
            for (int x = 0; x < hdpw; x++) {
                if (jb2_get(coll, i * hdpw + x, y)) jb2_set(pd->pats[i], x, y, 1);
            }
        }
    }
    jb2_bm_free(m, coll);
    return pd;
}

static jb2_bm *jb2_decode_halftone(jb2_doc *doc, const uint8_t *data, size_t len,
                                   int rw, int rh, const uint32_t *refs, int nrefs) {
    jb2_mem *m = &doc->mem;
    if (len < 21) return NULL;
    const jb2_patdict *pd = NULL;
    for (int i = 0; i < nrefs; i++) {
        jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
        if (se && se->res_kind == JB2_RES_PATDICT && se->res) { pd = (const jb2_patdict *)se->res; break; }
    }
    if (!pd || pd->npats <= 0) return NULL;

    uint8_t flags = data[0];
    bool hmmr = (flags & 1u) != 0;
    int htmpl = (flags >> 1) & 3;
    bool hskip_en = (flags & 8u) != 0;
    int hcombop = (flags >> 4) & 7;
    int hdefpx = (flags >> 7) & 1;

    uint32_t hgw = rd_u32(data + 1);
    uint32_t hgh = rd_u32(data + 5);
    int32_t hgx = rd_i32(data + 9);
    int32_t hgy = rd_i32(data + 13);
    uint16_t hrx = rd_u16(data + 17);
    uint16_t hry = rd_u16(data + 19);
    if (hgw == 0 || hgh == 0 || hgw > BP_JBIG2_MAX_DIM || hgh > BP_JBIG2_MAX_DIM) return NULL;
    if ((uint64_t)hgw * (uint64_t)hgh > BP_JBIG2_MAX_PIXELS) return NULL;

    int bpp = 0;
    while ((1 << bpp) < pd->npats) bpp++;
    if (bpp == 0) bpp = 1;

    int pw = pd->pats[0]->w, ph = pd->pats[0]->h;

    /* Optional skip bitmap (Section 6.6.5.1) */
    jb2_bm *skip = NULL;
    if (hskip_en) {
        skip = jb2_bm_new(m, (int)hgw, (int)hgh, 0);
        if (!skip) return NULL;
        for (int mg = 0; mg < (int)hgh; mg++) {
            for (int ng = 0; ng < (int)hgw; ng++) {
                int64_t x = ((int64_t)hgx + (int64_t)mg * hry + (int64_t)ng * hrx) >> 8;
                int64_t y = ((int64_t)hgy + (int64_t)mg * hrx - (int64_t)ng * hry) >> 8;
                if (x + pw <= 0 || x >= rw || y + ph <= 0 || y >= rh) {
                    jb2_set(skip, ng, mg, 1);
                }
            }
        }
    }

    uint32_t *gvals = (uint32_t *)jb2_calloc(m, (size_t)hgw * (size_t)hgh, sizeof(uint32_t));
    if (!gvals) { jb2_bm_free(m, skip); return NULL; }

    jb2_bm *plane = jb2_bm_new(m, (int)hgw, (int)hgh, 0);
    jb2_bm *prev_plane = jb2_bm_new(m, (int)hgw, (int)hgh, 0);
    if (!plane || !prev_plane) {
        jb2_bm_free(m, plane); jb2_bm_free(m, prev_plane);
        jb2_free(m, gvals, (size_t)hgw * (size_t)hgh * sizeof(uint32_t));
        jb2_bm_free(m, skip);
        return NULL;
    }

    if (hmmr) {
        size_t off = 21;
        for (int j = bpp - 1; j >= 0; j--) {
            size_t used = 0;
            if (!jb2_decode_mmr(plane, data + off, len - off, &used)) {
                jb2_bm_free(m, plane); jb2_bm_free(m, prev_plane);
                jb2_free(m, gvals, (size_t)hgw * (size_t)hgh * sizeof(uint32_t));
                jb2_bm_free(m, skip);
                return NULL;
            }
            off += used;
            for (int y = 0; y < (int)hgh; y++) {
                for (int x = 0; x < (int)hgw; x++) {
                    int bit = jb2_get(plane, x, y);
                    if (j < bpp - 1) bit ^= jb2_get(prev_plane, x, y);
                    jb2_set(prev_plane, x, y, bit);
                    if (bit) gvals[(size_t)y * hgw + (size_t)x] |= (1u << j);
                }
            }
        }
    } else {
        uint8_t *gb_stats = (uint8_t *)jb2_calloc(m, 65536, 1);
        if (!gb_stats) {
            jb2_bm_free(m, plane); jb2_bm_free(m, prev_plane);
            jb2_free(m, gvals, (size_t)hgw * (size_t)hgh * sizeof(uint32_t));
            jb2_bm_free(m, skip);
            return NULL;
        }
        int8_t at[8] = {
            (int8_t)(htmpl <= 1 ? 3 : 2), -1,
            -3, -1, 2, -2, -2, -2
        };
        jb2_mq mq;
        jb2_mq_init(&mq, data + 21, len - 21);
        for (int j = bpp - 1; j >= 0; j--) {
            memset(plane->data, 0, plane->stride * (size_t)plane->h);
            /* Decode bitplane with optional skip */
            for (int y = 0; y < (int)hgh; y++) {
                for (int x = 0; x < (int)hgw; x++) {
                    if (skip && jb2_get(skip, x, y)) continue;
                    uint32_t cx = 0;
                    if (htmpl == 0) {
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 2) << 15;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 2) << 14;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 2) << 13;
                        cx |= (uint32_t)jb2_get(plane, x + at[4], y + at[5]) << 12;
                        cx |= (uint32_t)jb2_get(plane, x + at[6], y + at[7]) << 11;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y - 1) << 10;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 1) << 9;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 1) << 8;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 1) << 7;
                        cx |= (uint32_t)jb2_get(plane, x + 2, y - 1) << 6;
                        cx |= (uint32_t)jb2_get(plane, x + at[2], y + at[3]) << 5;
                        cx |= (uint32_t)jb2_get(plane, x + at[0], y + at[1]) << 4;
                        cx |= (uint32_t)jb2_get(plane, x - 4, y) << 3;
                        cx |= (uint32_t)jb2_get(plane, x - 3, y) << 2;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y) << 1;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y);
                    } else if (htmpl == 1) {
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 2) << 12;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 2) << 11;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 2) << 10;
                        cx |= (uint32_t)jb2_get(plane, x + 2, y - 2) << 9;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y - 1) << 8;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 1) << 7;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 1) << 6;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 1) << 5;
                        cx |= (uint32_t)jb2_get(plane, x + 2, y - 1) << 4;
                        cx |= (uint32_t)jb2_get(plane, x + at[0], y + at[1]) << 3;
                        cx |= (uint32_t)jb2_get(plane, x - 3, y) << 2;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y) << 1;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y);
                    } else if (htmpl == 2) {
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 2) << 9;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 2) << 8;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 2) << 7;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y - 1) << 6;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 1) << 5;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 1) << 4;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 1) << 3;
                        cx |= (uint32_t)jb2_get(plane, x + at[0], y + at[1]) << 2;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y) << 1;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y);
                    } else {
                        cx |= (uint32_t)jb2_get(plane, x - 3, y - 1) << 9;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y - 1) << 8;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y - 1) << 7;
                        cx |= (uint32_t)jb2_get(plane, x,     y - 1) << 6;
                        cx |= (uint32_t)jb2_get(plane, x + 1, y - 1) << 5;
                        cx |= (uint32_t)jb2_get(plane, x + at[0], y + at[1]) << 4;
                        cx |= (uint32_t)jb2_get(plane, x - 4, y) << 3;
                        cx |= (uint32_t)jb2_get(plane, x - 3, y) << 2;
                        cx |= (uint32_t)jb2_get(plane, x - 2, y) << 1;
                        cx |= (uint32_t)jb2_get(plane, x - 1, y);
                    }
                    int d = jb2_mq_decode(&mq, &gb_stats[cx]);
                    if (d) jb2_set(plane, x, y, 1);
                }
            }
            for (int y = 0; y < (int)hgh; y++) {
                for (int x = 0; x < (int)hgw; x++) {
                    int bit = jb2_get(plane, x, y);
                    if (j < bpp - 1) bit ^= jb2_get(prev_plane, x, y);
                    jb2_set(prev_plane, x, y, bit);
                    if (bit) gvals[(size_t)y * hgw + (size_t)x] |= (1u << j);
                }
            }
        }
        jb2_free(m, gb_stats, 65536);
    }

    jb2_bm *out = jb2_bm_new(m, rw, rh, hdefpx);
    if (out) {
        for (int mg = 0; mg < (int)hgh; mg++) {
            for (int ng = 0; ng < (int)hgw; ng++) {
                if (skip && jb2_get(skip, ng, mg)) continue;
                uint32_t gi = gvals[(size_t)mg * hgw + (size_t)ng];
                if ((int)gi >= pd->npats) gi = (uint32_t)(pd->npats - 1);
                int x = (int)(((int64_t)hgx + (int64_t)mg * hry + (int64_t)ng * hrx) >> 8);
                int y = (int)(((int64_t)hgy + (int64_t)mg * hrx - (int64_t)ng * hry) >> 8);
                jb2_compose(out, pd->pats[gi], x, y, hcombop);
            }
        }
    }

    jb2_bm_free(m, plane);
    jb2_bm_free(m, prev_plane);
    jb2_free(m, gvals, (size_t)hgw * (size_t)hgh * sizeof(uint32_t));
    jb2_bm_free(m, skip);
    return out;
}

/* ==================== Segment Dispatcher ==================== */

static bool jb2_commit_region(jb2_doc *doc, uint32_t seg_num, uint8_t seg_type,
                              jb2_bm *rbm, int rx, int ry, int combop, bool is_intermediate) {
    if (is_intermediate) {
        if (!jb2_add_seg(doc, seg_num, seg_type, JB2_RES_BITMAP, rbm)) {
            jb2_bm_free(&doc->mem, rbm);
            return false;
        }
        return true;
    }
    if (!doc->have_page_info || !doc->page_bm) {
        jb2_bm_free(&doc->mem, rbm);
        return false;
    }
    if (doc->unknown_h && ry + rbm->h > doc->page_bm->h) {
        if (!jb2_bm_grow_h(&doc->mem, doc->page_bm, ry + rbm->h, doc->def_pixel)) {
            jb2_bm_free(&doc->mem, rbm);
            return false;
        }
    }
    jb2_compose(doc->page_bm, rbm, rx, ry, combop);
    jb2_bm_free(&doc->mem, rbm);
    return true;
}

static bool jb2_exec_segment(jb2_doc *doc, uint32_t seg_num, uint8_t seg_type,
                             const uint32_t *refs, int nrefs,
                             const uint8_t *body, size_t body_len) {
    jb2_mem *m = &doc->mem;
    switch (seg_type) {
    case 0: { /* Symbol Dictionary */
        jb2_symdict *sd = jb2_decode_symdict(doc, body, body_len, refs, nrefs);
        if (!sd) return false;
        if (!jb2_add_seg(doc, seg_num, seg_type, JB2_RES_SYMDICT, sd)) {
            jb2_symdict_free(m, sd);
            return false;
        }
        return true;
    }
    case 4: case 6: case 7: { /* Text Region (4=intermediate, 6=immediate, 7=immediate lossless) */
        if (body_len < 19) return false;
        int rw = (int)rd_u32(body + 0);
        int rh = (int)rd_u32(body + 4);
        int rx = (int)rd_i32(body + 8);
        int ry = (int)rd_i32(body + 12);
        uint8_t rflags = body[16];
        int ext_combop = rflags & 7;
        uint16_t tflags = rd_u16(body + 17);
        size_t pos = 19;

        jb2_text_params tp;
        memset(&tp, 0, sizeof(tp));
        tp.huff = (tflags & 1u) != 0;
        tp.refine = (tflags & 2u) != 0;
        tp.log_strips = (tflags >> 2) & 3;
        tp.ref_corner = (tflags >> 4) & 3;
        tp.transposed = (tflags & 0x0040u) != 0;
        tp.combop = (tflags >> 7) & 3;
        tp.def_pixel = (tflags >> 9) & 1;
        int ds_raw = (tflags >> 10) & 0x1F;
        tp.ds_offset = (ds_raw & 0x10) ? (ds_raw - 32) : ds_raw;
        tp.rtemplate = (tflags >> 15) & 1;

        uint16_t hflags = 0;
        if (tp.huff) {
            if (pos + 2 > body_len) return false;
            hflags = rd_u16(body + pos); pos += 2;
        }
        if (tp.refine && tp.rtemplate == 0) {
            if (pos + 4 > body_len) return false;
            for (int i = 0; i < 4; i++) tp.rat[i] = (int8_t)body[pos++];
        }
        if (pos + 4 > body_len) return false;
        tp.num_instances = rd_u32(body + pos); pos += 4;
        if (tp.num_instances > 2000000u) return false;

        /* Gather symbols & custom Huffman tables */
        int nsyms = 0;
        const jb2_huff *custom_tabs[16];
        int n_custom = 0;
        for (int i = 0; i < nrefs; i++) {
            jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
            if (!se || !se->res) continue;
            if (se->res_kind == JB2_RES_SYMDICT) nsyms += ((const jb2_symdict *)se->res)->nsyms;
            else if (se->res_kind == JB2_RES_HUFF && n_custom < 16) custom_tabs[n_custom++] = (const jb2_huff *)se->res;
        }
        if (nsyms <= 0 && tp.num_instances > 0) return false;
        jb2_bm **syms = NULL;
        if (nsyms > 0) {
            syms = (jb2_bm **)jb2_calloc(m, (size_t)nsyms, sizeof(jb2_bm *));
            if (!syms) return false;
            int idx = 0;
            for (int i = 0; i < nrefs; i++) {
                jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
                if (!se || se->res_kind != JB2_RES_SYMDICT || !se->res) continue;
                const jb2_symdict *sd = (const jb2_symdict *)se->res;
                for (int j = 0; j < sd->nsyms; j++) syms[idx++] = sd->syms[j];
            }
        }

        jb2_bm *rbm = jb2_bm_new(m, rw, rh, tp.def_pixel);
        if (!rbm) {
            if (syms) jb2_free(m, syms, (size_t)nsyms * sizeof(jb2_bm *));
            return false;
        }

        uint8_t *gr_stats = tp.refine ? (uint8_t *)jb2_calloc(m, 8192, 1) : NULL;
        if (tp.refine && !gr_stats) {
            jb2_bm_free(m, rbm);
            if (syms) jb2_free(m, syms, (size_t)nsyms * sizeof(jb2_bm *));
            return false;
        }

        bool ok = false;
        if (tp.huff) {
            jb2_huff *owned[8] = {NULL};
            int no = 0, ci = 0;
            int sel_fs = hflags & 3;
            int sel_ds = (hflags >> 2) & 3;
            int sel_dt = (hflags >> 4) & 3;
            int sel_rdw = (hflags >> 6) & 3;
            int sel_rdh = (hflags >> 8) & 3;
            int sel_rdx = (hflags >> 10) & 3;
            int sel_rdy = (hflags >> 12) & 3;
            int sel_rsize = (hflags >> 14) & 1;

            if (sel_fs == 0) tp.h_fs = owned[no++] = jb2_huff_std(m, 6);
            else if (sel_fs == 1) tp.h_fs = owned[no++] = jb2_huff_std(m, 7);
            else if (sel_fs == 3 && ci < n_custom) tp.h_fs = custom_tabs[ci++];

            if (sel_ds == 0) tp.h_ds = owned[no++] = jb2_huff_std(m, 8);
            else if (sel_ds == 1) tp.h_ds = owned[no++] = jb2_huff_std(m, 9);
            else if (sel_ds == 2) tp.h_ds = owned[no++] = jb2_huff_std(m, 10);
            else if (sel_ds == 3 && ci < n_custom) tp.h_ds = custom_tabs[ci++];

            if (sel_dt == 0) tp.h_dt = owned[no++] = jb2_huff_std(m, 11);
            else if (sel_dt == 1) tp.h_dt = owned[no++] = jb2_huff_std(m, 12);
            else if (sel_dt == 2) tp.h_dt = owned[no++] = jb2_huff_std(m, 13);
            else if (sel_dt == 3 && ci < n_custom) tp.h_dt = custom_tabs[ci++];

            if (tp.refine) {
                if (sel_rdw == 0) tp.h_rdw = owned[no++] = jb2_huff_std(m, 14);
                else if (sel_rdw == 1) tp.h_rdw = owned[no++] = jb2_huff_std(m, 15);
                else if (sel_rdw == 3 && ci < n_custom) tp.h_rdw = custom_tabs[ci++];

                if (sel_rdh == 0) tp.h_rdh = owned[no++] = jb2_huff_std(m, 14);
                else if (sel_rdh == 1) tp.h_rdh = owned[no++] = jb2_huff_std(m, 15);
                else if (sel_rdh == 3 && ci < n_custom) tp.h_rdh = custom_tabs[ci++];

                if (sel_rdx == 0) tp.h_rdx = owned[no++] = jb2_huff_std(m, 14);
                else if (sel_rdx == 1) tp.h_rdx = owned[no++] = jb2_huff_std(m, 15);
                else if (sel_rdx == 3 && ci < n_custom) tp.h_rdx = custom_tabs[ci++];

                if (sel_rdy == 0) tp.h_rdy = owned[no++] = jb2_huff_std(m, 14);
                else if (sel_rdy == 1) tp.h_rdy = owned[no++] = jb2_huff_std(m, 15);
                else if (sel_rdy == 3 && ci < n_custom) tp.h_rdy = custom_tabs[ci++];

                if (sel_rsize == 0) tp.h_rsize = owned[no++] = jb2_huff_std(m, 1);
                else if (ci < n_custom) tp.h_rsize = custom_tabs[ci++];
            }

            jb2_bits bits;
            jb2_bits_init(&bits, body + pos, body_len - pos);
            jb2_huff *sym_h = jb2_decode_symid_huff(m, &bits, nsyms);
            if (sym_h && tp.h_fs && tp.h_ds && tp.h_dt &&
                (!tp.refine || (tp.h_rdw && tp.h_rdh && tp.h_rdx && tp.h_rdy && tp.h_rsize))) {
                ok = jb2_decode_text_body(m, rbm, &tp, syms, nsyms, NULL, &bits, sym_h, gr_stats,
                                          NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0);
            }
            jb2_huff_free(m, sym_h);
            for (int i = 0; i < no; i++) jb2_huff_free(m, owned[i]);
        } else {
            jb2_mq mq;
            jb2_mq_init(&mq, body + pos, body_len - pos);
            jb2_int_ctx iadt, iafs, iads, iait, iari, iardw, iardh, iardx, iardy;
            memset(&iadt, 0, sizeof(iadt)); memset(&iafs, 0, sizeof(iafs));
            memset(&iads, 0, sizeof(iads)); memset(&iait, 0, sizeof(iait));
            memset(&iari, 0, sizeof(iari)); memset(&iardw, 0, sizeof(iardw));
            memset(&iardh, 0, sizeof(iardh)); memset(&iardx, 0, sizeof(iardx));
            memset(&iardy, 0, sizeof(iardy));
            int iaid_len = 0;
            while ((1 << iaid_len) < nsyms) iaid_len++;
            size_t iaid_sz = (size_t)1u << (iaid_len + 1);
            uint8_t *iaid_cx = (uint8_t *)jb2_calloc(m, iaid_sz, 1);
            if (iaid_cx) {
                ok = jb2_decode_text_body(m, rbm, &tp, syms, nsyms, &mq, NULL, NULL, gr_stats,
                                          &iadt, &iafs, &iads, &iait, &iari,
                                          &iardw, &iardh, &iardx, &iardy, iaid_cx, iaid_len);
                jb2_free(m, iaid_cx, iaid_sz);
            }
        }
        if (gr_stats) jb2_free(m, gr_stats, 8192);
        if (syms) jb2_free(m, syms, (size_t)nsyms * sizeof(jb2_bm *));
        if (!ok) { jb2_bm_free(m, rbm); return false; }
        return jb2_commit_region(doc, seg_num, seg_type, rbm, rx, ry, ext_combop, seg_type == 4);
    }
    case 16: { /* Pattern Dictionary */
        jb2_patdict *pd = jb2_decode_patdict(doc, body, body_len);
        if (!pd) return false;
        if (!jb2_add_seg(doc, seg_num, seg_type, JB2_RES_PATDICT, pd)) {
            jb2_patdict_free(m, pd);
            return false;
        }
        return true;
    }
    case 20: case 22: case 23: { /* Halftone Region */
        if (body_len < 17) return false;
        int rw = (int)rd_u32(body + 0);
        int rh = (int)rd_u32(body + 4);
        int rx = (int)rd_i32(body + 8);
        int ry = (int)rd_i32(body + 12);
        int ext_combop = body[16] & 7;
        jb2_bm *rbm = jb2_decode_halftone(doc, body + 17, body_len - 17, rw, rh, refs, nrefs);
        if (!rbm) return false;
        return jb2_commit_region(doc, seg_num, seg_type, rbm, rx, ry, ext_combop, seg_type == 20);
    }
    case 36: case 38: case 39: { /* Generic Region */
        if (body_len < 18) return false;
        int rw = (int)rd_u32(body + 0);
        int rh = (int)rd_u32(body + 4);
        int rx = (int)rd_i32(body + 8);
        int ry = (int)rd_i32(body + 12);
        int ext_combop = body[16] & 7;
        uint8_t gflags = body[17];
        bool mmr = (gflags & 1u) != 0;
        int tmpl = (gflags >> 1) & 3;
        bool tpgdon = (gflags & 8u) != 0;
        size_t pos = 18;
        int8_t at[8] = {0};
        if (!mmr) {
            int nat = (tmpl == 0) ? 8 : 2;
            if (pos + (size_t)nat > body_len) return false;
            for (int i = 0; i < nat; i++) at[i] = (int8_t)body[pos++];
        }
        jb2_bm *rbm = jb2_bm_new(m, rw, rh, 0);
        if (!rbm) return false;
        if (mmr) {
            if (!jb2_decode_mmr(rbm, body + pos, body_len - pos, NULL)) {
                jb2_bm_free(m, rbm);
                return false;
            }
        } else {
            uint8_t *gb_stats = (uint8_t *)jb2_calloc(m, 65536, 1);
            if (!gb_stats) { jb2_bm_free(m, rbm); return false; }
            jb2_mq mq;
            jb2_mq_init(&mq, body + pos, body_len - pos);
            jb2_decode_generic(m, rbm, &mq, gb_stats, tmpl, tpgdon, at);
            jb2_free(m, gb_stats, 65536);
        }
        return jb2_commit_region(doc, seg_num, seg_type, rbm, rx, ry, ext_combop, seg_type == 36);
    }
    case 40: case 42: case 43: { /* Generic Refinement Region */
        if (body_len < 18) return false;
        int rw = (int)rd_u32(body + 0);
        int rh = (int)rd_u32(body + 4);
        int rx = (int)rd_i32(body + 8);
        int ry = (int)rd_i32(body + 12);
        int ext_combop = body[16] & 7;
        uint8_t gflags = body[17];
        int tmpl = gflags & 1;
        bool tpgron = (gflags & 2u) != 0;
        size_t pos = 18;
        int8_t at[4] = {0};
        if (tmpl == 0) {
            if (pos + 4 > body_len) return false;
            for (int i = 0; i < 4; i++) at[i] = (int8_t)body[pos++];
        }
        const jb2_bm *ref_bm = NULL;
        int rdx = 0, rdy = 0;
        for (int i = 0; i < nrefs; i++) {
            jb2_seg_entry *se = jb2_find_seg(doc, refs[i]);
            if (se && se->res_kind == JB2_RES_BITMAP && se->res) {
                ref_bm = (const jb2_bm *)se->res;
                break;
            }
        }
        if (!ref_bm) {
            /* No referred-to intermediate region: refine page buffer at (rx, ry) */
            if (!doc->have_page_info || !doc->page_bm) return false;
            ref_bm = doc->page_bm;
            rdx = -rx;
            rdy = -ry;
        }
        jb2_bm *rbm = jb2_bm_new(m, rw, rh, 0);
        if (!rbm) return false;
        uint8_t *gr_stats = (uint8_t *)jb2_calloc(m, 8192, 1);
        if (!gr_stats) { jb2_bm_free(m, rbm); return false; }
        jb2_mq mq;
        jb2_mq_init(&mq, body + pos, body_len - pos);
        jb2_decode_refinement(rbm, ref_bm, rdx, rdy, &mq, gr_stats, tmpl, tpgron, at);
        jb2_free(m, gr_stats, 8192);
        return jb2_commit_region(doc, seg_num, seg_type, rbm, rx, ry, ext_combop, seg_type == 40);
    }
    case 48: { /* Page Information */
        if (body_len < 19) return false;
        uint32_t pw = rd_u32(body + 0);
        uint32_t ph = rd_u32(body + 4);
        uint8_t pflags = body[16];
        uint16_t striping = rd_u16(body + 17);
        if (pw == 0 || pw > BP_JBIG2_MAX_DIM) return false;
        doc->page_w = (int)pw;
        doc->def_pixel = (pflags >> 2) & 1;
        doc->def_combop = (pflags >> 3) & 3;
        doc->max_stripe = (striping & 0x8000u) ? (striping & 0x7FFFu) : 0;
        if (ph == 0xFFFFFFFFu) {
            doc->unknown_h = true;
            doc->page_h = doc->max_stripe > 0 ? doc->max_stripe : 1;
        } else {
            if (ph == 0 || ph > BP_JBIG2_MAX_DIM) return false;
            doc->unknown_h = false;
            doc->page_h = (int)ph;
        }
        jb2_bm_free(m, doc->page_bm);
        doc->page_bm = jb2_bm_new(m, doc->page_w, doc->page_h, doc->def_pixel);
        if (!doc->page_bm) return false;
        doc->have_page_info = true;
        return true;
    }
    case 49: { /* End of Page */
        doc->page_complete = true;
        return true;
    }
    case 50: { /* End of Stripe */
        if (body_len < 4) return false;
        uint32_t end_row = rd_u32(body + 0);
        if (doc->have_page_info && doc->unknown_h && doc->page_bm) {
            int nh = (int)end_row + 1;
            if (nh > doc->page_bm->h) {
                if (!jb2_bm_grow_h(m, doc->page_bm, nh, doc->def_pixel)) return false;
            }
        }
        return true;
    }
    case 51: { /* End of File */
        return true;
    }
    case 53: { /* Tables (Custom Huffman Table) */
        jb2_huff *h = jb2_huff_parse_custom(m, body, body_len);
        if (!h) return false;
        if (!jb2_add_seg(doc, seg_num, seg_type, JB2_RES_HUFF, h)) {
            jb2_huff_free(m, h);
            return false;
        }
        return true;
    }
    default:
        /* Profiles (52), Extensions (62), etc. are safely skipped */
        return true;
    }
}

/* ==================== Stream Parser (Sequential & Random-Access) ==================== */

typedef struct {
    uint32_t num;
    uint8_t type;
    uint32_t data_len;
    uint32_t *refs;
    int nrefs;
} jb2_seg_hdr;

static bool jb2_parse_seg_header(jb2_mem *m, const uint8_t *data, size_t len,
                                 size_t *pos_io, jb2_seg_hdr *hdr) {
    size_t pos = *pos_io;
    if (pos + 6 > len) return false;
    hdr->num = rd_u32(data + pos); pos += 4;
    uint8_t flags = data[pos++];
    hdr->type = flags & 0x3Fu;
    bool page_assoc_4 = (flags & 0x40u) != 0;

    uint8_t b0 = data[pos++];
    uint32_t ref_count = b0 >> 5;
    if (ref_count == 7u) {
        /* Long form referred-to segment count */
        pos--;
        if (pos + 4 > len) return false;
        ref_count = rd_u32(data + pos) & 0x1FFFFFFFu;
        pos += 4;
        size_t retain_bytes = ((size_t)ref_count + 1u + 7u) / 8u;
        if (pos + retain_bytes > len) return false;
        pos += retain_bytes;
    }
    if (ref_count > 65536u) return false;
    size_t ref_sz = (hdr->num <= 256u) ? 1u : (hdr->num <= 65536u ? 2u : 4u);
    if (pos + (size_t)ref_count * ref_sz > len) return false;
    hdr->refs = NULL;
    hdr->nrefs = (int)ref_count;
    if (ref_count > 0) {
        hdr->refs = (uint32_t *)jb2_alloc(m, (size_t)ref_count * sizeof(uint32_t));
        if (!hdr->refs) return false;
        for (uint32_t i = 0; i < ref_count; i++) {
            if (ref_sz == 1) hdr->refs[i] = data[pos];
            else if (ref_sz == 2) hdr->refs[i] = rd_u16(data + pos);
            else hdr->refs[i] = rd_u32(data + pos);
            pos += ref_sz;
        }
    }
    size_t pa_sz = page_assoc_4 ? 4u : 1u;
    if (pos + pa_sz + 4u > len) {
        if (hdr->refs) jb2_free(m, hdr->refs, (size_t)ref_count * sizeof(uint32_t));
        hdr->refs = NULL;
        return false;
    }
    pos += pa_sz;
    hdr->data_len = rd_u32(data + pos);
    pos += 4;
    *pos_io = pos;
    return true;
}

static bool jb2_parse_stream(jb2_doc *doc, const uint8_t *data, size_t len) {
    size_t pos = 0;
    bool random_access = false;

    /* Optional JBIG2 file header (not normally in PDF, but handled cleanly if present) */
    static const uint8_t k_magic[8] = {0x97, 0x4A, 0x42, 0x32, 0x0D, 0x0A, 0x1A, 0x0A};
    if (len >= 9 && memcmp(data, k_magic, 8) == 0) {
        uint8_t hflags = data[8];
        random_access = (hflags & 1u) == 0;
        pos = (hflags & 2u) ? 9u : 13u;
        if (pos > len) return false;
    }

    if (random_access) {
        int cap = 32, nh = 0;
        jb2_seg_hdr *hdrs = (jb2_seg_hdr *)jb2_calloc(&doc->mem, (size_t)cap, sizeof(jb2_seg_hdr));
        if (!hdrs) return false;
        while (pos < len) {
            if (nh >= cap) {
                int ncap = cap * 2;
                jb2_seg_hdr *nha = (jb2_seg_hdr *)jb2_calloc(&doc->mem, (size_t)ncap, sizeof(jb2_seg_hdr));
                if (!nha) {
                    for (int i = 0; i < nh; i++) if (hdrs[i].refs) jb2_free(&doc->mem, hdrs[i].refs, (size_t)hdrs[i].nrefs * sizeof(uint32_t));
                    jb2_free(&doc->mem, hdrs, (size_t)cap * sizeof(jb2_seg_hdr));
                    return false;
                }
                memcpy(nha, hdrs, (size_t)nh * sizeof(jb2_seg_hdr));
                jb2_free(&doc->mem, hdrs, (size_t)cap * sizeof(jb2_seg_hdr));
                hdrs = nha; cap = ncap;
            }
            if (!jb2_parse_seg_header(&doc->mem, data, len, &pos, &hdrs[nh])) {
                for (int i = 0; i < nh; i++) if (hdrs[i].refs) jb2_free(&doc->mem, hdrs[i].refs, (size_t)hdrs[i].nrefs * sizeof(uint32_t));
                jb2_free(&doc->mem, hdrs, (size_t)cap * sizeof(jb2_seg_hdr));
                return false;
            }
            uint8_t t = hdrs[nh].type;
            nh++;
            if (t == 51) break;
        }
        bool ok = true;
        for (int i = 0; i < nh && ok; i++) {
            size_t blen = hdrs[i].data_len;
            if (blen == 0xFFFFFFFFu || pos + blen > len) { ok = false; break; }
            ok = jb2_exec_segment(doc, hdrs[i].num, hdrs[i].type, hdrs[i].refs, hdrs[i].nrefs,
                                  data + pos, blen);
            pos += blen;
        }
        for (int i = 0; i < nh; i++) {
            if (hdrs[i].refs) jb2_free(&doc->mem, hdrs[i].refs, (size_t)hdrs[i].nrefs * sizeof(uint32_t));
        }
        jb2_free(&doc->mem, hdrs, (size_t)cap * sizeof(jb2_seg_hdr));
        return ok;
    }

    while (pos < len) {
        jb2_seg_hdr hdr;
        memset(&hdr, 0, sizeof(hdr));
        if (!jb2_parse_seg_header(&doc->mem, data, len, &pos, &hdr)) return false;

        size_t blen = hdr.data_len;
        if (hdr.data_len == 0xFFFFFFFFu) {
            /* Unknown length for immediate generic region (ISO 14492 7.2.7):
             * scan for end-of-data marker (0x00 0x00 for MMR or 0xFF 0xAC for arith)
             * followed by 4-byte row count, or fall back to remaining stream. */
            blen = len - pos;
            if (hdr.type == 38 || hdr.type == 39) {
                for (size_t p = pos + 18; p + 6 <= len; p++) {
                    if (data[p] == 0xFF && data[p + 1] == 0xAC) {
                        blen = (p + 6) - pos;
                        break;
                    }
                }
            }
        }
        if (pos + blen > len) {
            if (hdr.refs) jb2_free(&doc->mem, hdr.refs, (size_t)hdr.nrefs * sizeof(uint32_t));
            return false;
        }
        bool ok = jb2_exec_segment(doc, hdr.num, hdr.type, hdr.refs, hdr.nrefs, data + pos, blen);
        if (hdr.refs) jb2_free(&doc->mem, hdr.refs, (size_t)hdr.nrefs * sizeof(uint32_t));
        if (!ok) return false;
        pos += blen;
        if (hdr.type == 51) break;
    }
    return true;
}

/* ==================== Public Entry Point ==================== */

uint8_t *bp_jbig2_decode(const uint8_t *data, size_t len, int width, int height,
                         const uint8_t *globals, size_t globals_len) {
    if (!data || len == 0 || len > BP_JBIG2_MAX_INPUT_BYTES) return NULL;
    if (width <= 0 || height <= 0 || width > BP_JBIG2_MAX_DIM ||
        height > BP_JBIG2_MAX_DIM) {
        return NULL;
    }
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    if (pixels > BP_JBIG2_MAX_PIXELS) return NULL;
    size_t stride = ((size_t)width + 7u) / 8u;
    if ((uint64_t)stride * (uint64_t)height > (uint64_t)BP_JBIG2_MAX_OUTPUT_BYTES) {
        return NULL;
    }
    if (globals_len > 0) {
        if (!globals || globals_len > BP_JBIG2_MAX_INPUT_BYTES) return NULL;
    } else {
        globals = NULL;
    }

    jb2_doc doc;
    memset(&doc, 0, sizeof(doc));
    doc.mem.limit = BP_JBIG2_MAX_MEMORY_BYTES;

    uint8_t *out = NULL;
    if (globals) {
        if (!jb2_parse_stream(&doc, globals, globals_len)) goto done;
    }
    if (!jb2_parse_stream(&doc, data, len)) goto done;
    if (!doc.have_page_info || !doc.page_bm || !doc.page_bm->data) goto done;
    if (doc.page_bm->w != width || doc.page_bm->h != height) goto done;

    size_t out_len = stride * (size_t)height;
    out = (uint8_t *)malloc(out_len);
    if (!out) goto done;

    /* Invert JBIG2 foreground (1=black) to PDF 1-bit polarity (0=black, 1=white)
     * and clear unused tail bits in each row. */
    unsigned tail_bits = (unsigned)width & 7u;
    uint8_t tail_mask = tail_bits ? (uint8_t)(0xFFu << (8u - tail_bits)) : 0xFFu;
    for (int y = 0; y < height; y++) {
        const uint8_t *src = doc.page_bm->data + (size_t)y * doc.page_bm->stride;
        uint8_t *dst = out + (size_t)y * stride;
        for (size_t x = 0; x < stride; x++) dst[x] = (uint8_t)~src[x];
        dst[stride - 1] &= tail_mask;
    }

done:
    jb2_doc_cleanup(&doc);
    return out;
}
