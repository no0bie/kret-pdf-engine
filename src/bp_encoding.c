/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_encoding.h"
#include "bp_encoding_data.h"

static uint32_t glyph(const char *s) {
    size_t n = strcspn(s, ".");
    if (n == 1) return (unsigned char)*s;
    if (n > 63 || !n) return 0;
    char key[64];
    memcpy(key, s, n);
    key[n] = 0;
    if ((n == 7 && !strncmp(key, "uni", 3)) || (n >= 5 && n <= 7 && *key == 'u')) {
        char *end;
        unsigned long c = strtoul(key + (!strncmp(key, "uni", 3) ? 3 : 1), &end, 16);
        if (!*end && c <= 0x10ffff) return (uint32_t)c;
    }
    if (!strcmp(key, "f_i")) return 0xfb01;
    if (!strcmp(key, "f_l")) return 0xfb02;
    if (!strcmp(key, "f_f")) return 0xfb00;
    if (!strcmp(key, "f_f_i")) return 0xfb03;
    if (!strcmp(key, "f_f_l")) return 0xfb04;
    size_t lo = 0, hi = sizeof(names)/sizeof(names[0]);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int cmp = strcmp(key, names[mid].name);
        if (!cmp) return names[mid].cp;
        if (cmp < 0) hi = mid; else lo = mid + 1;
    }
    return 0;
}

void bp_encoding_init(bp_doc *doc, bp_arena *arena, bp_val *font, uint32_t out[256]) {
    bp_val *enc = bp_dict_get_resolved(doc, arena, font, "Encoding");
    bp_val *base = enc && enc->type == BP_VAL_DICT ? bp_dict_get_resolved(doc, arena, enc, "BaseEncoding") : enc;
    bp_val *bf = bp_dict_get_resolved(doc, arena, font, "BaseFont");
    const char *name = base && base->type == BP_VAL_NAME ? base->u.str.s : "";
    const uint16_t *table = standard;
    if (!strcmp(name, "MacRomanEncoding")) table = macroman;
    else if (!strcmp(name, "WinAnsiEncoding")) table = winansi;
    else if (!*name && bf && bf->type == BP_VAL_NAME) {
        const char *family = bf->u.str.s;
        if (strspn(family, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 6 && family[6] == '+') family += 7;
        if (!strncmp(family, "Symbol", 6) && (strchr("-,", family[6]) || !strcmp(family + 6, "MT")))
            table = symbol;
    }
    for (int i = 0; i < 256; i++) out[i] = table[i];
    if (!enc || enc->type != BP_VAL_DICT) return;
    bp_val *diff = bp_dict_get_resolved(doc, arena, enc, "Differences");
    if (!diff || diff->type != BP_VAL_ARRAY) return;
    int64_t code = 256;
    for (int i = 0; i < diff->u.arr.len; i++) {
        bp_val *v = bp_resolve(doc, arena, diff->u.arr.items[i]);
        if (!v) continue;
        if (v->type == BP_VAL_INT) code = v->u.i;
        else if (v->type == BP_VAL_NAME && code >= 0 && code < 256) out[code++] = glyph(v->u.str.s);
    }
}
