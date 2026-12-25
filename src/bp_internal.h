/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_INTERNAL_H
#define BP_INTERNAL_H

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "kret_pdf_engine.h"

#define BP_MAX_CS_COMPS 32
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
static inline int64_t bp_pread_fd(int fd, uint8_t *dst, size_t want, uint64_t off) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t done = 0;
    while (done < want) {
        size_t rem = want - done;
        DWORD chunk = rem > 0x40000000u ? 0x40000000u : (DWORD)rem;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t cur = off + (uint64_t)done;
        ov.Offset = (DWORD)(cur & 0xFFFFFFFFULL);
        ov.OffsetHigh = (DWORD)(cur >> 32);
        DWORD got = 0;
        if (!ReadFile(h, dst + done, chunk, &got, &ov)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return -1;
        }
        if (got == 0) break;
        done += (size_t)got;
    }
    return (int64_t)done;
}
#else
#include <errno.h>
#include <unistd.h>
static inline int64_t bp_pread_fd(int fd, uint8_t *dst, size_t want, uint64_t off) {
    size_t done = 0;
    while (done < want) {
        ssize_t n = pread(fd, dst + done, want - done, (off_t)(off + (uint64_t)done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    return (int64_t)done;
}
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if defined(__GNUC__) || defined(__clang__)
#define BP_ALWAYS_INLINE static inline __attribute__((always_inline))
#define BP_NOINLINE      __attribute__((noinline))
#elif defined(_MSC_VER)
#define BP_ALWAYS_INLINE static __forceinline
#define BP_NOINLINE      __declspec(noinline)
#else
#define BP_ALWAYS_INLINE static inline
#define BP_NOINLINE
#endif

/* Finite-value float min/max: compiles to single vminss/vmaxss (x86) or fminnm/fmaxnm (ARM64)
 * without IEEE NaN branch checks when built with -fno-finite-math-only. */
BP_ALWAYS_INLINE float bp_minf(float a, float b) { return a < b ? a : b; }
BP_ALWAYS_INLINE float bp_maxf(float a, float b) { return a > b ? a : b; }

/* ==================== Arena / Memory Helpers ==================== */

typedef struct bp_arena_block {
    struct bp_arena_block *next;
    size_t used;
    size_t cap;
    uint8_t data[];
} bp_arena_block;

typedef struct bp_arena {
    struct bp_pdf_font *pdf_fonts;
    bp_arena_block *head;
    size_t default_cap;
} bp_arena;

static inline void bp_arena_init(bp_arena *a, size_t block_cap) {
    a->pdf_fonts = NULL;
    a->head = NULL;
    a->default_cap = block_cap ? block_cap : (64 * 1024);
}

static inline void *bp_arena_alloc(bp_arena *a, size_t size) {
    size = (size + 7u) & ~(size_t)7u;
    bp_arena_block *b = a->head;
    if (!b || b->used + size > b->cap) {
        size_t cap = a->default_cap;
        if (size > cap) cap = size;
        b = (bp_arena_block *)malloc(sizeof(bp_arena_block) + cap);
        if (!b) return NULL;
        b->next = a->head;
        b->used = 0;
        b->cap = cap;
        a->head = b;
    }
    void *p = b->data + b->used;
    b->used += size;
    return p;
}

static inline char *bp_arena_strdup(bp_arena *a, const char *s, size_t n) {
    char *p = (char *)bp_arena_alloc(a, n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

void bp_pdf_fonts_free(struct bp_pdf_font *fonts);
static inline void bp_arena_free(bp_arena *a) {
    if (a->pdf_fonts) bp_pdf_fonts_free(a->pdf_fonts);
    a->pdf_fonts = NULL;
    bp_arena_block *b = a->head;
    while (b) {
        bp_arena_block *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
}

/* ==================== Fast Inline Number Parsing ==================== */

static inline double bp_fast_atod(const char *s, const char **end_out) {
    const char *p = s;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') { p++; }

    uint64_t int_part = 0;
    int digits = 0;
    double val = 0.0;
    int overflow = 0;
    while (*p >= '0' && *p <= '9') {
        if (digits < 18) {
            int_part = int_part * 10u + (uint64_t)(*p - '0');
            digits++;
        } else {
            if (!overflow) { val = (double)int_part; overflow = 1; }
            val = val * 10.0 + (double)(*p - '0');
        }
        p++;
    }
    if (!overflow) val = (double)int_part;

    if (*p == '.') {
        p++;
        uint64_t frac_int = 0;
        int frac_digits = 0;
        static const double inv_pow10[19] = {
            1.0, 1e-1, 1e-2, 1e-3, 1e-4, 1e-5, 1e-6, 1e-7, 1e-8, 1e-9,
            1e-10, 1e-11, 1e-12, 1e-13, 1e-14, 1e-15, 1e-16, 1e-17, 1e-18
        };
        while (*p >= '0' && *p <= '9') {
            if (frac_digits < 18) {
                frac_int = frac_int * 10u + (uint64_t)(*p - '0');
                frac_digits++;
            }
            p++;
        }
        if (frac_digits > 0) {
            val += (double)frac_int * inv_pow10[frac_digits];
        }
    }

    if (*p == 'e' || *p == 'E') {
        const char *ep = p + 1;
        int eneg = 0;
        if (*ep == '-') { eneg = 1; ep++; }
        else if (*ep == '+') { ep++; }
        if (*ep >= '0' && *ep <= '9') {
            int expv = 0;
            while (*ep >= '0' && *ep <= '9') {
                if (expv < 400) expv = expv * 10 + (*ep - '0');
                ep++;
            }
            p = ep;
            if (eneg) expv = -expv;
            val *= pow(10.0, (double)expv);
        }
    }
    if (end_out) *end_out = p;
    return neg ? -val : val;
}

/* ==================== 2D Double-Precision Affine Matrix ==================== */
/* PDF matrix [a b c d e f]: x' = a*x + c*y + e, y' = b*x + d*y + f */
typedef struct bp_mat {
    double a, b, c, d, e, f;
} bp_mat;

static inline bp_mat bp_mat_identity(void) {
    bp_mat m = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    return m;
}

/* Concatenate: result applies m1 first, then m2 (PDF: CTM_new = M * CTM_old -> bp_mat_mul(M, CTM)) */
static inline bp_mat bp_mat_mul(bp_mat m1, bp_mat m2) {
    bp_mat r;
    r.a = m1.a * m2.a + m1.b * m2.c;
    r.b = m1.a * m2.b + m1.b * m2.d;
    r.c = m1.c * m2.a + m1.d * m2.c;
    r.d = m1.c * m2.b + m1.d * m2.d;
    r.e = m1.e * m2.a + m1.f * m2.c + m2.e;
    r.f = m1.e * m2.b + m1.f * m2.d + m2.f;
    return r;
}

static inline void bp_mat_apply(bp_mat m, double x, double y, double *ox, double *oy) {
    *ox = m.a * x + m.c * y + m.e;
    *oy = m.b * x + m.d * y + m.f;
}

static inline bool bp_mat_invert(bp_mat m, bp_mat *inv) {
    double det = m.a * m.d - m.b * m.c;
    if (fabs(det) < 1e-300) return false;
    double id = 1.0 / det;
    inv->a =  m.d * id;
    inv->b = -m.b * id;
    inv->c = -m.c * id;
    inv->d =  m.a * id;
    inv->e = -(inv->a * m.e + inv->c * m.f);
    inv->f = -(inv->b * m.e + inv->d * m.f);
    return true;
}

static inline double bp_mat_scale(bp_mat m) {
    double sx = hypot(m.a, m.b);
    double sy = hypot(m.c, m.d);
    return 0.5 * (sx + sy);
}

/* ==================== PDF Object Model ==================== */

typedef enum bp_val_type {
    BP_VAL_NULL = 0,
    BP_VAL_BOOL,
    BP_VAL_INT,
    BP_VAL_REAL,
    BP_VAL_NAME,
    BP_VAL_STR,
    BP_VAL_ARRAY,
    BP_VAL_DICT,
    BP_VAL_REF,
    BP_VAL_STREAM
} bp_val_type;

typedef struct bp_val bp_val;
typedef struct bp_dict_kv {
    const char *key;
    bp_val *val;
} bp_dict_kv;

struct bp_val {
    bp_val_type type;
    union {
        int b;
        int64_t i;
        double r;
        struct { const char *s; size_t len; } str;
        struct { bp_val **items; int len; int cap; } arr;
        struct { bp_dict_kv *kvs; int len; int cap; } dict;
        struct { int num; int gen; } ref;
        struct {
            bp_val *dict;
            size_t data_off;   /* Offset into doc->data */
            size_t data_len;   /* Compressed/raw length in bytes */
            const uint8_t *mem_data; /* Non-NULL: payload lives in memory (inline images), data_off unused */
            int obj_num;
            int gen_num;       /* Generation of the indirect stream object (0 when in an ObjStm) */
        } stream;
    } u;
};

/* Compact 8-byte XRef entry:
 * bits 62..63: type (0=free, 1=uncompressed offset, 2=in ObjStm)
 * bits 20..61: 42-bit file offset (type 1) or objstm num (type 2)
 * bits  0..19: 20-bit gen (type 1) or index inside objstm (type 2) */
typedef uint64_t bp_xref_entry;
#define BP_XREF_MAKE(type, high, low) \
    ((((uint64_t)(type) & 3ULL) << 62) | (((uint64_t)(high) & 0x3FFFFFFFFFFULL) << 20) | ((uint64_t)(low) & 0xFFFFFULL))
#define BP_XREF_TYPE(e) ((int)((e) >> 62))
#define BP_XREF_HIGH(e) (((e) >> 20) & 0x3FFFFFFFFFFULL)
#define BP_XREF_LOW(e)  ((uint32_t)((e) & 0xFFFFFULL))

/* PDF Standard security handler ciphers supported by bp_crypt.c. */
typedef enum bp_crypt_alg {
    BP_CRYPT_ALG_NONE = 0,
    BP_CRYPT_ALG_RC4,
    BP_CRYPT_ALG_AES128,
    BP_CRYPT_ALG_AES256
} bp_crypt_alg;

/* LRU ObjStm cache entry */
#define BP_OBJSTM_CACHE_SLOTS 8

typedef struct bp_objstm_slot {
    int stm_obj_num;
    uint64_t lru_tick;
    uint8_t *buf;
    size_t buf_len;
    int n_objs;
    size_t first_off;
    int *obj_nums;
    size_t *obj_offs;
} bp_objstm_slot;

/* Sparse page-tree index for deep/degenerate trees (e.g. 1M pages) */
typedef struct bp_page_tree_index {
    bool built;
    int count;
    int *page_objs;            /* page_objs[i] = object number of 0-based page i */
    /* Inherited attribute overrides (sorted by page index for O(log M) binary search) */
    int *mb_pages;
    double (*mb_rects)[4];
    int mb_count;
    int *rot_pages;
    int *rot_vals;
    int rot_count;
    int *res_pages;
    int *res_objs;             /* -1 if inline dict on pages node (use res_node_objs) */
    int *res_node_objs;
    int res_count;
} bp_page_tree_index;

/* Resolved page handle */
typedef struct bp_page_resolved {
    int page_obj_num;
    bp_val *page_dict;         /* Allocated inside arena */
    bp_val *resources;         /* Inherited or own /Resources dict (resolved) */
    double media_box[4];
    double crop_box[4];
    bool has_crop_box;
    double user_unit;
    int rotate;
} bp_page_resolved;

/* Blend modes (ISO 32000-2 Table 136/137) */
typedef enum bp_blend_mode {
    BP_BM_NORMAL = 0,
    BP_BM_MULTIPLY,
    BP_BM_SCREEN,
    BP_BM_OVERLAY,
    BP_BM_DARKEN,
    BP_BM_LIGHTEN,
    BP_BM_COLOR_DODGE,
    BP_BM_COLOR_BURN,
    BP_BM_HARD_LIGHT,
    BP_BM_SOFT_LIGHT,
    BP_BM_DIFFERENCE,
    BP_BM_EXCLUSION,
    BP_BM_HUE,
    BP_BM_SATURATION,
    BP_BM_COLOR,
    BP_BM_LUMINOSITY
} bp_blend_mode;

/* Premultiplied or straight RGBA float/uint8 surface */
typedef struct bp_surface {
    int w, h;
    float *rgba;               /* Straight RGBA float [0..1], 4 floats per pixel (or premultiplied during group compositing) */
    bool premul;
    uint8_t *rgba8_direct;     /* Direct-to-RGBA8888 output (zero 16 MiB float surface) */
    uint16_t *rgba16;          /* Optional lazy RGBA16 [0..65535] buffer for multi-layer translucent blending */
    int translucent_strokes;   /* Counter to lazily promote rgba8_direct -> rgba16 on repeated translucent strokes */
    bool all_opaque;           /* True when destination alpha is uniformly 255 across the surface */
    void *sbatch;              /* Optional deferred straight-stroke batch for L2-tiled parallel float32 blending */
    int sbatch_threads;        /* Thread hint for sbatch flush */
    uint32_t pending_bg_px;    /* Deferred initial background still to materialize */
    int pending_bg_threads;
    bool pending_bg;
    bool page_target;          /* final page destination (not an internal form cache) */
} bp_surface;

void bp_surface_ensure_bg(bp_surface *surf);
void bp_surface_flatten_bg(bp_surface *surf, uint32_t bg_px);
void bp_fill_pixels_parallel(uint8_t *dst, size_t npx, uint32_t c, int num_threads);
/* Knockout transparency group state for the content interpreter: the group buffer,
 * its initial backdrop (NULL when isolated) and an optional shape mask. */
typedef struct bp_ko_ctx {
    bp_surface *group;
    const bp_surface *backdrop;
    const float *clip;
} bp_ko_ctx;

void bp_surface_flush_sbatch(bp_surface *surf, int num_threads);
void bp_surface_free_sbatch(bp_surface *surf);
/* Read a surface as straight RGBA float (4 floats per pixel). Settles a deferred
 * background first, so a lazy page backdrop is never read as transparent black. */
void bp_surface_read_straight(bp_surface *surf, float *out);
/* Composite one knockout element (float straight RGBA source painted over transparency)
 * into group, restoring the initial backdrop inside the element's shape. */
void bp_knockout_composite(bp_surface *group, const bp_surface *elem, const bp_surface *backdrop,
                           float ca, bp_blend_mode bm, const float *clip, int num_threads);

static inline void bp_surface_flush_rgba16(bp_surface *surf) {
    if (!surf) return;
    if (surf->sbatch) bp_surface_flush_sbatch(surf, surf->sbatch_threads);
    if (!surf->rgba16 || !surf->rgba8_direct) return;
    size_t n = (size_t)surf->w * (size_t)surf->h * 4u;
    const uint16_t * restrict s = surf->rgba16;
    uint8_t * restrict d = surf->rgba8_direct;
    for (size_t i = 0; i < n; i++) {
        uint32_t v = ((uint32_t)s[i] + 64u) >> 7;
        d[i] = v > 255u ? 255u : (uint8_t)v;
    }
    free(surf->rgba16);
    surf->rgba16 = NULL;
}

static inline bool bp_surface_promote_rgba16(bp_surface *surf) {
    if (!surf || surf->rgba || !surf->rgba8_direct || surf->premul || !surf->all_opaque) return false;
    if (surf->rgba16) return true;
    size_t n = (size_t)surf->w * (size_t)surf->h * 4u;
    uint16_t *buf = (uint16_t *)malloc(n * sizeof(uint16_t));
    if (!buf) return false;
    const uint8_t * restrict s = surf->rgba8_direct;
    for (size_t i = 0; i < n; i++) {
        buf[i] = (uint16_t)((uint32_t)s[i] << 7);
    }
    surf->rgba16 = buf;
    return true;
}

/* Form XObject render cache entry */
typedef struct bp_form_cache_entry {
    int obj_num;
    int w, h;
    uint64_t gs_hash;
    double bbox[4];
    uint8_t *rgba;             /* Premultiplied RGBA8 [0..255] (4x smaller than float32) */
    bool has_alpha;
} bp_form_cache_entry;

/* Adaptive cache of presampled supersampled transparency-group windows.
 * Each entry holds the 4x4-grid coverage result at page resolution for one
 * (form, texture size, scale, destination window) key, so a repeated draw of
 * the same group skips both the supersized texture render and the sampling.
 * Admission is adaptive (second sighting) and bounded by the memory budget. */
typedef struct bp_aa_cache_entry {
    int obj_num;
    int src_w, src_h;          /* supersampled texture dimensions */
    int tex_scale;             /* 2, 3 or 4 */
    uint64_t gs_hash;
    int x0, y0, x1, y1;        /* destination window in surface pixels */
    double m[6];               /* src_to_dst matrix of the sampled draw */
    float *rgba;               /* straight RGBA + coverage alpha, 16 bytes per pixel */
} bp_aa_cache_entry;

typedef struct bp_aa_seen_key {
    int obj_num;
    int src_w, src_h, tex_scale;
    uint64_t gs_hash;
    int x0, y0, x1, y1;
    double m[6];
} bp_aa_seen_key;
#define BP_AA_SEEN_SLOTS 8

/* Shading render cache entry (e.g. reused Type 5 mesh in SMask) */
typedef struct bp_shading_cache_entry {
    int obj_num;
    int w, h;
    bp_mat ctm;
    uint8_t *rgba;             /* Straight RGBA8 [0..255] (4x smaller than float32) */
} bp_shading_cache_entry;

/* Font cache */
typedef struct bp_font_cache bp_font_cache;

/* Per-document decoded font-program cache (bp_docfonts.c). Created lazily by
 * the first bp_docfonts_program_acquire() or bp_docfonts_set_limits(); owned
 * and freed by bp_close() via bp_docfonts_destroy(). */
typedef struct bp_docfonts bp_docfonts;

/* Bounded per-document exact page render cache (bp_pagecache.c). Created
 * lazily by bp_render_page(), trimmed by bp_trim_caches() and destroyed by
 * bp_close(). The document owns the slot; touch it only through the
 * pagecache API, whose slot operations are atomic. */
typedef struct bp_pagecache bp_pagecache;

/* Bounded per-document search cache (bp_layout.c). Lazily created by the first
 * document search, trimmed by bp_trim_caches() and destroyed by bp_close().
 * The slot is attached atomically; use the bp_layout_searchcache_* helpers
 * for trim/destroy. */
typedef struct bp_searchcache bp_searchcache;

/* Opt-in bounded adjacent page prefetch (bp_prefetch.c / bp_prefetch.h).
 * Created lazily by the first valid bp_doc_prefetch_note_manual_nav(), trimmed
 * by bp_trim_caches() and joined/freed by bp_close(). NULL unless the viewer
 * opted in, so the default render path pays nothing. */
typedef struct bp_prefetch bp_prefetch;

/* Bounded per-document reusable page display list (bp_dlist.c). Lazily
 * attached through bp_dlist_slot_acquire(), trimmed by bp_trim_caches() and
 * destroyed by bp_close(). NULL until a render opts in, so documents that
 * never render pay nothing. */
typedef struct bp_dlist bp_dlist;
bp_dlist *bp_dlist_slot_acquire(bp_dlist **slot, size_t doc_mem_budget_bytes);
void bp_dlist_trim_slot(bp_dlist **slot);
void bp_dlist_destroy_slot(bp_dlist **slot);

struct bp_doc {
    const uint8_t *data;
    size_t data_len;
    bool owns_mmap;
    int fd;

    bp_xref_entry *xref;
    uint32_t *xref32;          /* Compact 4-byte XRef (when file < 2 GiB): bit31=0 offset, bit31=1 (slot<<14)|idx */
    int32_t *xref32_stms;      /* slot (1..n_stms) -> ObjStm obj_num */
    int xref32_n_stms;
    int xref32_stm_cap;
    int xref_cap;              /* Max object number + 1 */

    int root_obj_num;
    int pages_root_obj_num;
    int page_count;
    int outlines_obj_num;

    bp_arena meta_arena;       /* Persistent document-level objects */

    bp_objstm_slot objstm_cache[BP_OBJSTM_CACHE_SLOTS];
    uint64_t objstm_tick;
    pthread_mutex_t cache_mu;

    bp_page_tree_index tree_idx;
    /* LAZY per-object classification of page-tree kids (0 unknown, 1 leaf,
     * >=2 Pages node with Count = value-2). Lets repeated page resolution
     * skip reloading kids it already counted. Atomic slot/entries. */
    uint32_t *tree_kid_cache;

    /* Per-document caches for rendering */
    bp_form_cache_entry *form_cache;
    int form_cache_len;
    int form_cache_cap;
    size_t form_cache_bytes;

    bp_aa_cache_entry *aa_cache;
    int aa_cache_len;
    int aa_cache_cap;
    size_t aa_cache_bytes;
    bp_aa_seen_key aa_seen[BP_AA_SEEN_SLOTS];
    int aa_seen_len;
    int aa_seen_next;

    bp_shading_cache_entry *sh_cache;
    int sh_cache_len;
    int sh_cache_cap;

    struct {
        int g_obj_num;
        bool is_alpha;
        int w, h;
        bp_mat ctm;
        float bc[4];
        int bc_n;
        float *lum;
        int in_use;
    } smask_cache[8];
    int smask_cache_next;

    bp_font_cache *fonts;
    bp_docfonts *docfonts;     /* LAZY decoded embedded-font program cache; NULL until first use */
    bp_pagecache *pagecache;   /* LAZY bounded exact page render cache; NULL until a repeat render */
    bp_searchcache *searchcache; /* LAZY bounded ordered-span document search cache */
    bp_prefetch *prefetch;     /* OPT-IN lazy adjacent page prefetch; NULL until a manual-navigation request */
    bp_dlist *dlist;           /* LAZY bounded reusable page display list; NULL until a render needs it */
    int num_threads;
    size_t mem_budget_bytes;   /* Effective RAM budget (cgroup memory.max or host MemTotal) */

    /* Standard security handler state (see bp_crypt.c). The file key is
     * derived once during open, kept only in memory, and cleared by
     * bp_close(). encrypt_obj_num is 0 for none, <0 for an unsupported direct
     * /Encrypt value, or the indirect encryption dictionary object number. */
    bool encrypted;
    int encrypt_obj_num;
    uint8_t encrypt_key[32];
    int encrypt_key_len;
    bp_crypt_alg encrypt_stm_alg;
    bp_crypt_alg encrypt_str_alg;
    bool encrypt_metadata;
    uint32_t encrypt_permissions; /* /P flags when opened with the user password */
    bool encrypt_owner;           /* authenticated with the owner password: no /P limits */
    uint8_t *trailer_id0;      /* owned copy of trailer /ID[0] until authentication */
    size_t trailer_id0_len;

    /* Incremental update & AcroForm editing state (lazy; zero hot-path cost) */
    int64_t last_startxref;
    bool last_xref_is_stream;
    struct bp_form_edits *form_edits;
};

void bp_form_edits_destroy(bp_doc *doc);

/* Copy/extract authorization. An unencrypted document and an owner-password
 * session allow every operation. For a user-password session, ISO 32000-1
 * Table 24 says /P bit 2 (value 2) enables all other permissions, and bit 5
 * (value 16) permits copying or otherwise extracting text and graphics.
 * Rendering is viewing, not extracting, and stays available. */
static inline bool bp_doc_may_extract(const bp_doc *doc) {
    if (!doc || !doc->encrypted || doc->encrypt_owner) return true;
    return (doc->encrypt_permissions & 0x12u) != 0;
}

static inline int bp_pthread_create_small(pthread_t *th, void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        (void)pthread_attr_setstacksize(&attr, 512u * 1024u);
        int rc = pthread_create(th, &attr, fn, arg);
        pthread_attr_destroy(&attr);
        return rc;
    }
    return pthread_create(th, NULL, fn, arg);
}

/* ==================== PDF Value Helpers ==================== */

static inline bp_val *bp_dict_get(const bp_val *d, const char *key) {
    if (!d || d->type != BP_VAL_DICT) return NULL;
    for (int i = 0; i < d->u.dict.len; i++) {
        if (strcmp(d->u.dict.kvs[i].key, key) == 0) return d->u.dict.kvs[i].val;
    }
    return NULL;
}

static inline double bp_val_num(const bp_val *v, double def) {
    if (!v) return def;
    if (v->type == BP_VAL_REAL) return v->u.r;
    if (v->type == BP_VAL_INT) return (double)v->u.i;
    return def;
}

static inline int64_t bp_val_int(const bp_val *v, int64_t def) {
    if (!v) return def;
    if (v->type == BP_VAL_INT) return v->u.i;
    if (v->type == BP_VAL_REAL) return (int64_t)v->u.r;
    return def;
}

static inline bool bp_val_is_name(const bp_val *v, const char *name) {
    return v && v->type == BP_VAL_NAME && strcmp(v->u.str.s, name) == 0;
}

static inline float bp_clampf(float x, float lo, float hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

/* Inline 16-bit popcount: avoids libgcc __popcountdi2 call + register spills
 * on baseline x86-64 SSE2 targets compiled without -mpopcnt. */
static inline int bp_popcnt16(unsigned x) {
#if defined(__POPCNT__) || defined(__AVX2__) || defined(__aarch64__) || defined(__ARM_NEON)
    return __builtin_popcount(x);
#else
    x -= (x >> 1) & 0x5555u;
    x = (x & 0x3333u) + ((x >> 2) & 0x3333u);
    return (int)(((x + (x >> 4)) & 0x0F0Fu) * 0x0101u >> 8);
#endif
}

static inline uint8_t bp_f32_to_u8(float x) {
    if (x <= 0.0f) return 0u;
    if (x >= 1.0f) return 255u;
    return (uint8_t)(x * 255.0f + 0.5f);
}

static inline double bp_clampd(double x, double lo, double hi) {
    return x < lo ? lo : (x > hi ? hi : x);
}

static inline int bp_get_num_threads(const bp_doc *doc, const bp_render_opts *opts) {
    if (opts && opts->num_threads > 0) return opts->num_threads;
    if (doc && doc->num_threads > 0) return doc->num_threads;
    return 8;
}

/* ==================== Module Prototypes ==================== */

/* bp_pdf.c */
bp_val *bp_parse_obj_at(bp_doc *doc, bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos);
bp_val *bp_load_obj(bp_doc *doc, bp_arena *arena, int obj_num);
bp_val *bp_resolve(bp_doc *doc, bp_arena *arena, bp_val *v);
bp_val *bp_dict_get_resolved(bp_doc *doc, bp_arena *arena, const bp_val *d, const char *key);
int bp_resolve_page(bp_doc *doc, bp_arena *arena, int page_idx, bp_page_resolved *out);
bool bp_read_rect(bp_doc *doc, bp_arena *arena, bp_val *arr, double out[4]);
bool bp_read_matrix(bp_doc *doc, bp_arena *arena, bp_val *arr, bp_mat *out);

/* bp_crypt.c */
bool bp_crypt_load_setup(bp_doc *doc, bp_arena *arena, const char *password,
                         char *err_buf, size_t err_cap);
void bp_crypt_clear(bp_doc *doc);
bool bp_crypt_decrypt_strings(bp_doc *doc, bp_arena *arena, bp_val *val,
                              int obj_num, int gen_num);
bool bp_crypt_decrypt_stream_data(bp_doc *doc, bp_arena *arena, const bp_val *stm_val,
                                  uint8_t **data_io, size_t *len_io);
bool bp_crypt_stream_exempt(const bp_doc *doc, const bp_val *dict);

/* bp_stream.c */
uint8_t *bp_decode_stream(bp_doc *doc, bp_arena *arena, const bp_val *stm_val, size_t *out_len);
int bp_flate_decompress(const uint8_t *src, size_t src_len, uint8_t **dst_out, size_t *dst_len_out);
typedef struct bp_flate_stream bp_flate_stream;
bp_flate_stream *bp_flate_stream_open(bp_doc *doc, size_t off, size_t len);
int64_t bp_flate_stream_read(bp_flate_stream *fs, uint8_t *dst, size_t dst_cap, bool *eof_out);
void bp_flate_stream_close(bp_flate_stream *fs);
int64_t bp_doc_read_bytes(bp_doc *doc, uint8_t *dst, size_t want, size_t off);
int bp_render_image_xobject(bp_doc *doc, bp_arena *arena, const bp_val *img_stm,
                            bp_mat ctm, float alpha, bp_blend_mode bm,
                            bp_surface *surf, int num_threads);
int bp_render_image_xobject_fill(bp_doc *doc, bp_arena *arena, const bp_val *img_stm,
                                 bp_mat ctm, float alpha, bp_blend_mode bm,
                                 bp_surface *surf, int num_threads,
                                 float fill_r, float fill_g, float fill_b);

/* bp_ps.c */
typedef struct bp_ps_func bp_ps_func;
bp_ps_func *bp_func_compile(bp_doc *doc, bp_arena *arena, bp_val *func_val);
int bp_func_inputs(const bp_ps_func *fn);
void bp_func_free(bp_ps_func *fn);
void bp_func_eval(const bp_ps_func *fn, const double *in, int n_in, double *out, int n_out);
int bp_render_shading_type1(bp_doc *doc, bp_arena *arena, const bp_val *sh_dict,
                            bp_mat ctm, const uint8_t *clip_mask, int clip_w, int clip_h,
                            float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads);

/* bp_mesh_pat.c */
bool bp_shading_background_rgb(bp_doc *doc, bp_arena *arena, const bp_val *sh_val, float rgb[3]);
int bp_render_shading_type2_3(bp_doc *doc, bp_arena *arena, const bp_val *sh_dict,
                              bp_mat ctm, const uint8_t *clip_mask,
                              float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads);
int bp_render_shading_type5(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                            bp_mat ctm, const uint8_t *clip_mask,
                            float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads);
int bp_render_shading_type5_rgba8(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                  bp_mat ctm, int w, int h, uint8_t *out_rgba8, int num_threads);
int bp_render_shading_mesh(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                           bp_mat ctm, const uint8_t *clip_mask,
                           float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads);
int bp_render_shading_mesh_rgba8(bp_doc *doc, bp_arena *arena, const bp_val *sh_stm,
                                 bp_mat ctm, int w, int h, uint8_t *out_rgba8, int num_threads);
int bp_render_tiling_pattern_fill(bp_doc *doc, bp_arena *arena, const bp_val *pat_stm,
                                  bp_mat page_ctm, bp_mat fill_ctm,
                                  double rx0, double ry0, double rx1, double ry1,
                                  const uint8_t *clip_mask, float alpha, bp_blend_mode bm,
                                  bp_surface *surf, int num_threads);

/* bp_rast.c */
typedef struct bp_pt {
    double x, y;
} bp_pt;

typedef struct bp_subpath {
    int start;
    uint32_t count_closed; /* bits 0..30 = count, bit 31 = closed */
} bp_subpath;

#define BP_SUB_CLOSED_BIT 0x80000000u
#define BP_SUB_COUNT(s)   ((int)((s)->count_closed & 0x7FFFFFFFu))
#define BP_SUB_CLOSED(s)  (((s)->count_closed & BP_SUB_CLOSED_BIT) != 0u)

typedef struct bp_path {
    bp_pt *pts;
    int pt_len, pt_cap;
    size_t pts_mmap_bytes;
    bp_subpath *subs;
    int sub_len, sub_cap;
    double cur_x, cur_y;
    bool has_cur;
} bp_path;

void bp_path_init(bp_path *p);
void bp_path_reset(bp_path *p);
void bp_path_free(bp_path *p);
bool bp_path_grow_pts(bp_path *p, int extra);
bool bp_path_grow_subs(bp_path *p, int extra);
void bp_path_cubic(bp_path *p, double x1, double y1, double x2, double y2, double x3, double y3, double flatness);

static inline void bp_path_move(bp_path *p, double x, double y) {
    if (p->sub_len > 0) {
        bp_subpath *last = &p->subs[p->sub_len - 1];
        if (last->count_closed == 1u) {
            p->pts[p->pt_len - 1].x = x;
            p->pts[p->pt_len - 1].y = y;
            p->cur_x = x;
            p->cur_y = y;
            p->has_cur = true;
            return;
        }
    }
    if (p->pt_len + 1 > p->pt_cap && !bp_path_grow_pts(p, 1)) return;
    if (p->sub_len + 1 > p->sub_cap && !bp_path_grow_subs(p, 1)) return;
    bp_subpath *sub = &p->subs[p->sub_len++];
    sub->start = p->pt_len;
    sub->count_closed = 1u;
    p->pts[p->pt_len].x = x;
    p->pts[p->pt_len].y = y;
    p->pt_len++;
    p->cur_x = x;
    p->cur_y = y;
    p->has_cur = true;
}

static inline void bp_path_line(bp_path *p, double x, double y) {
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, x, y);
        return;
    }
    if (BP_SUB_CLOSED(&p->subs[p->sub_len - 1])) {
        bp_path_move(p, p->cur_x, p->cur_y);
    }
    if (p->pt_len + 1 > p->pt_cap && !bp_path_grow_pts(p, 1)) return;
    p->pts[p->pt_len].x = x;
    p->pts[p->pt_len].y = y;
    p->pt_len++;
    p->subs[p->sub_len - 1].count_closed++;
    p->cur_x = x;
    p->cur_y = y;
}

static inline void bp_path_close(bp_path *p) {
    if (p->sub_len == 0) return;
    bp_subpath *sub = &p->subs[p->sub_len - 1];
    if (BP_SUB_COUNT(sub) > 0) {
        sub->count_closed |= BP_SUB_CLOSED_BIT;
        p->cur_x = p->pts[sub->start].x;
        p->cur_y = p->pts[sub->start].y;
        p->has_cur = true;
    }
}

static inline void bp_path_rect(bp_path *p, double x, double y, double w, double h) {
    if (p->pt_len + 4 > p->pt_cap && !bp_path_grow_pts(p, 4)) return;
    if (p->sub_len + 1 > p->sub_cap && !bp_path_grow_subs(p, 1)) return;
    bp_subpath *sub = &p->subs[p->sub_len++];
    sub->start = p->pt_len;
    sub->count_closed = 4u | BP_SUB_CLOSED_BIT;
    bp_pt *dst = p->pts + p->pt_len;
    dst[0].x = x;     dst[0].y = y;
    dst[1].x = x + w; dst[1].y = y;
    dst[2].x = x + w; dst[2].y = y + h;
    dst[3].x = x;     dst[3].y = y + h;
    p->pt_len += 4;
    p->cur_x = x;
    p->cur_y = y;
    p->has_cur = true;
}

/* Blending & Surface helpers */
bp_blend_mode bp_parse_blend_mode(const bp_val *v);
void bp_blend_rgb(bp_blend_mode bm, float br, float bg, float bb,
                  float sr, float sg, float sb, float *or_, float *og, float *ob);
void bp_composite_pixel(bp_surface *surf, int idx, float sr, float sg, float sb, float sa, bp_blend_mode bm);
void bp_composite_surface(bp_surface *dst, const bp_surface *src, const float *smask_lum,
                          float group_alpha, bp_blend_mode bm, int num_threads);
void bp_composite_surface_offset(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                 const float *smask_lum, float group_alpha,
                                 bp_blend_mode bm, int num_threads);
/* Same straight-surface composite with a uint8 clip coverage mask, applied
 * without materializing an intermediate float luminance plane. */
void bp_composite_surface_clip8(bp_surface *dst, const bp_surface *src, const uint8_t *clip_mask,
                                float group_alpha, bp_blend_mode bm, int num_threads);
void bp_composite_surface_offset_clip8(bp_surface *dst, const bp_surface *src, int dx0, int dy0,
                                       const uint8_t *clip_mask, float group_alpha,
                                       bp_blend_mode bm, int num_threads);
void bp_composite_surface_affine(bp_surface *dst, const bp_surface *src,
                                 bp_mat src_to_dst, const float *smask_lum,
                                 float alpha, bp_blend_mode bm, int num_threads);
/* 4x4 coverage supersampling of a high-resolution form texture onto the page.
 * The window is the destination-pixel rectangle the texture can touch.
 * bp_aa_presample_window() samples it in parallel into a page-resolution
 * straight RGBA buffer (alpha = coverage); bp_aa_blend_window() blends that
 * buffer; bp_composite_surface_affine_aa() is the fused fallback. */
bool bp_aa_window(const bp_surface *dst, int src_w, int src_h, bp_mat src_to_dst,
                  bp_mat *dst_to_src_out, int win[4]);
float *bp_aa_presample_window(bp_surface *dst, const bp_surface *src, bp_mat src_to_dst,
                              const int win[4], size_t scratch_limit, int num_threads);
void bp_aa_blend_window(bp_surface *dst, const float *pre, const int win[4],
                        const float *smask_lum, float alpha, bp_blend_mode bm, int num_threads);
void bp_composite_surface_affine_aa(bp_surface *dst, const bp_surface *src,
                                    bp_mat src_to_dst, const float *smask_lum,
                                    float alpha, bp_blend_mode bm, int num_threads);

/* Rasterizers */
void bp_rast_fill_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       float r, float g, float b, float a, bp_blend_mode bm,
                       const uint8_t *clip_mask, bp_surface *surf, int num_threads);
void bp_rast_fill_path_clipped(const bp_path *path, bp_mat ctm, bool even_odd,
                               float r, float g, float b, float a, bp_blend_mode bm,
                               const uint8_t *clip_mask, int clip_y0, int clip_y1,
                               bp_surface *surf, int num_threads);
typedef struct { int lo, hi; } bp_clip_row;
bool bp_clip_shrink(const bp_path *path, bp_mat ctm, bool even_odd, uint8_t *mask,
                    bp_surface *surf, bp_clip_row *rows, const uint8_t *previous,
                    int *act_y0, int *act_y1);
typedef struct bp_clip_aa bp_clip_aa;
bp_clip_aa *bp_clip_aa_create(int w, int h);
bp_clip_aa *bp_clip_aa_create_from_mask(int w, int h, const uint8_t *mask);
void bp_clip_aa_destroy(bp_clip_aa *aa);
bool bp_clip_aa_shrink(const bp_path *path, bp_mat ctm, bool even_odd,
                       bp_surface *surf, bp_clip_aa *aa);
bool bp_clip_aa_shrink_rows(const bp_path *path, bp_mat ctm, bool even_odd,
                            bp_surface *surf, bp_clip_aa *aa, uint8_t *mask,
                            bp_clip_row *rows, const uint8_t *previous,
                            int *act_y0, int *act_y1, bool *aa_ok);
typedef struct bp_clip_batch_item {
    bp_path path;
    bp_mat ctm;
    bool even_odd;
    bool have_color;
    uint8_t prev_color[4];
    float prev_color_f[3];
    int raw_cn;
    double raw_mx, raw_my, raw_flat;
    double raw_c[32][6];
    bool pre_ellipse;
    double ell_cx, ell_cy, ell_rx, ell_ry;
} bp_clip_batch_item;
bool bp_clip_aa_shrink_batch(bp_clip_batch_item *items, int count,
                             bp_surface *surf, bp_clip_aa *aa, uint8_t *mask,
                             bp_clip_row *rows, int *act_y0, int *act_y1,
                             int num_threads, bool *aa_ok);
void bp_clip_aa_set_color(bp_clip_aa *aa, const float color[3]);
bool bp_clip_aa_get_color(const bp_clip_aa *aa, float color[3]);
void bp_clip_aa_init_rows(const bp_clip_aa *aa, bp_clip_row *rows, int *ay0, int *ay1);
void bp_clip_aa_finish(bp_clip_aa *aa, bp_surface *surf);
void bp_rast_clip_path(const bp_path *path, bp_mat ctm, bool even_odd,
                       uint8_t *clip_mask, int w, int h);
void bp_rast_clip_path_mt(const bp_path *path, bp_mat ctm, bool even_odd,
                          uint8_t *clip_mask, int w, int h, int num_threads);
void bp_rast_stroke_path(const bp_path *path, bp_mat ctm,
                         double line_width, int line_cap, int line_join, double miter_limit,
                         const double *dash_arr, int dash_len, double dash_phase,
                         float r, float g, float b, float a, bp_blend_mode bm,
                         const uint8_t *clip_mask, bp_surface *surf, int num_threads);
void bp_rast_dot_stroke(double ux, double uy, bp_mat ctm,
                        double line_width, int line_cap,
                        const double *dash_arr, int dash_len,
                        float r, float g, float b, float a, bp_blend_mode bm,
                        const uint8_t *clip_mask, bp_surface *surf, int num_threads);
void bp_rast_dot_stroke_many(const double *xy, int count, bp_mat ctm,
                             double line_width, int line_cap,
                             const double *dash_arr, int dash_len,
                             float r, float g, float b, float a, bp_blend_mode bm,
                             const uint8_t *clip_mask, bp_surface *surf, int num_threads);
bool bp_rast_seg_stroke_many(const double *xy4, int count, bp_mat ctm,
                             double line_width, int line_cap,
                             const double *dash_arr, int dash_len,
                             float r, float g, float b, float a, bp_blend_mode bm,
                             const uint8_t *clip_mask, bp_surface *surf, int num_threads);

/* Font & Text rendering */
bp_font_cache *bp_font_cache_create(const char *font_dir);
void bp_font_cache_trim(bp_font_cache *fc);
void bp_font_cache_destroy(bp_font_cache *fc);
void bp_rast_draw_text(bp_font_cache *fc, const char *base_font,
                       const uint8_t *bytes, size_t len,
                       bp_mat text_to_dev, double font_size,
                       float r, float g, float b, float a, bp_blend_mode bm,
                       const uint8_t *clip_mask, bp_surface *surf,
                       double *advance_out, bool floor_baseline);

/* bp_render.c */
int bp_exec_content_stream(bp_doc *doc, bp_arena *arena,
                           const uint8_t *stream_data, size_t stream_len,
                           const bp_val *resources, bp_mat base_ctm,
                           bp_surface *surf, int num_threads, int depth);

#endif /* BP_INTERNAL_H */
