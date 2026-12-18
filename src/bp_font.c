/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_font.h"
#include "bp_cmap.h"
#include "bp_encoding.h"
#include "bp_widths.h"
#include "bp_embedded.h"

/* Arena-local so independent renders never share a mutable font face. */
struct bp_pdf_font {
    bp_pdf_font *next;
    bp_val *dict;
    bp_widths *widths;
    bp_cmap *unicode;
    uint32_t encoding[256];
    bool cid;
    uint8_t *gids, *program;
    size_t gids_len;
    bp_embedded *face;
};

void bp_pdf_fonts_free(bp_pdf_font *f) {
    for (; f; f = f->next) {
        if (f->face) bp_embedded_close(f->face);
        if (f->unicode) bp_cmap_free(f->unicode);
        if (f->widths) bp_widths_free(f->widths);
        free(f->program);
        free(f->gids);
    }
}

static bool named(bp_val *v, const char *name) {
    return v && v->type == BP_VAL_NAME && !strcmp(v->u.str.s, name);
}

bp_pdf_font *bp_pdf_font_get(bp_doc *doc, bp_arena *arena, bp_val *dict, bool render) {
    if (!dict || dict->type != BP_VAL_DICT) return NULL;
    int count = 0;
    for (bp_pdf_font *it = arena->pdf_fonts; it; it = it->next) {
        if (it->dict == dict) return it;
        if (++count >= 128) return NULL;
    }
    bp_val *desc = bp_dict_get_resolved(doc, arena, dict, "DescendantFonts");
    bool cid = desc && desc->type == BP_VAL_ARRAY && desc->u.arr.len > 0;
    bp_val *font = cid ? bp_resolve(doc, arena, desc->u.arr.items[0]) : dict;
    if (!font || font->type != BP_VAL_DICT) return NULL;
    if (cid && !named(bp_dict_get_resolved(doc, arena, dict, "Encoding"), "Identity-H")) return NULL;
    /* Preserve the original built-in font fast path for plain labels. */
    if (render && !cid && !bp_dict_get(dict, "Widths") && !bp_dict_get(dict, "Encoding") &&
        !bp_dict_get(dict, "FontDescriptor") && !bp_dict_get(dict, "ToUnicode") &&
        named(bp_dict_get(dict, "BaseFont"), "Helvetica")) return NULL;
    bp_pdf_font *f = bp_arena_alloc(arena, sizeof(*f));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->dict = dict;
    f->next = arena->pdf_fonts;
    arena->pdf_fonts = f;
    f->cid = cid;
    if (!cid) bp_encoding_init(doc, arena, font, f->encoding);
    f->widths = bp_widths_create(doc, arena, font, cid);
    size_t n = 0;
    bp_val *tu = bp_dict_get_resolved(doc, arena, dict, "ToUnicode");
    uint8_t *buf = bp_decode_stream(doc, arena, tu, &n);
    if (buf && n <= 4194304) f->unicode = bp_cmap_parse(buf, n);
    free(buf);
#ifdef BP_HAVE_FREETYPE
    if (!render) return f;
    bp_val *fd = bp_dict_get_resolved(doc, arena, font, "FontDescriptor");
    if (!fd || fd->type != BP_VAL_DICT) return f;
    bp_val *file = bp_dict_get_resolved(doc, arena, fd, "FontFile2");
    if (!file && !cid) file = bp_dict_get_resolved(doc, arena, fd, "FontFile3");
    if (!file && !cid) file = bp_dict_get_resolved(doc, arena, fd, "FontFile");
    if (!file || file->type != BP_VAL_STREAM || file->u.stream.data_len > 33554432) return f;
    if (cid) {
        bp_val *map = bp_dict_get_resolved(doc, arena, font, "CIDToGIDMap");
        if (map && !named(map, "Identity")) {
            f->gids = bp_decode_stream(doc, arena, map, &f->gids_len);
            if (!f->gids || f->gids_len > 131072) return f;
        }
    }
    f->program = bp_decode_stream(doc, arena, file, &n);
    if (f->program && n && n <= 33554432) f->face = bp_embedded_open(f->program, n);
    if (!f->face) { free(f->program); f->program = NULL; }
#endif
    return f;
}

static size_t utf8(uint32_t c, uint8_t out[4]) {
    if (c < 128) { out[0] = (uint8_t)c; return 1; }
    size_t n = c < 2048 ? 2 : c < 65536 ? 3 : 4;
    for (size_t i = n - 1; i; i--) { out[i] = 128 | (c & 63); c >>= 6; }
    out[0] = (n == 2 ? 192 : n == 3 ? 224 : 240) | c;
    return n;
}

size_t bp_font_run(bp_pdf_font *f, const uint8_t *bytes, size_t len,
                   double size, double tc, double tw, const bp_font_paint *p,
                   char *text, size_t capacity, double *advance) {
    int step = f->cid ? 2 : 1;
    double x = 0;
    size_t used = 0;
    for (size_t i = 0; i + step <= len; i += step) {
        unsigned code = f->cid ? bytes[i] * 256u + bytes[i+1] : bytes[i];
        uint32_t cp = f->unicode ? bp_cmap_lookup(f->unicode, code, step) : 0;
        if (!cp) cp = f->cid ? code : f->encoding[code];
        if (!cp || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
        uint8_t buf[4];
        size_t n = utf8(cp, buf);
        if (text && n <= capacity - used) { memcpy(text + used, buf, n); used += n; }
        double width = f->widths ? bp_widths_get(f->widths, code) : -1;
        double dx = width < 0 ? size * 0.5 : width * size / 1000;
        if (p) {
            bp_mat origin = bp_mat_mul((bp_mat){1,0,0,1,x,0}, p->matrix);
            int gid = f->cid ? (int)code : -1;
            if (f->gids) gid = 2*code+1 < f->gids_len ? f->gids[2*code]*256 + f->gids[2*code+1] : 0;
            const float *rgb = p->rgb;
            bool drawn = f->face && (p->alpha <= 0 || bp_embedded_draw(f->face, gid, cp, code,
                bp_mat_mul((bp_mat){size,0,0,size,0,0}, origin), rgb[0], rgb[1], rgb[2],
                p->alpha, p->blend, p->clip, p->surface));
            if (!drawn) {
                double fallback = 0;
                bp_rast_draw_text(p->cache, p->base, buf, n, origin, size, rgb[0], rgb[1], rgb[2],
                                  p->alpha, p->blend, p->clip, p->surface, &fallback);
                if (width < 0 && fallback > 0) dx = fallback;
            }
        }
        x += dx + tc + (!f->cid && code == 32 ? tw : 0);
    }
    *advance = x;
    return used;
}
