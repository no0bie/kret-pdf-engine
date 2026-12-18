/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_font.h"
#include "bp_cmap.h"
#include "bp_cidmap.h"
#include "bp_encoding.h"
#include "bp_widths.h"
#include "bp_embedded.h"
#include "bp_docfonts.h"

/* Arena-local so independent renders never share a mutable font face.
 *
 * Character code -> CID:
 *   simple font       1 byte, CID is the byte; /Encoding + /Widths
 *   Identity-H/-V     2 bytes big-endian, CID == code (-V selects vertical)
 *   custom CMap       non-Identity /Encoding stream or named CMap; bp_cidmap
 *                     decodes 1..4 bytes, and WMode 1 selects vertical
 * Glyph selection: CIDFontType0 uses gid = CID (the CFF program owns the
 * mapping); CIDFontType2 uses /CIDToGIDMap when it is a stream and the CID
 * itself when the map is Identity or absent; simple fonts pass gid < 0 so the
 * embedded face resolves Unicode, raw code, then the symbolic range. */
struct bp_pdf_font {
    bp_pdf_font *next;
    bp_val *dict;
    bp_val *cidfont;   /* descendant CIDFont dict, or dict for simple fonts */
    bp_widths *widths;
    bp_cmap *unicode;  /* /ToUnicode, NULL when absent or unreadable */
    bp_cidmap *cidmap; /* custom /Encoding CMap; NULL for simple and Identity */
    uint32_t encoding[256];
    bool cid;
    bool cid_type0;    /* CIDFontType0: glyph index is the CID */
    bool identity_v;   /* /Encoding /Identity-V: native two-byte identity, vertical */
    bool face_loaded;  /* embedded program lookup already attempted */
    uint8_t *gids;
    size_t gids_len;
    /* Decoded embedded program. An indirect FontFile stream is served by the
     * document cache (bp_docfonts.h) and this font holds one cache reference
     * for as long as its face may read the bytes; a direct stream, which is
     * not a cacheable font-program object, is decoded here instead. */
    bp_font_program *program;
    uint8_t *owned_program;
    bp_embedded *face;
};

/* Vertical writing is selected by the font's CMap (WMode 1): Identity-V on
 * the native identity path, or a named vertical CMap / custom CMap stream with
 * /WMode 1 through bp_cidmap_vertical(). Identity-H and simple fonts keep the
 * native horizontal path. */
bool bp_font_vertical(const bp_pdf_font *f) {
    if (!f || !f->cid) return false;
    return f->identity_v || (f->cidmap && bp_cidmap_vertical(f->cidmap));
}

void bp_pdf_fonts_free(bp_pdf_font *f) {
    for (; f; f = f->next) {
        if (f->face) bp_embedded_close(f->face);
        if (f->cidmap) bp_cidmap_free(f->cidmap);
        if (f->unicode) bp_cmap_free(f->unicode);
        if (f->widths) bp_widths_free(f->widths);
        /* The face reads the program bytes, so close it before dropping the
         * cache reference that keeps them alive. */
        if (f->program) bp_font_program_release(f->program);
        free(f->owned_program);
        free(f->gids);
    }
}

static bool named(bp_val *v, const char *name) {
    return v && v->type == BP_VAL_NAME && !strcmp(v->u.str.s, name);
}

#ifdef BP_HAVE_FREETYPE
/* Opens the embedded font program on first drawing use. Extraction never
 * reaches here, so text search does not decode or keep font files. Each stream
 * is capped before decoding and the decoded size is checked again: font
 * programs at most BP_DOCFONTS_MAX_PROGRAM_BYTES (32 MiB), a CIDToGIDMap at
 * most 128 KiB. The program itself comes from the document-level decoded
 * program cache when the stream is an indirect font-program object, so a
 * second arena, page or render reuses the decoded bytes without holding a
 * shared face; this font keeps one program reference until it is freed. */
static void font_load_face(bp_doc *doc, bp_arena *arena, bp_pdf_font *f) {
    if (f->face_loaded) return;
    f->face_loaded = true;
    bp_val *fd = bp_dict_get_resolved(doc, arena, f->cidfont, "FontDescriptor");
    if (!fd || fd->type != BP_VAL_DICT) return;
    bp_val *file = NULL;
    if (f->cid && f->cid_type0) {
        /* CIDFontType0 outlines live in FontFile3 (CIDFontType0C or OpenType CFF). */
        file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
    } else {
        file = bp_dict_get_resolved(doc, arena, fd, "FontFile2");
        if (!file) file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
        if (!file && !f->cid) file = bp_dict_get_resolved(doc, arena, fd, "FontFile");
    }
    if (!file || file->type != BP_VAL_STREAM || file->u.stream.data_len > BP_DOCFONTS_MAX_PROGRAM_BYTES)
        return;
    if (f->cid && !f->cid_type0) {
        bp_val *map = bp_dict_get_resolved(doc, arena, f->cidfont, "CIDToGIDMap");
        if (map && !named(map, "Identity")) {
            f->gids = bp_decode_stream(doc, arena, map, &f->gids_len);
            if (!f->gids || f->gids_len > 131072) return;
        }
    }
    const uint8_t *bytes = NULL;
    size_t n = 0;
    /* The cache owns indirect stream objects only and returns one reference
     * that is kept here; a direct stream value is not a font-program object
     * and is decoded locally. */
    if (file->u.stream.obj_num > 0) {
        f->program = bp_docfonts_program_acquire(doc, arena, file, NULL);
        if (f->program) bytes = bp_font_program_data(f->program, &n);
    } else {
        f->owned_program = bp_decode_stream(doc, arena, file, &n);
        bytes = f->owned_program;
    }
    if (bytes && n && n <= BP_DOCFONTS_MAX_PROGRAM_BYTES) f->face = bp_embedded_open(bytes, n);
    if (!f->face) {
        if (f->program) bp_font_program_release(f->program);
        f->program = NULL;
        free(f->owned_program);
        f->owned_program = NULL;
    }
}
#endif

bp_pdf_font *bp_pdf_font_get(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render) {
    if (!dict || dict->type != BP_VAL_DICT) return NULL;
    int count = 0;
    for (bp_pdf_font *it = arena->pdf_fonts; it; it = it->next) {
        if (it->dict == dict) {
#ifdef BP_HAVE_FREETYPE
            /* A font cached by extraction has no embedded face yet. */
            if (render) font_load_face(doc, arena, it);
#endif
            return it;
        }
        if (++count >= 128) return NULL;
    }
    /* Type 3 fonts paint content streams, not glyph programs; the renderer
     * interprets them itself. */
    if (named(bp_dict_get_resolved(doc, arena, dict, "Subtype"), "Type3")) return NULL;
    bp_val *desc = bp_dict_get_resolved(doc, arena, dict, "DescendantFonts");
    bool cid = desc && desc->type == BP_VAL_ARRAY && desc->u.arr.len > 0;
    bp_val *font = cid ? bp_resolve(doc, arena, desc->u.arr.items[0]) : dict;
    if (!font || font->type != BP_VAL_DICT) return NULL;
    /* Preserve the original built-in font fast path for plain labels. */
    if (render && !cid && !bp_dict_get(dict, "Widths") && !bp_dict_get(dict, "Encoding") &&
        !bp_dict_get(dict, "FontDescriptor") && !bp_dict_get(dict, "ToUnicode") &&
        named(bp_dict_get(dict, "BaseFont"), "Helvetica")) return NULL;

    bp_cidmap *cidmap = NULL;
    bool identity_v = false;
    if (cid) {
        bp_val *enc = bp_dict_get_resolved(doc, arena, dict, "Encoding");
        if (named(enc, "Identity-H")) {
            /* Two-byte codes, CID == code; no map object needed. */
        } else if (named(enc, "Identity-V")) {
            /* Same identity mapping, vertical writing. Kept on the native
             * path so extraction keeps the CID-derived Unicode fallback. */
            identity_v = true;
        } else if (enc && (enc->type == BP_VAL_STREAM || enc->type == BP_VAL_NAME)) {
            /* Custom CMap stream, or a named CMap that bp_cidmap knows (a
             * predefined CJK CMap). If it cannot be decoded the font is left
             * to the generic fallback path. */
            cidmap = bp_cidmap_create(doc, arena, enc);
            if (!cidmap) return NULL;
        } else {
            /* Missing Encoding: not a composite font we can decode. */
            return NULL;
        }
    }

    bp_pdf_font *f = bp_arena_alloc(arena, sizeof(*f));
    if (!f) { bp_cidmap_free(cidmap); return NULL; }
    memset(f, 0, sizeof(*f));
    f->dict = dict;
    f->cidfont = font;
    f->cidmap = cidmap;
    f->next = arena->pdf_fonts;
    arena->pdf_fonts = f;
    f->cid = cid;
    f->identity_v = identity_v;
    if (cid) f->cid_type0 = named(bp_dict_get_resolved(doc, arena, font, "Subtype"), "CIDFontType0");
    else bp_encoding_init(doc, arena, font, f->encoding);
    f->widths = bp_widths_create(doc, arena, font, cid);
    size_t n = 0;
    bp_val *tu = bp_dict_get_resolved(doc, arena, dict, "ToUnicode");
    uint8_t *buf = bp_decode_stream(doc, arena, tu, &n);
    if (buf && n && n <= 4194304) f->unicode = bp_cmap_parse(buf, n);
    free(buf);
#ifdef BP_HAVE_FREETYPE
    if (render) font_load_face(doc, arena, f);
#endif
    return f;
}

static size_t utf8(uint32_t c, uint8_t out[4]) {
    if (c < 128) { out[0] = (uint8_t)c; return 1; }
    size_t n = c < 2048 ? 2 : c < 65536 ? 3 : 4;
    for (size_t i = n - 1; i; i--) { out[i] = 128 | (c & 63); c >>= 6; }
    out[0] = (uint8_t)((n == 2 ? 192 : n == 3 ? 224 : 240) | c);
    return n;
}

/* One Unicode scalar: zero, surrogates and out-of-range values become U+FFFD. */
static inline uint32_t font_scalar(uint32_t cp) {
    if (!cp || cp > 0x10ffffu || (cp >= 0xd800u && cp <= 0xdfff)) return 0xfffdu;
    return cp;
}

/* Fallback Unicode when ToUnicode has no mapping for a code.
 * Simple fonts use their encoding table (base encoding plus Differences glyph
 * names). Identity-H composite fonts have CID == code, so the CID is used when
 * it is a printable scalar: an unmapped control code, noncharacter or
 * surrogate is a placeholder, not text. A custom CMap's character codes are
 * an encoding of their own and its CIDs are glyph selectors, so without
 * ToUnicode there is no Unicode to recover and U+FFFD is emitted per code. */
static inline uint32_t font_fallback_cp(const bp_pdf_font *f, uint32_t code, unsigned cid) {
    uint32_t cp = 0;
    if (!f->cid) {
        if (code < 256) cp = f->encoding[code];
    } else if (!f->cidmap) {
        if (cid >= 0x20 && cid <= 0x10ffff && !(cid >= 0x7f && cid < 0xa0) &&
            (cid & 0xfffeu) != 0xfffe)
            cp = cid;
    }
    return font_scalar(cp);
}

/* Advance width for `cid` in text space, with the historical half-em guess for
 * simple fonts that declare neither Widths nor MissingWidth. */
static inline double font_dx(const bp_pdf_font *f, unsigned cid, double size) {
    double width = f->widths ? bp_widths_get(f->widths, cid) : -1;
    return width < 0 ? size * 0.5 : width * size / 1000.0;
}

/* Text-space displacement after one character code in the writing direction:
 * the glyph width w0 plus Tc and Tw in horizontal writing, or the vertical
 * displacement w1y (negative advances downward) plus Tc and Tw in vertical
 * writing. Word spacing applies only to a single-byte code 32. */
static inline double font_step(const bp_pdf_font *f, unsigned cid, double size, double tc,
                               double tw, bool space, bool vertical) {
    double spacing = tc + (space ? tw : 0);
    if (!vertical) return font_dx(f, cid, size) + spacing;
    double w1y = -1000, vx = 0, vy = 880;
    bp_widths_vertical(f->widths, cid, &w1y, &vx, &vy);
    return w1y * size / 1000.0 + spacing;
}

/* Drawing path: one glyph per character code, drawn with the embedded face
 * when there is one and with the collection font otherwise. Multi-character
 * ToUnicode destinations are irrelevant here, so only the first scalar is
 * decoded. In vertical writing each glyph is translated by the negative
 * position vector -v from the pen and the pen moves along y by w1y. */
/* Appends src, transformed by m, to dst. Winding and closure are preserved so
 * TrueType/CFF counters keep cutting holes when glyphs are combined in one path
 * (text clipping, overlapping glyphs stroked as a single path). */
static void font_path_append(bp_path *dst, const bp_path *src, bp_mat m) {
    if (!dst || !src || src->sub_len <= 0) return;
    for (int si = 0; si < src->sub_len; si++) {
        const bp_subpath *sub = &src->subs[si];
        int cnt = BP_SUB_COUNT(sub);
        if (cnt <= 0) continue;
        const bp_pt *pts = &src->pts[sub->start];
        double x, y;
        bp_mat_apply(m, pts[0].x, pts[0].y, &x, &y);
        bp_path_move(dst, x, y);
        for (int i = 1; i < cnt; i++) {
            bp_mat_apply(m, pts[i].x, pts[i].y, &x, &y);
            bp_path_line(dst, x, y);
        }
        if (BP_SUB_CLOSED(sub)) bp_path_close(dst);
    }
}

static void font_paint_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                           double size, double tc, double tw, bp_font_paint *p,
                           double *advance) {
    const bool simple = !f->cid, custom = f->cidmap != NULL;
    const bool vertical = bp_font_vertical(f);
    const float *rgb = p->rgb;
    const bool outline_mode = p->outline != NULL;
    bool outline_ok = true;
    double x = 0, y = 0; /* pen within the run; only x or only y moves */
    size_t i = 0;
    while (i < len) {
        uint32_t code, cid;
        size_t step;
        if (simple) {
            code = bytes[i];
            cid = code;
            step = 1;
        } else if (!custom) {
            if (i + 2 > len) break; /* trailing odd byte of a 2-byte code */
            code = ((uint32_t)bytes[i] << 8) | bytes[i + 1];
            cid = code;
            step = 2;
        } else {
            unsigned id = 0;
            int n = bp_cidmap_next(f->cidmap, bytes + i, len - i, &code, &id);
            if (n <= 0) { i++; continue; } /* byte not in any codespace: resync */
            cid = id;
            step = (size_t)n;
        }
        i += step;

        uint32_t cp = f->unicode ? bp_cmap_lookup(f->unicode, code, (int)step) : 0;
        cp = cp ? font_scalar(cp) : font_fallback_cp(f, code, cid);
        /* Horizontal writing: the glyph origin is the pen (x, 0). Vertical
         * writing: the pen (0, y) is the glyph's vertical origin and its
         * horizontal origin is translated by the negative position vector -v,
         * that is (-vx, -vy) em/1000 from the pen. v and w1y come from
         * /W2 and /DW2 (defaults vx = w0/2, vy = 880, w1y = -1000). */
        double width = -1, w1y = -1000;
        bp_mat pen_m;
        if (!vertical) {
            width = f->widths ? bp_widths_get(f->widths, cid) : -1;
            pen_m = (bp_mat){1, 0, 0, 1, x, 0};
        } else {
            double vx = 0, vy = 880;
            bp_widths_vertical(f->widths, cid, &w1y, &vx, &vy);
            pen_m = (bp_mat){1, 0, 0, 1, x - vx * size / 1000.0,
                                         y - vy * size / 1000.0};
        }
        bp_mat origin = bp_mat_mul(pen_m, p->matrix);
        /* Glyph selection. gid < 0 hands a simple-font code to the embedded
         * face, which owns the Unicode / raw-code / symbolic mapping.
         * CIDFontType0 passes the CID itself: its CFF program maps CIDs.
         * CIDFontType2 uses CIDToGIDMap when present, Identity (gid = CID)
         * otherwise. */
        int gid;
        if (!f->cid) gid = -1;
        else if (f->cid_type0) gid = cid <= 0x7fffffffu ? (int)cid : 0x7fffffff;
        else if (f->gids) {
            size_t at = (size_t)cid * 2;
            gid = at + 1 < f->gids_len ? (int)(((unsigned)f->gids[at] << 8) | f->gids[at + 1]) : 0;
        } else gid = cid <= 0x7fffffffu ? (int)cid : 0x7fffffff;

        bool drawn = false;
        double fallback = 0;
        if (outline_mode) {
            /* Outline collection (stroke / clip text rendering modes): glyph
             * em coordinates go to user space through font size, the pen and
             * the text matrix with Th and rise, without the CTM. The same
             * matrix with the CTM only selects the flattening tolerance. */
            if (!f->face) { outline_ok = false; break; }
            bp_mat origin_user = bp_mat_mul(pen_m, p->text_to_user);
            bp_mat glyph_em_user = bp_mat_mul((bp_mat){size, 0, 0, size, 0, 0}, origin_user);
            bp_mat em_to_dev = bp_mat_mul(glyph_em_user, p->ctm);
            const bp_path *ol = NULL;
            double upem = 1000.0;
            int r = bp_embedded_outline(f->face, gid, cp, code, em_to_dev, &ol, &upem);
            if (r < 0 || (r > 0 && (!ol || upem <= 0.0))) { outline_ok = false; break; }
            if (r > 0 && ol->sub_len > 0) {
                bp_mat m = bp_mat_mul((bp_mat){1.0 / upem, 0, 0, 1.0 / upem, 0, 0}, glyph_em_user);
                font_path_append(p->outline, ol, m);
            }
        } else {
            drawn = f->face && (p->alpha <= 0 ||
                bp_embedded_draw(f->face, gid, cp, code,
                    bp_mat_mul((bp_mat){size, 0, 0, size, 0, 0}, origin), rgb[0], rgb[1], rgb[2],
                    p->alpha, p->blend, p->clip, p->surface));
            if (!drawn) {
                /* UTF-8 is only encoded when the collection font is needed. */
                uint8_t buf[4];
                size_t n = utf8(cp, buf);
                bp_rast_draw_text(p->cache, p->base, buf, n, origin, size, rgb[0], rgb[1], rgb[2],
                                  p->alpha, p->blend, p->clip, p->surface, &fallback);
            }
        }
        double spacing = tc + (step == 1 && code == 32 ? tw : 0);
        if (!vertical) {
            double dx = width < 0 ? size * 0.5 : width * size / 1000.0;
            if (!drawn && width < 0 && fallback > 0) dx = fallback;
            x += dx + spacing;
        } else {
            y += w1y * size / 1000.0 + spacing;
        }
    }
    if (outline_mode) p->outline_ok = outline_ok;
    /* Displacement along the writing direction: x horizontally, y vertically
     * (negative when the text advances downward, as w1y defaults to -1000). */
    *advance = vertical ? y : x;
}

/* Extraction path: no painting, no embedded face, no UTF-8 for drawn glyphs.
 * Every Unicode scalar of the code's ToUnicode destination is emitted, so a
 * ligature mapping such as <00660069> extracts as "fi", not just "f". Once
 * the output buffer cannot hold another scalar, writing stops (the returned
 * count stays a prefix of the text) while advances are still accumulated. */
static size_t font_extract_run(const bp_pdf_font *f, const uint8_t *bytes, size_t len,
                               double size, double tc, double tw, char *text, size_t capacity,
                               double *advance) {
    const bool simple = !f->cid, custom = f->cidmap != NULL;
    const bool vertical = bp_font_vertical(f);
    double advance_y = 0;
    size_t used = 0, i = 0;
    bool full = text == NULL;
    while (i < len) {
        uint32_t code, cid;
        size_t step;
        if (simple) {
            code = bytes[i];
            cid = code;
            step = 1;
        } else if (!custom) {
            if (i + 2 > len) break;
            code = ((uint32_t)bytes[i] << 8) | bytes[i + 1];
            cid = code;
            step = 2;
        } else {
            unsigned id = 0;
            int n = bp_cidmap_next(f->cidmap, bytes + i, len - i, &code, &id);
            if (n <= 0) { i++; continue; }
            cid = id;
            step = (size_t)n;
        }
        i += step;

        /* A ToUnicode destination may be a whole sequence (up to
         * BP_CMAP_MAX_SCALARS scalars), so the buffer covers the maximum. */
        uint32_t cps[BP_CMAP_MAX_SCALARS];
        size_t ncp = f->unicode
                         ? bp_cmap_sequence(f->unicode, code, (int)step, cps, BP_CMAP_MAX_SCALARS)
                         : 0;
        if (!ncp) {
            cps[0] = font_fallback_cp(f, code, cid);
            ncp = 1;
        }
        if (!full) {
            for (size_t k = 0; k < ncp; k++) {
                uint8_t buf[4];
                size_t n = utf8(font_scalar(cps[k]), buf);
                if (n > capacity - used) { full = true; break; }
                memcpy(text + used, buf, n);
                used += n;
            }
        }
        advance_y += font_step(f, cid, size, tc, tw, step == 1 && code == 32, vertical);
    }
    *advance = advance_y;
    return used;
}

size_t bp_font_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                   double size, double tc, double tw, bp_font_paint *p,
                   char *text, size_t capacity, double *advance) {
    double local_advance = 0;
    if (!advance) advance = &local_advance;
    if (!f || !bytes || len == 0) { *advance = 0; return 0; }
    if (p) {
        font_paint_run(f, bytes, len, size, tc, tw, p, advance);
        return 0;
    }
    return font_extract_run(f, bytes, len, size, tc, tw, text, capacity, advance);
}
