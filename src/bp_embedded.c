/* SPDX-License-Identifier: AGPL-3.0-only */
/* Embedded font outline renderer. See bp_embedded.h for the contract. */
#include "bp_embedded.h"

#ifdef BP_HAVE_FREETYPE

#include <limits.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_CID_H

/* ============================================================================
 * Bounded glyph outline cache
 *
 * Every glyph draw resolves a real glyph index `gi` and needs its outline
 * flattened into line segments in font units before bp_rast_fill_path() maps it
 * to device space. Flattening happens at a tolerance of 0.25 px expressed in
 * font units ("flat"), so it depends on the zoom but not on the glyph position,
 * colour or clip. Repeated draws of the same glyph (normal text runs) used to
 * re-run FT_Load_Glyph(), FT_Outline_Decompose() and bp_path_cubic() every time.
 *
 * The cache keeps, per glyph index, the flattened bp_path together with the
 * tolerance it was flattened at:
 *   - a cached outline is reused whenever tol <= flat (with a 1e-9 relative
 *     slack so re-rotating at the same zoom stays a hit): it is at least as
 *     close to the true curve as this draw asks for, so quality never drops
 *     below an uncached draw (a zoom-out reuses a finer outline unchanged);
 *   - a draw needing a finer tolerance (zoom-in) re-flattens from FreeType once
 *     at exactly the requested tolerance and replaces the entry, producing the
 *     same geometry as an uncached draw at that zoom;
 *   - blank glyphs and glyphs that cannot produce an outline are remembered as
 *     such, so they skip FreeType as well.
 * The cache is per instance (one instance is used by one thread at a time),
 * allocated on first draw, has BP_EMBEDDED_CACHE_SETS * BP_EMBEDDED_CACHE_WAYS
 * set-associative LRU slots and never holds more than
 * BP_EMBEDDED_CACHE_MAX_BYTES of point data: a new entry takes the least
 * recently used way of its set, then evicts global LRU entries until the byte
 * budget holds, and an outline larger than the whole byte budget is drawn
 * without being retained. Misses are built in one reusable scratch path; the
 * store swaps buffers with the slot instead of copying, so a warm cache does
 * not allocate per glyph, and the scratch is released if it grows past
 * BP_EMBEDDED_SCRATCH_MAX_BYTES.
 * ========================================================================== */

#ifndef BP_EMBEDDED_CACHE_SETS
#define BP_EMBEDDED_CACHE_SETS 256
#endif
#ifndef BP_EMBEDDED_CACHE_WAYS
#define BP_EMBEDDED_CACHE_WAYS 4
#endif
#ifndef BP_EMBEDDED_CACHE_MAX_BYTES
#define BP_EMBEDDED_CACHE_MAX_BYTES ((size_t)4u * 1024u * 1024u)
#endif
#ifndef BP_EMBEDDED_SCRATCH_MAX_BYTES
#define BP_EMBEDDED_SCRATCH_MAX_BYTES ((size_t)256u * 1024u)
#endif

#define EMB_CACHE_SLOTS ((size_t)BP_EMBEDDED_CACHE_SETS * (size_t)BP_EMBEDDED_CACHE_WAYS)

_Static_assert(BP_EMBEDDED_CACHE_SETS > 0 &&
               (BP_EMBEDDED_CACHE_SETS & (BP_EMBEDDED_CACHE_SETS - 1)) == 0,
               "BP_EMBEDDED_CACHE_SETS must be a power of two");
_Static_assert(BP_EMBEDDED_CACHE_WAYS > 0, "BP_EMBEDDED_CACHE_WAYS must be positive");

enum {
    EMB_ENTRY_EMPTY = 0, /* slot unused */
    EMB_ENTRY_OUTLINE,   /* flattened outline in `path`, valid for tolerance `tol` */
    EMB_ENTRY_BLANK,     /* glyph resolved but has no outline (draw returns true) */
    EMB_ENTRY_FAIL       /* load/decompose failed (draw returns false) */
};

typedef struct emb_glyph_slot {
    bp_path path;    /* flattened outline in font units (EMB_ENTRY_OUTLINE only) */
    double tol;      /* font-unit flatness `path` was flattened with */
    uint64_t tick;   /* LRU stamp */
    uint32_t gid;    /* key: real glyph index in the face */
    uint8_t state;   /* EMB_ENTRY_* */
} emb_glyph_slot;

typedef struct emb_cid_pair {
    uint32_t cid;
    uint32_t gid;
} emb_cid_pair;

struct bp_embedded {
    FT_Library lib;
    FT_Face face;
    FT_CharMap unicode_cmap; /* Best Unicode charmap, or NULL if the face has none */
    FT_CharMap symbol_cmap;  /* Microsoft Symbol charmap, or NULL */

    /* CID-keyed CFF/OTF: the gid argument is a CID, mapped here to a glyph index. */
    bool cid_keyed;           /* face is CID-keyed: gid >= 0 means CID */
    bool cid_identity;        /* every CID equals its glyph index (no table needed) */
    uint32_t num_glyphs;      /* glyph count when cid_identity */
    emb_cid_pair *cid_map;    /* sorted by cid, unique; NULL when identity */
    uint32_t cid_count;

    /* Per-instance outline cache, slots allocated on first draw. */
    emb_glyph_slot *slots;    /* EMB_CACHE_SLOTS entries, or NULL */
    bool cache_off;           /* slot allocation failed: draw without caching */
    bp_path scratch;          /* reusable build buffer for cache misses */
    uint64_t clock;           /* LRU tick source */
    size_t cache_bytes;       /* point-data bytes currently owned by slots */
    size_t cache_entries;     /* occupied slots */
    uint64_t hits;            /* draws served by the cache */
    uint64_t misses;          /* draws that loaded the glyph through FreeType */
    uint64_t refines;         /* misses that re-flattened a cached outline finer */
    uint64_t evictions;       /* entries dropped to stay inside the bounds */
};

/* Bytes of point/subpath storage a path currently owns (its capacities). */
static size_t emb_path_bytes(const bp_path *p) {
    return (size_t)p->pt_cap * sizeof(bp_pt) + (size_t)p->sub_cap * sizeof(bp_subpath);
}

/* Capacity bp_path_grow_pts()/bp_path_grow_subs() would allocate for a path that
 * needs `pt_len` points and `sub_len` subpaths starting from no storage. */
static size_t emb_path_need_bytes(int pt_len, int sub_len) {
    size_t cap = 64;
    while (cap < (size_t)pt_len) cap = (cap >= 262144) ? cap + (cap >> 2) : cap * 2;
    size_t sub = 16;
    while (sub < (size_t)sub_len) sub *= 2;
    return cap * sizeof(bp_pt) + sub * sizeof(bp_subpath);
}

static size_t emb_set_of(uint32_t gid) {
    uint32_t h = gid * 2654435761u;
    h ^= h >> 15;
    return (size_t)h & ((size_t)BP_EMBEDDED_CACHE_SETS - 1u);
}

static bool emb_cache_ready(bp_embedded *f) {
    if (f->slots) return true;
    if (f->cache_off) return false;
    f->slots = (emb_glyph_slot *)calloc(EMB_CACHE_SLOTS, sizeof(*f->slots));
    if (!f->slots) {
        f->cache_off = true; /* keep drawing through the scratch path */
        return false;
    }
    return true;
}

static emb_glyph_slot *emb_cache_find(bp_embedded *f, uint32_t gid) {
    if (!f->slots) return NULL;
    size_t base = emb_set_of(gid) * (size_t)BP_EMBEDDED_CACHE_WAYS;
    for (int w = 0; w < BP_EMBEDDED_CACHE_WAYS; w++) {
        emb_glyph_slot *s = &f->slots[base + (size_t)w];
        if (s->state != EMB_ENTRY_EMPTY && s->gid == gid) return s;
    }
    return NULL;
}

/* Empties one slot: frees its outline buffers and removes it from the totals. */
static void emb_slot_clear(bp_embedded *f, emb_glyph_slot *s) {
    if (s->state == EMB_ENTRY_EMPTY) return;
    if (s->state == EMB_ENTRY_OUTLINE) {
        size_t b = emb_path_bytes(&s->path);
        f->cache_bytes = (f->cache_bytes >= b) ? f->cache_bytes - b : 0;
    }
    bp_path_free(&s->path);
    s->state = EMB_ENTRY_EMPTY;
    s->gid = 0;
    s->tol = 0.0;
    s->tick = 0;
    if (f->cache_entries > 0) f->cache_entries--;
}

/* An empty way if the set has one, otherwise the least recently used way. */
static emb_glyph_slot *emb_pick_victim(bp_embedded *f, size_t set) {
    size_t base = set * (size_t)BP_EMBEDDED_CACHE_WAYS;
    emb_glyph_slot *victim = NULL;
    for (int w = 0; w < BP_EMBEDDED_CACHE_WAYS; w++) {
        emb_glyph_slot *s = &f->slots[base + (size_t)w];
        if (s->state == EMB_ENTRY_EMPTY) return s;
        if (!victim || s->tick < victim->tick) victim = s;
    }
    return victim;
}

/* Drops least recently used outlines (never `protect`) until the byte budget holds. */
static void emb_cache_enforce_bytes(bp_embedded *f, const emb_glyph_slot *protect) {
    while (f->cache_bytes > BP_EMBEDDED_CACHE_MAX_BYTES) {
        emb_glyph_slot *victim = NULL;
        for (size_t i = 0; i < EMB_CACHE_SLOTS; i++) {
            emb_glyph_slot *s = &f->slots[i];
            if (s->state == EMB_ENTRY_OUTLINE && s != protect &&
                (!victim || s->tick < victim->tick))
                victim = s;
        }
        if (!victim) break;
        emb_slot_clear(f, victim);
        f->evictions++;
    }
}

/* Stores the outcome of a FreeType load for `gid`. The outline, when state is
 * EMB_ENTRY_OUTLINE, is in f->scratch (flattened at `tol`); it is moved into the
 * slot without copying, and the slot's previous buffers become the next scratch
 * so a busy cache performs no per-glyph allocations. `hit` is the existing entry
 * being refined (may be NULL for a plain miss). */
static void emb_cache_store(bp_embedded *f, uint32_t gid, uint8_t state, double tol,
                            emb_glyph_slot *hit) {
    if (!f->slots) return;
    emb_glyph_slot *dst = hit;
    if (!dst) {
        dst = emb_pick_victim(f, emb_set_of(gid));
        if (!dst) return;
    }
    if (state != EMB_ENTRY_OUTLINE) {
        /* Blank/unusable glyphs need no outline storage. */
        if (dst->state != EMB_ENTRY_EMPTY) {
            if (dst != hit) f->evictions++;
            emb_slot_clear(f, dst);
        }
        dst->state = state;
        dst->gid = gid;
        dst->tol = 0.0;
        dst->tick = ++f->clock;
        f->cache_entries++;
        return;
    }
    if (emb_path_need_bytes(f->scratch.pt_len, f->scratch.sub_len) > BP_EMBEDDED_CACHE_MAX_BYTES) {
        /* Too large to retain: leave other entries alone; a refine drops its
         * stale, coarser outline and the draw keeps using f->scratch. */
        if (dst == hit) emb_slot_clear(f, dst);
        return;
    }
    /* Recycle the target slot's buffers as the next scratch buffer. */
    if (dst->state != EMB_ENTRY_EMPTY) {
        if (dst->state == EMB_ENTRY_OUTLINE) {
            size_t oldb = emb_path_bytes(&dst->path);
            f->cache_bytes = (f->cache_bytes >= oldb) ? f->cache_bytes - oldb : 0;
        }
        if (dst != hit) f->evictions++;
        if (f->cache_entries > 0) f->cache_entries--;
    }
    bp_path tmp = dst->path;
    dst->path = f->scratch;
    f->scratch = tmp;
    size_t newb = emb_path_bytes(&dst->path);
    if (newb > BP_EMBEDDED_CACHE_MAX_BYTES) {
        /* Capacity rounding pushed this outline over the budget: drop it (the
         * slot's previous buffers stay in f->scratch and are reused). */
        bp_path_free(&dst->path);
        dst->state = EMB_ENTRY_EMPTY;
        dst->gid = 0;
        dst->tol = 0.0;
        dst->tick = 0;
        return;
    }
    dst->state = EMB_ENTRY_OUTLINE;
    dst->gid = gid;
    dst->tol = tol;
    dst->tick = ++f->clock;
    f->cache_bytes += newb;
    f->cache_entries++;
    emb_cache_enforce_bytes(f, dst);
}

/* ============================================================================
 * CID-keyed CFF/OTF support
 *
 * In a CID-keyed CFF the charstrings are indexed by glyph index while the PDF
 * selects glyphs by CID; the charset maps one to the other and need not be the
 * identity (Adobe-Identity only means the ROS, not that CID == GID). FreeType
 * reports such faces through FT_Get_CID_Is_Internally_CID_Keyed() (working for
 * raw CIDFontType0C and for CID-keyed CFF wrapped in OpenType, where
 * FT_IS_CID_KEYED() alone is false) and exposes the mapping only as glyph index
 * -> CID via FT_Get_CID_From_Glyph_Index(). The inverse table used here is built
 * once at open time by walking every glyph index through that FreeType call and
 * sorting the pairs by CID. Faces whose CIDs equal their glyph indices (common
 * for CJK OpenType collections) need no table. Non-CID faces (TrueType,
 * name-keyed CFF, Type 1) keep plain glyph-index semantics.
 * ========================================================================== */

static int emb_cid_pair_cmp(const void *a, const void *b) {
    const emb_cid_pair *pa = (const emb_cid_pair *)a;
    const emb_cid_pair *pb = (const emb_cid_pair *)b;
    if (pa->cid < pb->cid) return -1;
    if (pa->cid > pb->cid) return 1;
    if (pa->gid < pb->gid) return -1;
    if (pa->gid > pb->gid) return 1;
    return 0;
}

/* Classifies the face and builds the CID -> glyph index table when needed.
 * Returns false only when the table is required and cannot be allocated. */
static bool emb_init_cid(bp_embedded *f) {
    FT_Face face = f->face;
    FT_Bool is_cid = 0;
    if (FT_Get_CID_Is_Internally_CID_Keyed(face, &is_cid) != 0)
        is_cid = FT_IS_CID_KEYED(face) ? 1 : 0;
    if (!is_cid) return true; /* not CID-keyed: gid is a glyph index */

    long n = face->num_glyphs;
    if (n <= 0) {
        f->cid_keyed = true;
        f->cid_identity = true;
        f->num_glyphs = 0; /* nothing resolves */
        return true;
    }
    bool identity = true;
    for (long g = 0; g < n; g++) {
        FT_UInt cid = 0;
        if (FT_Get_CID_From_Glyph_Index(face, (FT_UInt)g, &cid) != 0)
            return true; /* API unusable on this face: keep glyph-index semantics */
        if ((long)cid != g) {
            identity = false;
            break;
        }
    }
    f->cid_keyed = true;
    f->cid_identity = identity;
    f->num_glyphs = (uint32_t)n;
    if (identity) return true;

    emb_cid_pair *map = (emb_cid_pair *)malloc((size_t)n * sizeof(*map));
    if (!map) return false;
    size_t count = 0;
    for (long g = 0; g < n; g++) {
        FT_UInt cid = 0;
        if (FT_Get_CID_From_Glyph_Index(face, (FT_UInt)g, &cid) != 0) {
            free(map);
            f->cid_keyed = false;
            f->cid_identity = false;
            f->num_glyphs = 0;
            return true;
        }
        map[count].cid = (uint32_t)cid;
        map[count].gid = (uint32_t)g;
        count++;
    }
    qsort(map, count, sizeof(*map), emb_cid_pair_cmp);
    size_t out = 0;
    for (size_t i = 0; i < count; i++) {
        if (out > 0 && map[out - 1].cid == map[i].cid) continue; /* lowest gid wins */
        map[out++] = map[i];
    }
    f->cid_map = map;
    f->cid_count = (uint32_t)out;
    return true;
}

static bool emb_lookup_cid(const bp_embedded *f, uint32_t cid, FT_UInt *gid) {
    if (!f->cid_keyed) return false;
    if (f->cid_identity) {
        if (cid >= f->num_glyphs) return false;
        *gid = (FT_UInt)cid;
        return true;
    }
    uint32_t lo = 0, hi = f->cid_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t c = f->cid_map[mid].cid;
        if (c < cid) lo = mid + 1;
        else if (c > cid) hi = mid;
        else {
            *gid = (FT_UInt)f->cid_map[mid].gid;
            return true;
        }
    }
    return false;
}

bp_embedded *bp_embedded_open(const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > (size_t)LONG_MAX) return NULL;
    bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    if (FT_Init_FreeType(&f->lib) != 0) {
        free(f);
        return NULL;
    }
    if (FT_New_Memory_Face(f->lib, (const FT_Byte *)data, (FT_Long)len, 0, &f->face) != 0) {
        FT_Done_FreeType(f->lib);
        free(f);
        return NULL;
    }
    /* Prefer the Unicode charmap; otherwise keep FreeType's default choice. */
    if (FT_Select_Charmap(f->face, FT_ENCODING_UNICODE) == 0) f->unicode_cmap = f->face->charmap;
    for (FT_Int i = 0; i < f->face->num_charmaps; i++) {
        FT_CharMap cm = f->face->charmaps[i];
        if (cm && cm->encoding == FT_ENCODING_MS_SYMBOL) {
            f->symbol_cmap = cm;
            break;
        }
    }
    if (!emb_init_cid(f)) {
        /* CID-keyed face whose table could not be allocated: refuse the face
         * rather than silently drawing glyph indices for CIDs. */
        FT_Done_Face(f->face);
        FT_Done_FreeType(f->lib);
        free(f);
        return NULL;
    }
    return f;
}

void bp_embedded_close(bp_embedded *f) {
    if (!f) return;
    if (f->slots) {
        for (size_t i = 0; i < EMB_CACHE_SLOTS; i++) bp_path_free(&f->slots[i].path);
        free(f->slots);
    }
    bp_path_free(&f->scratch);
    free(f->cid_map);
    if (f->face) FT_Done_Face(f->face);
    if (f->lib) FT_Done_FreeType(f->lib);
    free(f);
}

/* Simple-font code lookup: Unicode, then raw code, then symbolic (0xF000 + code). */
static FT_UInt embedded_lookup(bp_embedded *f, uint32_t unicode, unsigned code) {
    FT_Face face = f->face;
    FT_UInt gi = 0;
    if (f->unicode_cmap && unicode != 0 && unicode <= 0x10FFFFu) {
        if (face->charmap != f->unicode_cmap) FT_Set_Charmap(face, f->unicode_cmap);
        gi = FT_Get_Char_Index(face, (FT_ULong)unicode);
        if (gi) return gi;
    }
    if (code != 0) {
        gi = FT_Get_Char_Index(face, (FT_ULong)code);
        if (gi) return gi;
    }
    if (f->symbol_cmap && code <= 0xFFu) {
        if (face->charmap != f->symbol_cmap) FT_Set_Charmap(face, f->symbol_cmap);
        gi = FT_Get_Char_Index(face, 0xF000ul + (FT_ULong)code);
    }
    return gi;
}

/* FT_Outline_Decompose sinks: unscaled vertices stay in font units; the raster
 * matrix is em_to_dev scaled by 1/units_per_EM, so every point lands at the same
 * device position as transforming the em-normalised outline by em_to_dev. */
typedef struct emb_outline_ctx {
    bp_path *path;
    double flat; /* cubic flatness tolerance in font units */
} emb_outline_ctx;

static int emb_move_to(const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path_move(c->path, (double)to->x, (double)to->y);
    return 0;
}

static int emb_line_to(const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path_line(c->path, (double)to->x, (double)to->y);
    return 0;
}

static int emb_conic_to(const FT_Vector *control, const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path *p = c->path;
    double tx = (double)to->x, ty = (double)to->y;
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, tx, ty);
        return 0;
    }
    /* Exact quadratic -> cubic elevation, as in the stb_truetype giant-glyph path. */
    double cx = (double)control->x, cy = (double)control->y;
    double x0 = p->cur_x, y0 = p->cur_y;
    bp_path_cubic(p,
                  x0 + (2.0 / 3.0) * (cx - x0), y0 + (2.0 / 3.0) * (cy - y0),
                  tx + (2.0 / 3.0) * (cx - tx), ty + (2.0 / 3.0) * (cy - ty),
                  tx, ty, c->flat);
    return 0;
}

static int emb_cubic_to(const FT_Vector *c1, const FT_Vector *c2, const FT_Vector *to, void *user) {
    const emb_outline_ctx *c = (const emb_outline_ctx *)user;
    bp_path *p = c->path;
    double tx = (double)to->x, ty = (double)to->y;
    if (!p->has_cur || p->sub_len == 0) {
        bp_path_move(p, tx, ty);
        return 0;
    }
    bp_path_cubic(p, (double)c1->x, (double)c1->y,
                  (double)c2->x, (double)c2->y, tx, ty, c->flat);
    return 0;
}

/* Resolves one glyph and makes its flattened outline available to both the
 * fill path (bp_embedded_draw) and the outline accessor (bp_embedded_outline).
 * Returns 1 with *out_path in font units and *out_upem set, 0 for a blank glyph,
 * -1 for an invalid glyph or load failure. `em_to_dev` sets the flatness only. */
static int emb_get_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                           bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    if (out_path) *out_path = NULL;
    if (out_upem) *out_upem = 1000.0;
    if (!f || !f->face) return -1;
    FT_Face face = f->face;

    FT_UInt gi;
    if (gid < 0) {
        gi = embedded_lookup(f, unicode, code);
        if (gi == 0) return -1;
    } else if (f->cid_keyed) {
        /* CID-keyed CFF/OTF: the argument is a CID; map it through the charset. */
        if (!emb_lookup_cid(f, (uint32_t)gid, &gi)) return -1;
    } else {
        if ((FT_UInt)gid >= (FT_UInt)face->num_glyphs) return -1;
        gi = (FT_UInt)gid;
    }

    double upem = face->units_per_EM ? (double)face->units_per_EM : 1000.0;
    if (out_upem) *out_upem = upem;
    /* Font units -> em -> device. Vertices stay unscaled for the rasterizer. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / upem, 0.0, 0.0, 1.0 / upem, 0.0, 0.0}, em_to_dev);
    double dev_scale = bp_mat_scale(ctm); /* device units per font unit */
    double flat = (dev_scale > 1e-9) ? 0.25 / dev_scale : 0.25; /* ~0.25 px in font units */
    if (flat < 1e-3) flat = 1e-3;

    bool cache_ok = emb_cache_ready(f);
    emb_glyph_slot *hit = cache_ok ? emb_cache_find(f, (uint32_t)gi) : NULL;
    if (hit) {
        hit->tick = ++f->clock;
        if (hit->state == EMB_ENTRY_BLANK) {
            f->hits++;
            return 0;
        }
        if (hit->state == EMB_ENTRY_FAIL) {
            f->hits++;
            return -1;
        }
        /* Reuse only an outline flattened at least as finely as this draw needs:
         * tol <= flat means the cached deviation is within this zoom's budget.
         * The 1e-9 relative slack keeps equal zooms reached through different
         * matrices (e.g. pure rotation) from re-flattening over a rounding ulp. */
        if (hit->tol <= flat * (1.0 + 1e-9)) {
            f->hits++;
            if (out_path) *out_path = &hit->path;
            return 1;
        }
        f->refines++; /* finer zoom than the cached flattening: rebuild below */
    }
    f->misses++;

    /* Unscaled, unhinted outline in integer font units; the matrix does all scaling.
     * Built in the reusable scratch path and then stored in the cache. */
    bp_path_reset(&f->scratch);
    uint8_t state;
    int result;
    if (FT_Load_Glyph(face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0) {
        state = EMB_ENTRY_FAIL;
        result = -1;
    } else if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
        state = EMB_ENTRY_FAIL;
        result = -1;
    } else {
        FT_Outline *ol = &face->glyph->outline;
        if (ol->n_contours <= 0 || ol->n_points <= 0) {
            state = EMB_ENTRY_BLANK; /* blank glyph, e.g. space */
            result = 0;
        } else {
            emb_outline_ctx ctx = {&f->scratch, flat};
            FT_Outline_Funcs funcs;
            funcs.move_to = emb_move_to;
            funcs.line_to = emb_line_to;
            funcs.conic_to = emb_conic_to;
            funcs.cubic_to = emb_cubic_to;
            funcs.shift = 0;
            funcs.delta = 0;
            int err = FT_Outline_Decompose(ol, &funcs, &ctx);
            if (err != 0) {
                state = EMB_ENTRY_FAIL;
                result = -1;
            } else if (f->scratch.sub_len == 0 || f->scratch.pt_len == 0) {
                state = EMB_ENTRY_BLANK;
                result = 0;
            } else {
                state = EMB_ENTRY_OUTLINE;
                result = 1;
            }
        }
    }
    /* Keep the expected extent before the store: emb_cache_store() swaps the
     * scratch buffers with the chosen slot when it retains the outline. */
    int want_pt = f->scratch.pt_len, want_sub = f->scratch.sub_len;
    emb_cache_store(f, (uint32_t)gi, state, flat, hit);
    if (result == 1 && out_path) {
        emb_glyph_slot *stored = emb_cache_find(f, (uint32_t)gi);
        if (stored && stored->state == EMB_ENTRY_OUTLINE && stored->tol == flat &&
            stored->path.pt_len == want_pt && stored->path.sub_len == want_sub)
            *out_path = &stored->path;
        else
            *out_path = &f->scratch; /* not retained: the outline is still here */
    }
    return result;
}

int bp_embedded_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                        bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    return emb_get_outline(f, gid, unicode, code, em_to_dev, out_path, out_upem);
}

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    if (!f || !f->face || !surf || surf->w <= 0 || surf->h <= 0) return false;
    const bp_path *ol = NULL;
    double upem = 1000.0;
    int result = emb_get_outline(f, gid, unicode, code, em_to_dev, &ol, &upem);
    if (result <= 0) return result == 0;
    if (!ol || upem <= 0.0) return false;
    /* Vertices stay unscaled in font units for the rasterizer. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / upem, 0.0, 0.0, 1.0 / upem, 0.0, 0.0}, em_to_dev);
    bp_rast_fill_path(ol, ctm, false, r, g, b, a, bm, clip, surf, 1);
    if (ol == &f->scratch && emb_path_bytes(&f->scratch) > BP_EMBEDDED_SCRATCH_MAX_BYTES)
        bp_path_free(&f->scratch);
    return true;
}


bool bp_embedded_is_cid_keyed(const bp_embedded *f) {
    return f && f->cid_keyed;
}

bool bp_embedded_cid_to_gid(const bp_embedded *f, uint32_t cid, uint32_t *gid) {
    if (!f || !f->face || !f->cid_keyed) return false;
    FT_UInt g = 0;
    if (!emb_lookup_cid(f, cid, &g)) return false;
    if (gid) *gid = (uint32_t)g;
    return true;
}

bool bp_embedded_get_stats(const bp_embedded *f, bp_embedded_cache_stats *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!f) return false;
    out->hits = f->hits;
    out->misses = f->misses;
    out->refines = f->refines;
    out->evictions = f->evictions;
    out->entries = f->cache_entries;
    out->bytes = f->cache_bytes;
    out->max_entries = EMB_CACHE_SLOTS;
    out->max_bytes = BP_EMBEDDED_CACHE_MAX_BYTES;
    return true;
}

#else /* !BP_HAVE_FREETYPE: no-op stubs */

bp_embedded *bp_embedded_open(const uint8_t *data, size_t len) {
    (void)data;
    (void)len;
    return NULL;
}

void bp_embedded_close(bp_embedded *f) {
    (void)f;
}

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    (void)f; (void)gid; (void)unicode; (void)code; (void)em_to_dev;
    (void)r; (void)g; (void)b; (void)a; (void)bm; (void)clip; (void)surf;
    return false;
}

int bp_embedded_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                        bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    (void)f; (void)gid; (void)unicode; (void)code; (void)em_to_dev;
    if (out_path) *out_path = NULL;
    if (out_upem) *out_upem = 1000.0;
    return -1;
}

bool bp_embedded_is_cid_keyed(const bp_embedded *f) {
    (void)f;
    return false;
}

bool bp_embedded_cid_to_gid(const bp_embedded *f, uint32_t cid, uint32_t *gid) {
    (void)f; (void)cid; (void)gid;
    return false;
}

bool bp_embedded_get_stats(const bp_embedded *f, bp_embedded_cache_stats *out) {
    (void)f;
    if (out) memset(out, 0, sizeof(*out));
    return false;
}

#endif /* BP_HAVE_FREETYPE */
