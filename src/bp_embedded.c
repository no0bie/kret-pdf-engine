/* SPDX-License-Identifier: AGPL-3.0-only */
/* Embedded font outline renderer. See bp_embedded.h for the contract. */
#include "bp_embedded.h"

/* Outline flattening tolerance, in font units, for an em drawn at `dev_scale`
 * device pixels per font unit. A quarter pixel is invisible on normal text,
 * but a tiny glyph (a 1 px em, say) is only a few times that: its curves
 * would collapse onto their chords and lose their ink. Below an 8 px em keep
 * the tolerance at 1/32 of the em (never under 0.01 px). */
static inline double emb_flat_tol(double dev_scale, double upem) {
    double tol_px = 0.25;
    double em_px = dev_scale * (upem > 0.0 ? upem : 1000.0);
    if (em_px < 8.0) {
        tol_px = em_px / 32.0;
        if (tol_px < 0.01) tol_px = 0.01;
    }
    double flat = dev_scale > 1e-9 ? tol_px / dev_scale : 0.25;
    if (flat < 1e-3) flat = 1e-3;
    return flat;
}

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

/* Compact scanline edge / crossing records for the glyph fast fill below.
 * Layout matches the generic rasterizer records in bp_rast.c exactly. */
typedef struct emb_edge {
    float ymin;
    float ymax_s; /* sign carries the winding direction */
    float x0;
    float dx_dy;
} emb_edge;

typedef struct emb_act_x {
    float x;
    int8_t dir;
} emb_act_x;

struct bp_embedded {
    FT_Library lib;
    FT_Face face;
    uint8_t *repaired_data;  /* owned copy when a malformed PFB stream was repaired */
    FT_CharMap unicode_cmap; /* Best Unicode charmap, or NULL if the face has none */
    FT_CharMap symbol_cmap;  /* Microsoft Symbol charmap, or NULL */
    FT_CharMap custom_cmap;  /* Adobe Custom charmap: character codes to glyphs in the
                              * font's own encoding, or NULL */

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

    /* Reusable scratch for the glyph fill fast path (see emb_fill_glyph). */
    float *rast_cov;          /* w zeroed coverage accumulators, or NULL */
    int rast_cov_cap;         /* allocated length of rast_cov */
    int *rast_act;            /* active edge indices per sub-scanline (4 x 512) */
    emb_act_x *rast_xs;       /* crossings for the 4 sub-scanlines (4 x 512) */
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
    return bp_embedded_open_index(data, len, 0);
}

bp_embedded *bp_embedded_open_index(const uint8_t *data, size_t len, int face_index) {
    if (!data || len == 0 || len > (size_t)LONG_MAX || face_index < 0) return NULL;
    bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    if (FT_Init_FreeType(&f->lib) != 0) {
        free(f);
        return NULL;
    }
    if (FT_New_Memory_Face(f->lib, (const FT_Byte *)data, (FT_Long)len, (FT_Long)face_index, &f->face) != 0) {
        /* Some real-world Type 1 PFB streams end with a zero-length segment
         * (80 01 00 00 00 00) followed by raw ASCII zeros instead of 80 03.
         * Repair by keeping the valid PFB prefix and appending 80 03 (EOF). */
        bool loaded = false;
        if (face_index == 0 && len >= 12 && data[0] == 0x80 && (data[1] == 1 || data[1] == 2)) {
            size_t pos = 0, valid_end = 0;
            int nsegs = 0;
            while (pos + 6 <= len && data[pos] == 0x80 && (data[pos + 1] == 1 || data[pos + 1] == 2)) {
                uint32_t slen = (uint32_t)data[pos + 2] | ((uint32_t)data[pos + 3] << 8) |
                                ((uint32_t)data[pos + 4] << 16) | ((uint32_t)data[pos + 5] << 24);
                if (slen == 0 || pos + 6 + (size_t)slen > len) break;
                pos += 6 + (size_t)slen;
                valid_end = pos;
                nsegs++;
            }
            if (nsegs >= 2 && valid_end > 0 && valid_end < len) {
                uint8_t *rep = (uint8_t *)malloc(valid_end + 2);
                if (rep) {
                    memcpy(rep, data, valid_end);
                    rep[valid_end] = 0x80;
                    rep[valid_end + 1] = 0x03;
                    if (FT_New_Memory_Face(f->lib, (const FT_Byte *)rep, (FT_Long)(valid_end + 2), 0, &f->face) == 0) {
                        f->repaired_data = rep;
                        loaded = true;
                    } else {
                        free(rep);
                    }
                }
            }
        }
        if (!loaded) {
            FT_Done_FreeType(f->lib);
            free(f);
            return NULL;
        }
    }
    /* Prefer the Unicode charmap; otherwise keep FreeType's default choice. */
    if (FT_Select_Charmap(f->face, FT_ENCODING_UNICODE) == 0) f->unicode_cmap = f->face->charmap;
    for (FT_Int i = 0; i < f->face->num_charmaps; i++) {
        FT_CharMap cm = f->face->charmaps[i];
        if (!cm) continue;
        if (cm->encoding == FT_ENCODING_MS_SYMBOL && !f->symbol_cmap) f->symbol_cmap = cm;
        if (cm->encoding == FT_ENCODING_ADOBE_CUSTOM && !f->custom_cmap) f->custom_cmap = cm;
    }
    if (!f->custom_cmap) {
        for (FT_Int i = 0; i < f->face->num_charmaps; i++) {
            FT_CharMap cm = f->face->charmaps[i];
            if (cm && cm->encoding == FT_ENCODING_APPLE_ROMAN) {
                f->custom_cmap = cm;
                break;
            }
        }
    }
    if (!f->face->charmap && f->face->num_charmaps > 0) {
        FT_Set_Charmap(f->face, f->face->charmaps[0]);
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
    free(f->rast_cov);
    free(f->rast_act);
    free(f->rast_xs);
    free(f->cid_map);
    if (f->face) FT_Done_Face(f->face);
    free(f->repaired_data);
    if (f->lib) FT_Done_FreeType(f->lib);
    free(f);
}

/* Simple-font code lookup: Unicode, then raw code, then symbolic (0xF000 + code).
 *
 * Raw code is looked up first through the active charmap (unchanged behaviour)
 * and then through the face's Adobe Custom charmap.  A font that has both a
 * Unicode charmap (possibly synthesised from glyph names, and therefore
 * incomplete) and an Adobe Custom charmap addresses its glyphs by character
 * code in the latter: TeX's CMEX10, for example, has no Unicode charmap entries
 * for its bracket pieces (U+23A1..U+23A6) but code 0x32..0x37 reaches them
 * through Adobe Custom.  Code 0 is a real character code too: CMEX10 reaches
 * parenleftbig/parenrightbig and CMSY10 reaches minus through code 0, often
 * with a /ToUnicode placeholder (U+FFFD) that makes the Unicode lookup miss,
 * so the raw-code step must not skip it. */
static FT_UInt embedded_lookup(bp_embedded *f, uint32_t unicode, unsigned code) {
    FT_Face face = f->face;
    FT_UInt gi = 0;
    if (f->unicode_cmap && unicode != 0 && unicode <= 0x10FFFFu) {
        if (face->charmap != f->unicode_cmap) FT_Set_Charmap(face, f->unicode_cmap);
        gi = FT_Get_Char_Index(face, (FT_ULong)unicode);
        if (gi) return gi;
    }
    gi = FT_Get_Char_Index(face, (FT_ULong)code);
    if (gi) return gi;
    if (f->custom_cmap) {
        if (face->charmap != f->custom_cmap) FT_Set_Charmap(face, f->custom_cmap);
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
    double flat = emb_flat_tol(dev_scale, upem);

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

bool bp_embedded_advance(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                         double *out_adv_1000) {
    if (!f || !f->face || !out_adv_1000) return false;
    FT_Face face = f->face;
    FT_UInt gi;
    if (gid < 0) {
        gi = embedded_lookup(f, unicode, code);
        if (gi == 0) return false;
    } else if (f->cid_keyed) {
        if (!emb_lookup_cid(f, (uint32_t)gid, &gi)) return false;
    } else {
        if ((FT_UInt)gid >= (FT_UInt)face->num_glyphs) return false;
        gi = (FT_UInt)gid;
    }
    if (FT_Load_Glyph(face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0)
        return false;
    double upem = face->units_per_EM ? (double)face->units_per_EM : 1000.0;
    *out_adv_1000 = (double)face->glyph->metrics.horiAdvance * (1000.0 / upem);
    return true;
}


/* ============================================================================
 * Small-glyph fill fast path
 *
 * One filled glyph outline is a small, single-band, non-zero-winding path.
 * The generic bp_rast_fill_path() handles every paint operation, so for each
 * glyph it allocates per-call buffers, sorts edges with qsort and carries the
 * general branches (bands, threads, even-odd, left prefix sums, clip masks).
 * Text pages pay that overhead thousands of times, so glyph fills that meet
 * the narrow conditions below run this equivalent rasterizer instead.  It
 * performs the same arithmetic in the same order on the same page
 * coordinates, writing the same pixels; anything unusual returns false and
 * the caller falls back to bp_rast_fill_path().
 * ========================================================================== */

static inline float emb_edge_ymax(const emb_edge *e) {
    return fabsf(e->ymax_s);
}

static inline int8_t emb_edge_dir(const emb_edge *e) {
    return (e->ymax_s >= 0.0f) ? 1 : -1;
}

static inline void emb_sort_act_x(emb_act_x *arr, int n) {
    for (int i = 1; i < n; i++) {
        emb_act_x key = arr[i];
        int j = i - 1;
        while (j >= 0 && arr[j].x > key.x) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

static int emb_cmp_act_x_qsort(const void *a, const void *b) {
    const emb_act_x *pa = (const emb_act_x *)a;
    const emb_act_x *pb = (const emb_act_x *)b;
    if (pa->x < pb->x) return -1;
    if (pa->x > pb->x) return 1;
    return 0;
}

/* Same result as composite_straight_px_u8() for a normal blend. */
static inline void emb_composite_u8_normal(uint8_t *dst, float sr, float sg, float sb,
                                           float sa) {
    if (sa <= 1e-7f) return;
    if (sa > 1.0f) sa = 1.0f;

    if (sa >= 0.9999f) {
        dst[0] = bp_f32_to_u8(sr);
        dst[1] = bp_f32_to_u8(sg);
        dst[2] = bp_f32_to_u8(sb);
        dst[3] = 255u;
        return;
    }
    uint8_t ba8 = dst[3];
    if (ba8 == 255u) {
        float inv = 1.0f - sa;
        float sa255 = sa * 255.0f;
        float r = sr * sa255 + (float)dst[0] * inv + 0.5f;
        float g = sg * sa255 + (float)dst[1] * inv + 0.5f;
        float b = sb * sa255 + (float)dst[2] * inv + 0.5f;
        dst[0] = r <= 0.0f ? 0u : (r >= 255.0f ? 255u : (uint8_t)r);
        dst[1] = g <= 0.0f ? 0u : (g >= 255.0f ? 255u : (uint8_t)g);
        dst[2] = b <= 0.0f ? 0u : (b >= 255.0f ? 255u : (uint8_t)b);
        return;
    }
    if (ba8 == 0u) {
        dst[0] = bp_f32_to_u8(sr);
        dst[1] = bp_f32_to_u8(sg);
        dst[2] = bp_f32_to_u8(sb);
        dst[3] = bp_f32_to_u8(sa);
        return;
    }
    if (sa >= 0.9999f) {
        dst[0] = bp_f32_to_u8(sr);
        dst[1] = bp_f32_to_u8(sg);
        dst[2] = bp_f32_to_u8(sb);
        dst[3] = 255u;
        return;
    }
    const float inv255 = 1.0f / 255.0f;
    float tmp[4] = {
        (float)dst[0] * inv255,
        (float)dst[1] * inv255,
        (float)dst[2] * inv255,
        (float)dst[3] * inv255
    };
    float ba = tmp[3];
    float ar = sa + ba * (1.0f - sa);
    if (ar > 1e-7f) {
        float inv_ar = 1.0f / ar;
        float bw = ba * (1.0f - sa);
        tmp[0] = (tmp[0] * bw + sr * sa) * inv_ar;
        tmp[1] = (tmp[1] * bw + sg * sa) * inv_ar;
        tmp[2] = (tmp[2] * bw + sb * sa) * inv_ar;
        tmp[3] = ar;
    }
    dst[0] = bp_f32_to_u8(tmp[0]);
    dst[1] = bp_f32_to_u8(tmp[1]);
    dst[2] = bp_f32_to_u8(tmp[2]);
    dst[3] = bp_f32_to_u8(tmp[3]);
}

/* Adds one inside span to the row coverage accumulators: the exact update the
 * generic scanline worker performs when winding leaves the inside, with the
 * last-span case (sx1 = w) expressed by the same code. */
static inline void emb_add_span(float *row_cov, int w, int *min_tx, int *max_tx,
                                double sx0raw, double sx1raw) {
    double sx0 = sx0raw < 0.0 ? 0.0 : sx0raw;
    double sx1 = sx1raw > (double)w ? (double)w : sx1raw;
    if (sx1 > sx0) {
        int ix0 = (int)floor(sx0);
        int ix1 = (int)floor(sx1);
        if (ix0 < *min_tx) *min_tx = ix0;
        int clamp_x1 = ix1 < w ? ix1 : (w - 1);
        if (clamp_x1 > *max_tx) *max_tx = clamp_x1;

        if (ix0 == ix1) {
            if (ix0 >= 0 && ix0 < w) {
                row_cov[ix0] += (float)(sx1 - sx0);
            }
        } else {
            if (ix0 >= 0 && ix0 < w) {
                row_cov[ix0] += (float)((double)(ix0 + 1) - sx0);
            }
            int end_full = ix1 < w ? ix1 : w;
            for (int px = ix0 + 1; px < end_full; px++) {
                row_cov[px] += 1.0f;
            }
            if (ix1 >= 0 && ix1 < w) {
                row_cov[ix1] += (float)(sx1 - (double)ix1);
            }
        }
    }
}

/* Fills one glyph outline in the common case (single band, non-zero winding,
 * normal blend, direct straight RGBA8 surface). Returns true when the fill was
 * handled, including no-ops; false asks the caller to run the generic path. */
static bool emb_fill_glyph(bp_embedded *f, const bp_path *path, bp_mat ctm,
                           float r, float g, float b, float a, bp_blend_mode bm,
                           const uint8_t *clip, bp_surface *surf) {
    if (!f || !path || path->sub_len <= 0 || !surf) return false;
    if (surf->w <= 0 || surf->h <= 0) return false;
    if (a <= 1e-7f) return true; /* the generic entry returns without drawing */
    if (!surf->rgba8_direct || surf->rgba || surf->premul) return false;
    if (bm != BP_BM_NORMAL) return false;
    /* The generic path has two special cases these sizes would enter:
     * multi-band extraction for giant paths and the thin-stroke rasterizer
     * for paths with 128+ subpaths. */
    int max_edges = path->pt_len + path->sub_len;
    if (path->pt_len >= 200000 || path->sub_len >= 128) return false;
    if (max_edges <= 0 || max_edges > 512) return false;

    if (surf->sbatch) bp_surface_flush_sbatch(surf, 1);

    int w = surf->w, h = surf->h;

    /* The generic single-subpath fast path takes over when the device box is
     * at most 1.2 px on both axes; leave those glyphs to it. */
    if (path->sub_len == 1) {
        int cnt0 = BP_SUB_COUNT(&path->subs[0]);
        if (cnt0 >= 3 && cnt0 <= 16) {
            double minx = 1e300, miny = 1e300, maxx = -1e300, maxy = -1e300;
            for (int i = 0; i < cnt0; i++) {
                bp_pt sp = path->pts[path->subs[0].start + i];
                double dx, dy;
                bp_mat_apply(ctm, sp.x, sp.y, &dx, &dy);
                if (dx < minx) minx = dx;
                if (dx > maxx) maxx = dx;
                if (dy < miny) miny = dy;
                if (dy > maxy) maxy = dy;
            }
            if (maxx - minx <= 1.2 && maxy - miny <= 1.2) return false;
        }
    }

    /* Edge extraction: same clipping, horizontal culling and edge fields as
     * build_clipped_edges_band() with a single band spanning the surface. */
    emb_edge edges[512];
    int ne = 0;
    double cy0 = 0.0, cy1 = (double)h;
    double dw = (double)w;
    double global_ymin = cy1, global_ymax = cy0;

    for (int si = 0; si < path->sub_len; si++) {
        const bp_subpath *sub = &path->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt < 2) continue;

        bp_pt sp0 = path->pts[sub->start];
        double first_x = ctm.a * sp0.x + ctm.c * sp0.y + ctm.e;
        double first_y = ctm.b * sp0.x + ctm.d * sp0.y + ctm.f;
        double p0x = first_x, p0y = first_y;

        for (int i = 0; i < cnt; i++) {
            double p1x, p1y;
            if (i + 1 == cnt) {
                p1x = first_x;
                p1y = first_y;
            } else {
                bp_pt sp1 = path->pts[sub->start + i + 1];
                p1x = ctm.a * sp1.x + ctm.c * sp1.y + ctm.e;
                p1y = ctm.b * sp1.x + ctm.d * sp1.y + ctm.f;
            }
            if (fabs(p0y - p1y) >= 1e-12) {
                double ymin, ymax, x0, x1;
                int8_t dir;
                if (p0y < p1y) {
                    ymin = p0y; ymax = p1y; x0 = p0x; x1 = p1x; dir = 1;
                } else {
                    ymin = p1y; ymax = p0y; x0 = p1x; x1 = p0x; dir = -1;
                }
                if (ymax > cy0 && ymin < cy1) {
                    double dx_dy = (x1 - x0) / (ymax - ymin);
                    if (ymin < cy0) {
                        x0 += (cy0 - ymin) * dx_dy;
                        ymin = cy0;
                    }
                    double x_end = x1;
                    if (ymax > cy1) {
                        x_end = x0 + (cy1 - ymin) * dx_dy;
                        ymax = cy1;
                    }
                    if (ymin < ymax) {
                        if (x0 >= dw && x_end >= dw) {
                            /* strictly right of the surface: no contribution */
                        } else if (x0 <= 0.0 && x_end <= 0.0) {
                            /* The generic path folds left-of-surface edges into
                             * a sub-scanline prefix sum; use it for those. */
                            return false;
                        } else {
                            float ym_s = (dir > 0) ? (float)ymax : -(float)ymax;
                            edges[ne++] = (emb_edge){(float)ymin, ym_s, (float)x0, (float)dx_dy};
                            if (ymin < global_ymin) global_ymin = ymin;
                            if (ymax > global_ymax) global_ymax = ymax;
                        }
                    }
                }
            }
            p0x = p1x;
            p0y = p1y;
        }
    }
    if (ne == 0) return true;

    int y0 = (int)floor(global_ymin);
    int y1 = (int)ceil(global_ymax);
    if (y0 < 0) y0 = 0;
    if (y1 > h) y1 = h;
    if (y0 >= y1) return true;
    int bh = y1 - y0;

    /* Stable sort by ymin, matching the generic qsort of edges (glibc's
     * merge sort keeps the original order of equal keys). A glyph's edges
     * span few rows, so scatter them into destination-row buckets and sort
     * each small bucket by exact ymin: same order, linear passes. */
    emb_edge sorted[512];
    emb_edge *se = edges;
    if (ne > 1) {
        if (bh <= 1024) {
            int cnt[1025];
            int start[1026];
            int fill[1025];
            for (int r = 0; r < bh; r++) cnt[r] = 0;
            for (int i = 0; i < ne; i++) {
                int r = (int)edges[i].ymin - y0; /* ymin >= 0: truncation is floor */
                if (r < 0) r = 0; else if (r >= bh) r = bh - 1;
                cnt[r]++;
            }
            int acc = 0;
            for (int r = 0; r < bh; r++) { start[r] = acc; fill[r] = acc; acc += cnt[r]; }
            start[bh] = acc;
            for (int i = 0; i < ne; i++) {
                int r = (int)edges[i].ymin - y0;
                if (r < 0) r = 0; else if (r >= bh) r = bh - 1;
                sorted[fill[r]++] = edges[i];
            }
            for (int r = 0; r < bh; r++) {
                int a = start[r], b = start[r + 1];
                for (int i = a + 1; i < b; i++) {
                    emb_edge key = sorted[i];
                    int j = i - 1;
                    while (j >= a && sorted[j].ymin > key.ymin) {
                        sorted[j + 1] = sorted[j];
                        j--;
                    }
                    sorted[j + 1] = key;
                }
            }
            se = sorted;
        } else {
            for (int i = 1; i < ne; i++) {
                emb_edge key = edges[i];
                int j = i - 1;
                while (j >= 0 && edges[j].ymin > key.ymin) {
                    edges[j + 1] = edges[j];
                    j--;
                }
                edges[j + 1] = key;
            }
        }
    }

    /* Per-instance scratch: coverage is kept all-zero between rows, exactly as
     * the generic worker's per-call calloc'd row_cov is. */
    if (f->rast_cov_cap < w) {
        int old_cap = f->rast_cov_cap;
        float *nc = (float *)realloc(f->rast_cov, (size_t)w * sizeof(float));
        if (!nc) return false;
        memset(nc + old_cap, 0, (size_t)(w - old_cap) * sizeof(float));
        f->rast_cov = nc;
        f->rast_cov_cap = w;
    }
    if (!f->rast_act || !f->rast_xs) {
        if (!f->rast_act) f->rast_act = (int *)malloc(4 * 512 * sizeof(int));
        if (!f->rast_xs) f->rast_xs = (emb_act_x *)malloc(4 * 512 * sizeof(emb_act_x));
        if (!f->rast_act || !f->rast_xs) return false;
    }

    float *row_cov = f->rast_cov;
    int *act_all = f->rast_act;
    emb_act_x *xs_all = f->rast_xs;
    static const double sub_off[4] = {0.125, 0.375, 0.625, 0.875};
    int next_e[4] = {0, 0, 0, 0};
    int act_len[4] = {0, 0, 0, 0};

    for (int y = y0; y < y1; y++) {
        int min_tx = w, max_tx = -1;

        for (int sub = 0; sub < 4; sub++) {
            double ys = (double)y + sub_off[sub];
            int *act = &act_all[(size_t)sub * 512u];
            emb_act_x *xs = &xs_all[(size_t)sub * 512u];
            int alen = act_len[sub];
            int ne_i = next_e[sub];
            /* Add edges that have started at this sub-scanline (ymin <= ys). */
            while (ne_i < ne && se[ne_i].ymin <= ys) {
                act[alen++] = ne_i;
                ne_i++;
            }
            next_e[sub] = ne_i;

            /* Walk the active edges in start order: retire those ending at or
             * before ys and collect the crossings of those still crossing it. */
            int winding = 0;
            int n_xs = 0;
            int keep = 0;
            for (int i = 0; i < alen; i++) {
                const emb_edge *e = &se[act[i]];
                if (emb_edge_ymax(e) <= ys) continue; /* retired */
                if (keep != i) act[keep] = act[i];
                keep++;
                double ex = e->x0 + (ys - e->ymin) * e->dx_dy;
                int d = emb_edge_dir(e);
                if (ex <= 0.0) {
                    winding += d;
                } else if (ex < (double)w) {
                    xs[n_xs].x = ex;
                    xs[n_xs].dir = (int8_t)d;
                    n_xs++;
                }
            }
            act_len[sub] = keep;

            if (n_xs == 0) {
                if (winding != 0) {
                    min_tx = 0;
                    max_tx = w - 1;
                    for (int px = 0; px < w; px++) row_cov[px] += 1.0f;
                }
                continue;
            }

            /* Common case: two crossings with no winding carried in from the
             * left. Generic rule: exchange the pair if out of order, then one
             * span between them, or to the right edge if both go the same way. */
            if (n_xs == 2 && winding == 0) {
                emb_act_x a = xs[0], b = xs[1];
                if (a.x > b.x) { emb_act_x t = a; a = b; b = t; }
                if (a.dir == -b.dir) {
                    emb_add_span(row_cov, w, &min_tx, &max_tx, a.x, b.x);
                } else {
                    emb_add_span(row_cov, w, &min_tx, &max_tx, a.x, (double)w);
                }
                continue;
            }

            /* Frequent second case: four crossings with zero winding carried in.
             * Same stable order and the same generic winding steps, unrolled. */
            if (n_xs == 4 && winding == 0) {
                emb_act_x q0 = xs[0], q1 = xs[1], q2 = xs[2], q3 = xs[3];
                emb_act_x t;
                if (q0.x > q1.x) { t = q0; q0 = q1; q1 = t; }
                if (q1.x > q2.x) {
                    t = q1; q1 = q2; q2 = t;
                    if (q0.x > q1.x) { t = q0; q0 = q1; q1 = t; }
                }
                if (q2.x > q3.x) {
                    t = q2; q2 = q3; q3 = t;
                    if (q1.x > q2.x) {
                        t = q1; q1 = q2; q2 = t;
                        if (q0.x > q1.x) { t = q0; q0 = q1; q1 = t; }
                    }
                }
                int wind = 0;
                bool ins = false;
                double spx = 0.0;
#define EMB_XSTEP(xc)                                                          \
                do {                                                           \
                    wind += (xc).dir;                                          \
                    bool now_in = (wind != 0);                                 \
                    if (!ins && now_in) {                                      \
                        spx = (xc).x;                                          \
                        ins = true;                                            \
                    } else if (ins && !now_in) {                               \
                        emb_add_span(row_cov, w, &min_tx, &max_tx, spx, (xc).x); \
                        ins = false;                                           \
                    }                                                          \
                } while (0)
                EMB_XSTEP(q0);
                EMB_XSTEP(q1);
                EMB_XSTEP(q2);
                EMB_XSTEP(q3);
                if (ins) emb_add_span(row_cov, w, &min_tx, &max_tx, spx, (double)w);
                continue;
            }

            if (n_xs <= 32) {
                emb_sort_act_x(xs, n_xs);
            } else {
                qsort(xs, (size_t)n_xs, sizeof(emb_act_x), emb_cmp_act_x_qsort);
            }

            bool inside = (winding != 0);
            double span_x0 = 0.0;
            for (int i = 0; i < n_xs; i++) {
                winding += xs[i].dir;
                bool now_inside = (winding != 0);
                if (!inside && now_inside) {
                    span_x0 = xs[i].x;
                    inside = true;
                } else if (inside && !now_inside) {
                    emb_add_span(row_cov, w, &min_tx, &max_tx, span_x0, xs[i].x);
                    inside = false;
                }
            }
            if (inside) {
                emb_add_span(row_cov, w, &min_tx, &max_tx, span_x0, (double)w);
            }
        }

        if (max_tx >= min_tx) {
            size_t row_off = (size_t)y * (size_t)w;
            uint8_t *dst = surf->rgba8_direct;
            if (!clip && r == 0.0f && g == 0.0f && b == 0.0f && a == 1.0f) {
                /* Opaque black text: same arithmetic as emb_composite_u8_normal()
                 * with the zero source terms folded away. */
                for (int px = min_tx; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cov > 1.0f) cov = 1.0f;
                    size_t idx = row_off + (size_t)px;
                    uint8_t *p = &dst[idx * 4];
                    if (cov >= 0.9999f) {
                        p[0] = 0u; p[1] = 0u; p[2] = 0u; p[3] = 255u;
                    } else if (p[3] == 255u) {
                        float inv = 1.0f - cov;
                        float rv = (float)p[0] * inv + 0.5f;
                        float gv = (float)p[1] * inv + 0.5f;
                        float bv = (float)p[2] * inv + 0.5f;
                        p[0] = rv <= 0.0f ? 0u : (rv >= 255.0f ? 255u : (uint8_t)rv);
                        p[1] = gv <= 0.0f ? 0u : (gv >= 255.0f ? 255u : (uint8_t)gv);
                        p[2] = bv <= 0.0f ? 0u : (bv >= 255.0f ? 255u : (uint8_t)bv);
                    } else {
                        emb_composite_u8_normal(p, r, g, b, cov);
                    }
                }
            } else if (!clip) {
                for (int px = min_tx; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cov > 1.0f) cov = 1.0f;
                    size_t idx = row_off + (size_t)px;
                    emb_composite_u8_normal(&dst[idx * 4], r, g, b, a * cov);
                }
            } else {
                for (int px = min_tx; px <= max_tx; px++) {
                    float cov = row_cov[px] * 0.25f;
                    row_cov[px] = 0.0f;
                    if (cov <= 1e-6f) continue;
                    if (cov > 1.0f) cov = 1.0f;
                    size_t idx = row_off + (size_t)px;
                    if (!clip[idx]) continue;
                    emb_composite_u8_normal(&dst[idx * 4], r, g, b, a * cov);
                }
            }
        }
    }
    return true;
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
    if (!emb_fill_glyph(f, ol, ctm, r, g, b, a, bm, clip, surf))
        bp_rast_fill_path(ol, ctm, false, r, g, b, a, bm, clip, surf, 1);
    if (ol == &f->scratch && emb_path_bytes(&f->scratch) > BP_EMBEDDED_SCRATCH_MAX_BYTES)
        bp_path_free(&f->scratch);
    return true;
}


bool bp_embedded_is_cid_keyed(const bp_embedded *f) {
    return f && f->cid_keyed;
}

bool bp_embedded_has_custom_cmap(const bp_embedded *f) {
    return f && f->custom_cmap != NULL;
}

int bp_embedded_named_gid(bp_embedded *f, const char *name) {
    if (!f || !f->face || f->cid_keyed || !name || !*name) return 0;
    if (!(f->face->face_flags & FT_FACE_FLAG_GLYPH_NAMES)) return 0;
    return (int)FT_Get_Name_Index(f->face, (FT_String *)name);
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

#elif defined(BP_HAVE_STANDALONE_CFF) /* no FreeType: built-in outline backends */

/* Without FreeType the engine still owns real outline renderers:
 *   CFF / Type 1C / CIDFontType0C / OpenType CFF : bp_cff.c
 *   Type 1 (PFA/PFB, eexec)                     : bp_type1.c
 *   TrueType-outline sfnt (glyf)                : the stb_truetype already
 *     vendored for the collection font, compiled into this translation unit as
 *     an internal (static) copy so it does not collide with the external
 *     stbtt_* symbols in bp_rast.c. Open accepts TrueType-outline sfnt faces
 *     only; other programs keep the collection-font fallback.
 * Outlines stay in font units with a comparable flattening tolerance and are
 * painted by the same rasterizer as the FreeType backend. */

#include "bp_cff.h"
#include "bp_type1.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-parameter"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif

#include <limits.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb_truetype.h"

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* Painting goes through the engine's rasterizer. The weak reference only lets
 * tests/embedded_cff.py link this object alone as a FreeType-less stub; every
 * engine build (static or shared, Make or CMake) resolves the strong definition
 * in bp_rast.o. Where the compiler has no weak objects the call is ordinary. */
#if defined(__APPLE__)
#define STBF_ENGINE_RASTER 1
extern void bp_rast_fill_path(const bp_path *path, bp_mat ctm, bool even_odd,
                              float r, float g, float b, float a, bp_blend_mode bm,
                              const uint8_t *clip_mask, bp_surface *surf,
                              int num_threads) __attribute__((weak_import));
#elif defined(__GNUC__) || defined(__clang__)
#define STBF_ENGINE_RASTER 1
extern void bp_rast_fill_path(const bp_path *path, bp_mat ctm, bool even_odd,
                              float r, float g, float b, float a, bp_blend_mode bm,
                              const uint8_t *clip_mask, bp_surface *surf,
                              int num_threads) __attribute__((weak));
#endif

enum { BP_EMB_NONE = 0, BP_EMB_STBTT, BP_EMB_CFF, BP_EMB_TYPE1 };

struct bp_embedded {
    int kind;                 /* which outline backend opened the program */
    const uint8_t *data;
    size_t len;
    stbtt_fontinfo info;      /* BP_EMB_STBTT */
    bp_cff *cff;              /* BP_EMB_CFF */
    bp_type1 *type1;          /* BP_EMB_TYPE1 */
    double upem;
    bp_path scratch;          /* outline in font units, rebuilt per resolve */
    uint64_t hits;            /* always 0: no outline cache in this backend */
    uint64_t misses;
    uint64_t refines;
    uint64_t evictions;
};

/* Local path builder (same bp_path layout the engine reads, own allocation so
 * this object needs nothing from bp_rast.o to flatten outlines). */
static bool stbf_grow_pts(bp_path *p, int extra) {
    if (p->pt_len + extra <= p->pt_cap) return true;
    int ncap = p->pt_cap ? p->pt_cap * 2 : 64;
    while (ncap < p->pt_len + extra) ncap *= 2;
    bp_pt *np = (bp_pt *)realloc(p->pts, (size_t)ncap * sizeof(bp_pt));
    if (!np) return false;
    p->pts = np;
    p->pt_cap = ncap;
    return true;
}

static bool stbf_grow_subs(bp_path *p, int extra) {
    if (p->sub_len + extra <= p->sub_cap) return true;
    int ncap = p->sub_cap ? p->sub_cap * 2 : 16;
    while (ncap < p->sub_len + extra) ncap *= 2;
    bp_subpath *ns = (bp_subpath *)realloc(p->subs, (size_t)ncap * sizeof(bp_subpath));
    if (!ns) return false;
    p->subs = ns;
    p->sub_cap = ncap;
    return true;
}

static void stbf_path_reset(bp_path *p) {
    p->pt_len = 0;
    p->sub_len = 0;
    p->cur_x = 0.0;
    p->cur_y = 0.0;
    p->has_cur = false;
}

static void stbf_path_free(bp_path *p) {
    free(p->pts);
    free(p->subs);
    memset(p, 0, sizeof(*p));
}

static void stbf_move(bp_path *p, double x, double y) {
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
    if (p->pt_len + 1 > p->pt_cap && !stbf_grow_pts(p, 1)) return;
    if (p->sub_len + 1 > p->sub_cap && !stbf_grow_subs(p, 1)) return;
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

static void stbf_line(bp_path *p, double x, double y) {
    if (!p->has_cur || p->sub_len == 0) {
        stbf_move(p, x, y);
        return;
    }
    if (BP_SUB_CLOSED(&p->subs[p->sub_len - 1]))
        stbf_move(p, p->cur_x, p->cur_y);
    if (p->pt_len + 1 > p->pt_cap && !stbf_grow_pts(p, 1)) return;
    p->pts[p->pt_len].x = x;
    p->pts[p->pt_len].y = y;
    p->pt_len++;
    p->subs[p->sub_len - 1].count_closed++;
    p->cur_x = x;
    p->cur_y = y;
}

/* Flattens one TrueType quadratic segment to line segments within flatness. */
static void stbf_quad(bp_path *p, double cx, double cy, double tx, double ty, double flat) {
    if (!p->has_cur || p->sub_len == 0) {
        stbf_move(p, tx, ty);
        return;
    }
    if (BP_SUB_CLOSED(&p->subs[p->sub_len - 1]))
        stbf_move(p, p->cur_x, p->cur_y);
    typedef struct { double x0, y0, cx, cy, x1, y1; int depth; } qseg;
    qseg stack[64];
    int sp = 0;
    stack[sp++] = (qseg){p->cur_x, p->cur_y, cx, cy, tx, ty, 0};
    while (sp > 0) {
        qseg q = stack[--sp];
        double mx = 0.5 * (q.x0 + q.x1), my = 0.5 * (q.y0 + q.y1);
        double dx = q.cx - mx, dy = q.cy - my;
        /* Maximum deviation of the quadratic from its chord is half the
         * distance between the control point and the chord midpoint. */
        bool is_flat = (0.5 * hypot(dx, dy) <= flat) || q.depth >= 12 || sp >= 60;
        if (is_flat) {
            stbf_line(p, q.x1, q.y1);
            continue;
        }
        double ax = 0.5 * (q.x0 + q.cx), ay = 0.5 * (q.y0 + q.cy);
        double bx = 0.5 * (q.cx + q.x1), by = 0.5 * (q.cy + q.y1);
        double px = 0.5 * (ax + bx), py = 0.5 * (ay + by);
        /* Push right first so the left half is processed first. */
        stack[sp++] = (qseg){px, py, bx, by, q.x1, q.y1, q.depth + 1};
        stack[sp++] = (qseg){q.x0, q.y0, ax, ay, px, py, q.depth + 1};
    }
}

/* Fallback for the (unreachable for TrueType-outline faces) cubic vertex:
 * sixteen line segments are enough for a hint of curvature. */
static void stbf_cubic(bp_path *p, double x1, double y1, double x2, double y2,
                       double x3, double y3) {
    if (!p->has_cur || p->sub_len == 0) {
        stbf_move(p, x3, y3);
        return;
    }
    if (BP_SUB_CLOSED(&p->subs[p->sub_len - 1]))
        stbf_move(p, p->cur_x, p->cur_y);
    double x0 = p->cur_x, y0 = p->cur_y;
    for (int i = 1; i <= 16; i++) {
        double t = (double)i / 16.0, u = 1.0 - t;
        double bx = u * u * u * x0 + 3.0 * u * u * t * x1
                  + 3.0 * u * t * t * x2 + t * t * t * x3;
        double by = u * u * u * y0 + 3.0 * u * u * t * y1
                  + 3.0 * u * t * t * y2 + t * t * t * y3;
        stbf_line(p, bx, by);
    }
}

static unsigned stbf_u16(const uint8_t *p) {
    return ((unsigned)p[0] << 8) | (unsigned)p[1];
}

/* Simple-font code lookup, in the same order as the FreeType backend:
 * Unicode first, then the raw code, then the Microsoft Symbol range. */
static int stbf_lookup(const bp_embedded *f, uint32_t unicode, unsigned code) {
    int gi = 0;
    if (unicode != 0 && unicode <= 0x10FFFFu)
        gi = stbtt_FindGlyphIndex(&f->info, (int)unicode);
    if (!gi) {
        gi = stbtt_FindGlyphIndex(&f->info, (int)code);
        if (!gi && code <= 0xFFu)
            gi = stbtt_FindGlyphIndex(&f->info, 0xF000 + (int)code);
    }
    return gi;
}

/* Resolves one glyph and flattens its quadratic outline into f->scratch.
 * Returns 1 with the outline in font units, 0 for a blank glyph, -1 on error. */
static int stbf_get_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                            bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    if (out_path) *out_path = NULL;
    if (out_upem) *out_upem = f && f->upem > 0.0 ? f->upem : 1000.0;
    if (!f || !f->data || f->kind != BP_EMB_STBTT) return -1;
    int gi;
    if (gid < 0) {
        gi = stbf_lookup(f, unicode, code);
        if (gi <= 0) return -1;
    } else {
        if (gid >= f->info.numGlyphs) return -1;
        gi = gid;
    }
    if (out_upem) *out_upem = f->upem;

    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / f->upem, 0.0, 0.0, 1.0 / f->upem, 0.0, 0.0}, em_to_dev);
    double dev_scale = bp_mat_scale(ctm);
    double flat = emb_flat_tol(dev_scale, f->upem);

    stbf_path_reset(&f->scratch);
    stbtt_vertex *verts = NULL;
    int nv = stbtt_GetGlyphShape(&f->info, gi, &verts);
    if (nv < 0) {
        stbtt_FreeShape(&f->info, verts);
        f->misses++;
        return -1;
    }
    bp_path *p = &f->scratch;
    for (int i = 0; i < nv; i++) {
        const stbtt_vertex *v = &verts[i];
        switch (v->type) {
        case STBTT_vmove:
            stbf_move(p, (double)v->x, (double)v->y);
            break;
        case STBTT_vline:
            stbf_line(p, (double)v->x, (double)v->y);
            break;
        case STBTT_vcurve:
            stbf_quad(p, (double)v->cx, (double)v->cy, (double)v->x, (double)v->y, flat);
            break;
        case STBTT_vcubic:
            stbf_cubic(p, (double)v->cx, (double)v->cy,
                       (double)v->cx1, (double)v->cy1,
                       (double)v->x, (double)v->y);
            break;
        default:
            break;
        }
    }
    stbtt_FreeShape(&f->info, verts);
    f->misses++;
    if (p->sub_len == 0 || p->pt_len == 0) return 0;
    if (out_path) *out_path = p;
    return 1;
}


/* Type 1 outlines live in a 1000-unit em, so the flattening tolerance is
 * measured through the normalised device matrix. */
static int emb_type1_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                             bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    bp_mat norm = {em_to_dev.a * 0.001, em_to_dev.b * 0.001, em_to_dev.c * 0.001,
                   em_to_dev.d * 0.001, em_to_dev.e, em_to_dev.f};
    double dev_scale = bp_mat_scale(norm);
    double flat = emb_flat_tol(dev_scale, 1000.0);
    double upem = 1000.0;
    int result = bp_type1_outline(f->type1, gid, unicode, code, &f->scratch, flat, &upem);
    if (out_path) *out_path = result > 0 ? &f->scratch : NULL;
    if (out_upem) *out_upem = upem;
    return result;
}

bp_embedded *bp_embedded_open_index(const uint8_t *data, size_t len, int face_index) {
    (void)face_index;
    return bp_embedded_open(data, len);
}

bp_embedded *bp_embedded_open(const uint8_t *data, size_t len) {
    if (!data || len == 0) return NULL;
    /* CFF 1: bare Type1C / CIDFontType0C or an OpenType 'OTTO' wrapper. */
    bp_cff *cff = bp_cff_open(data, len);
    if (cff) {
        bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
        if (!f) { bp_cff_close(cff); return NULL; }
        f->kind = BP_EMB_CFF;
        f->data = data;
        f->len = len;
        f->cff = cff;
        return f;
    }
    /* stbtt has no length argument; 16 bytes cover the sfnt/TTC headers it
     * inspects before following any table offset. */
    if (len >= 16 && len <= (size_t)INT_MAX) {
        int off = stbtt_GetFontOffsetForIndex(data, 0);
        if (off >= 0) {
            bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
            if (!f) return NULL;
            if (stbtt_InitFont(&f->info, data, off) && f->info.glyf && f->info.numGlyphs > 0) {
                f->kind = BP_EMB_STBTT;
                f->data = data;
                f->len = len;
                double upem = (double)stbf_u16(data + f->info.head + 18);
                f->upem = (upem > 0.0 && upem <= 16384.0) ? upem : 1000.0;
                return f;
            }
            free(f);
        }
    }
    /* Type 1: PFB/PFA with an eexec section. */
    bp_type1 *type1 = bp_type1_open(data, len);
    if (type1) {
        bp_embedded *f = (bp_embedded *)calloc(1, sizeof(*f));
        if (!f) { bp_type1_close(type1); return NULL; }
        f->kind = BP_EMB_TYPE1;
        f->data = data;
        f->len = len;
        f->type1 = type1;
        bp_path_init(&f->scratch);
        return f;
    }
    return NULL;
}

void bp_embedded_close(bp_embedded *f) {
    if (!f) return;
    if (f->kind == BP_EMB_CFF) {
        bp_cff_close(f->cff);
    } else if (f->kind == BP_EMB_TYPE1) {
        bp_path_free(&f->scratch);
        bp_type1_close(f->type1);
    } else {
        stbf_path_free(&f->scratch);
    }
    free(f);
}

int bp_embedded_outline(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                        bp_mat em_to_dev, const bp_path **out_path, double *out_upem) {
    if (out_path) *out_path = NULL;
    if (out_upem) *out_upem = 1000.0;
    if (!f) return -1;
    if (f->kind == BP_EMB_CFF)
        return f->cff ? bp_cff_outline(f->cff, gid, unicode, code, em_to_dev,
                                       out_path, out_upem) : -1;
    if (f->kind == BP_EMB_TYPE1)
        return f->type1 ? emb_type1_outline(f, gid, unicode, code, em_to_dev,
                                            out_path, out_upem) : -1;
    if (f->kind == BP_EMB_STBTT)
        return stbf_get_outline(f, gid, unicode, code, em_to_dev, out_path, out_upem);
    return -1;
}

bool bp_embedded_advance(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                         double *out_adv_1000) {
    (void)f; (void)gid; (void)unicode; (void)code; (void)out_adv_1000;
    return false;
}

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    if (!f || !f->data || !surf || surf->w <= 0 || surf->h <= 0) return false;
    const bp_path *ol = NULL;
    double upem = 1000.0;
    int result = bp_embedded_outline(f, gid, unicode, code, em_to_dev, &ol, &upem);
    if (result <= 0) return result == 0;
    if (!ol || upem <= 0.0) return false;
    /* Vertices stay unscaled in font units for the rasterizer. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / upem, 0.0, 0.0, 1.0 / upem, 0.0, 0.0}, em_to_dev);
#ifdef STBF_ENGINE_RASTER
    if (!bp_rast_fill_path) return false; /* bare object without the engine rasterizer */
#endif
    bp_rast_fill_path(ol, ctm, false, r, g, b, a, bm, clip, surf, 1);
    return true;
}

bool bp_embedded_is_cid_keyed(const bp_embedded *f) {
    return f && f->kind == BP_EMB_CFF && bp_cff_is_cid(f->cff);
}

bool bp_embedded_has_custom_cmap(const bp_embedded *f) {
    (void)f;
    return false;
}

int bp_embedded_named_gid(bp_embedded *f, const char *name) {
    if (!f || !name || !*name) return 0;
    if (f->kind == BP_EMB_CFF) return bp_cff_named_gid(f->cff, name);
    if (f->kind == BP_EMB_TYPE1) return bp_type1_named_gid(f->type1, name);
    /* stb_truetype exposes no glyph-name lookup; codes whose Unicode reaches
     * the cmap still resolve through bp_embedded_draw(). */
    return 0;
}

bool bp_embedded_cid_to_gid(const bp_embedded *f, uint32_t cid, uint32_t *gid) {
    if (f && f->kind == BP_EMB_CFF) return bp_cff_cid_to_gid(f->cff, cid, gid);
    if (gid) *gid = 0;
    return false;
}

bool bp_embedded_get_stats(const bp_embedded *f, bp_embedded_cache_stats *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!f) return false;
    out->hits = f->hits;
    out->misses = f->misses;
    out->refines = f->refines;
    out->evictions = f->evictions;
    return true; /* no outline cache in the standalone backends */
}

#else /* neither FreeType nor standalone modules: no-op stubs */

bp_embedded *bp_embedded_open_index(const uint8_t *data, size_t len, int face_index) {
    (void)data; (void)len; (void)face_index;
    return NULL;
}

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

bool bp_embedded_advance(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                         double *out_adv_1000) {
    (void)f; (void)gid; (void)unicode; (void)code; (void)out_adv_1000;
    return false;
}

bool bp_embedded_is_cid_keyed(const bp_embedded *f) {
    (void)f;
    return false;
}

bool bp_embedded_has_custom_cmap(const bp_embedded *f) {
    (void)f;
    return false;
}

int bp_embedded_named_gid(bp_embedded *f, const char *name) {
    (void)f;
    (void)name;
    return 0;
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
