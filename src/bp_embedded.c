/* SPDX-License-Identifier: AGPL-3.0-only */
/* Embedded font outline renderer. See bp_embedded.h for the contract. */
#include "bp_embedded.h"

#ifdef BP_HAVE_FREETYPE

#include <limits.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H

struct bp_embedded {
    FT_Library lib;
    FT_Face face;
    FT_CharMap unicode_cmap; /* Best Unicode charmap, or NULL if the face has none */
    FT_CharMap symbol_cmap;  /* Microsoft Symbol charmap, or NULL */
};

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
    return f;
}

void bp_embedded_close(bp_embedded *f) {
    if (!f) return;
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

bool bp_embedded_draw(bp_embedded *f, int gid, uint32_t unicode, unsigned code,
                      bp_mat em_to_dev, float r, float g, float b, float a,
                      bp_blend_mode bm, const uint8_t *clip, bp_surface *surf) {
    if (!f || !f->face || !surf || surf->w <= 0 || surf->h <= 0) return false;
    FT_Face face = f->face;

    FT_UInt gi;
    if (gid < 0) {
        gi = embedded_lookup(f, unicode, code);
        if (gi == 0) return false;
    } else {
        if ((FT_UInt)gid >= (FT_UInt)face->num_glyphs) return false;
        gi = (FT_UInt)gid;
    }

    /* Unscaled, unhinted outline in integer font units; the matrix does all scaling. */
    if (FT_Load_Glyph(face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0)
        return false;
    if (face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) return false;
    FT_Outline *ol = &face->glyph->outline;
    if (ol->n_contours <= 0 || ol->n_points <= 0) return true; /* blank glyph, e.g. space */

    double upem = face->units_per_EM ? (double)face->units_per_EM : 1000.0;
    /* Font units -> em -> device. Vertices stay unscaled for the rasterizer. */
    bp_mat ctm = bp_mat_mul((bp_mat){1.0 / upem, 0.0, 0.0, 1.0 / upem, 0.0, 0.0}, em_to_dev);
    double dev_scale = bp_mat_scale(ctm); /* device units per font unit */
    double flat = (dev_scale > 1e-9) ? 0.25 / dev_scale : 0.25; /* ~0.25 px in font units */
    if (flat < 1e-3) flat = 1e-3;

    bp_path path;
    bp_path_init(&path);
    emb_outline_ctx ctx = {&path, flat};
    FT_Outline_Funcs funcs;
    funcs.move_to = emb_move_to;
    funcs.line_to = emb_line_to;
    funcs.conic_to = emb_conic_to;
    funcs.cubic_to = emb_cubic_to;
    funcs.shift = 0;
    funcs.delta = 0;
    int err = FT_Outline_Decompose(ol, &funcs, &ctx);
    bool ok = (err == 0);
    if (ok && path.sub_len > 0 && path.pt_len > 0)
        bp_rast_fill_path(&path, ctm, false, r, g, b, a, bm, clip, surf, 1);
    bp_path_free(&path);
    return ok;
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

#endif /* BP_HAVE_FREETYPE */
