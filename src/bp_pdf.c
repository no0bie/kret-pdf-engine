/* SPDX-License-Identifier: AGPL-3.0-only */
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <sched.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bp_internal.h"
#include "bp_docfonts.h"
#include "bp_pagecache.h"
#include "bp_prefetch.h"
#include "bp_layout.h"
#include "bp_par_flate.h"
#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef BP_USE_ZLIB_NG
#include <zlib-ng.h>
typedef zng_stream bp_zstream;
#define bp_inflateInit(s)      zng_inflateInit(s)
#define bp_inflateInit2(s, w)  zng_inflateInit2((s), (w))
#define bp_inflate(s, f)       zng_inflate((s), (f))
#define bp_inflateReset(s)     zng_inflateReset(s)
#define bp_inflateEnd(s)       zng_inflateEnd(s)
#else
#include <zlib.h>
typedef z_stream bp_zstream;
#define bp_inflateInit(s)      inflateInit(s)
#define bp_inflateInit2(s, w)  inflateInit2((s), (w))
#define bp_inflate(s, f)       inflate((s), (f))
#define bp_inflateReset(s)     inflateReset(s)
#define bp_inflateEnd(s)       inflateEnd(s)
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

static void *bp_vm_alloc(size_t sz) {
    if (sz == 0) sz = 4096;
#ifdef _WIN32
    return VirtualAlloc(NULL, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
#endif
}

static void bp_vm_free(void *p, size_t sz) {
#ifdef _WIN32
    (void)sz;
    if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
    if (p && sz > 0) munmap(p, sz);
#endif
}

static void *bp_vm_realloc(void *p, size_t old_sz, size_t new_sz) {
    void *np = bp_vm_alloc(new_sz);
    if (!np) return NULL;
    if (p && old_sz > 0) {
        size_t copy = old_sz < new_sz ? old_sz : new_sz;
        memcpy(np, p, copy);
        bp_vm_free(p, old_sz);
    }
    return np;
}

static bool pread_all(int fd, uint8_t *dst, size_t n, size_t off) {
    int64_t r = bp_pread_fd(fd, dst, n, (uint64_t)off);
    return r >= 0 && (size_t)r == n;
}

/* ==================== Character Classification & Helpers ==================== */

#define BP_CC_WS     1u
#define BP_CC_DEL    2u
#define BP_CC_SEP    3u
#define BP_CC_DIG    4u
#define BP_CC_UNSAFE 8u

static const uint8_t k_pdf_cls[256] = {
    [0x00] = BP_CC_WS,
    [0x09] = BP_CC_WS,
    [0x0A] = BP_CC_WS,
    [0x0C] = BP_CC_WS,
    [0x0D] = BP_CC_WS,
    [0x20] = BP_CC_WS,
    ['#']  = BP_CC_UNSAFE,
    ['%']  = BP_CC_DEL | BP_CC_UNSAFE,
    ['(']  = BP_CC_DEL | BP_CC_UNSAFE,
    [')']  = BP_CC_DEL | BP_CC_UNSAFE,
    ['/']  = BP_CC_DEL,
    ['0']  = BP_CC_DIG, ['1'] = BP_CC_DIG, ['2'] = BP_CC_DIG, ['3'] = BP_CC_DIG, ['4'] = BP_CC_DIG,
    ['5']  = BP_CC_DIG, ['6'] = BP_CC_DIG, ['7'] = BP_CC_DIG, ['8'] = BP_CC_DIG, ['9'] = BP_CC_DIG,
    ['<']  = BP_CC_DEL | BP_CC_UNSAFE,
    ['>']  = BP_CC_DEL | BP_CC_UNSAFE,
    ['[']  = BP_CC_DEL,
    [']']  = BP_CC_DEL,
    ['{']  = BP_CC_DEL,
    ['}']  = BP_CC_DEL,
};

static inline bool is_pdf_ws(uint8_t c) {
    return (k_pdf_cls[c] & BP_CC_WS) != 0;
}

static inline bool is_pdf_sep(uint8_t c) {
    return (k_pdf_cls[c] & BP_CC_SEP) != 0;
}

static inline int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void skip_ws_comments(const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos;
    while (p < len) {
        uint8_t c = buf[p];
        if (is_pdf_ws(c)) {
            p++;
        } else if (c == '%') {
            p++;
            while (p < len && buf[p] != '\n' && buf[p] != '\r') p++;
        } else {
            break;
        }
    }
    *pos = p;
}

static void set_err(char *err_buf, size_t err_cap, const char *msg) {
    if (!err_buf || err_cap == 0) return;
    size_t n = strlen(msg);
    if (n >= err_cap) n = err_cap - 1;
    memcpy(err_buf, msg, n);
    err_buf[n] = '\0';
}

/* Safe double parser that never reads past buf + len */
static double safe_parse_double(const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos;
    if (len - p >= 64) {
        const char *end = NULL;
        double v = bp_fast_atod((const char *)(buf + p), &end);
        size_t adv = (size_t)(end - (const char *)(buf + p));
        if (p + adv > len) adv = len - p;
        *pos = p + adv;
        return v;
    }
    char tmp[64];
    size_t n = len - p;
    if (n > 63) n = 63;
    memcpy(tmp, buf + p, n);
    tmp[n] = '\0';
    const char *end = NULL;
    double v = bp_fast_atod(tmp, &end);
    *pos = p + (size_t)(end - tmp);
    return v;
}

/* ==================== PDF Value Allocation & Parsing ==================== */

static bp_val *alloc_val(bp_arena *arena, bp_val_type type) {
    bp_val *v = (bp_val *)bp_arena_alloc(arena, sizeof(bp_val));
    if (!v) return NULL;
    memset(v, 0, sizeof(*v));
    v->type = type;
    return v;
}

static bp_val *parse_obj_depth(bp_doc *doc, bp_arena *arena, const uint8_t *buf,
                               size_t len, size_t *pos, int depth, int cur_obj_num);

static bool parse_uint_token(const uint8_t *buf, size_t len, size_t *pos, int64_t *out) {
    size_t p = *pos;
    if (p >= len || buf[p] < '0' || buf[p] > '9') return false;
    uint64_t v = 0;
    while (p < len && buf[p] >= '0' && buf[p] <= '9') {
        if (v > (uint64_t)INT64_MAX / 10ULL) return false;
        v = v * 10ULL + (uint64_t)(buf[p] - '0');
        p++;
    }
    if (p < len && !is_pdf_sep(buf[p])) return false;
    *pos = p;
    *out = (int64_t)v;
    return true;
}

static bp_val *parse_name(bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos + 1; /* skip '/' */
    size_t start = p;
    bool has_hex = false;
    while (p < len && !is_pdf_sep(buf[p])) {
        if (buf[p] == '#') has_hex = true;
        p++;
    }
    *pos = p;
    size_t raw_len = p - start;
    bp_val *v = alloc_val(arena, BP_VAL_NAME);
    if (!v) return NULL;

    if (!has_hex) {
        v->u.str.s = bp_arena_strdup(arena, (const char *)(buf + start), raw_len);
        v->u.str.len = raw_len;
        return v;
    }

    char *dst = (char *)bp_arena_alloc(arena, raw_len + 1);
    if (!dst) return NULL;
    size_t out_n = 0;
    for (size_t i = start; i < p; i++) {
        if (buf[i] == '#' && i + 2 < p) {
            int h1 = hex_val(buf[i + 1]);
            int h2 = hex_val(buf[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                dst[out_n++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        }
        dst[out_n++] = (char)buf[i];
    }
    dst[out_n] = '\0';
    v->u.str.s = dst;
    v->u.str.len = out_n;
    return v;
}

static bp_val *parse_literal_string(bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos + 1; /* skip '(' */
    uint8_t stack_buf[512];
    uint8_t *out = stack_buf;
    size_t out_len = 0;
    size_t out_cap = sizeof(stack_buf);
    bool heap_alloc = false;
    int paren_depth = 1;

    while (p < len && paren_depth > 0) {
        uint8_t c = buf[p++];
        uint8_t emit = 0;
        bool do_emit = true;

        if (c == '(') {
            paren_depth++;
            emit = '(';
        } else if (c == ')') {
            paren_depth--;
            if (paren_depth == 0) break;
            emit = ')';
        } else if (c == '\\') {
            if (p >= len) break;
            uint8_t e = buf[p++];
            switch (e) {
                case 'n': emit = '\n'; break;
                case 'r': emit = '\r'; break;
                case 't': emit = '\t'; break;
                case 'b': emit = '\b'; break;
                case 'f': emit = '\f'; break;
                case '(': emit = '('; break;
                case ')': emit = ')'; break;
                case '\\': emit = '\\'; break;
                case '\r':
                    if (p < len && buf[p] == '\n') p++;
                    do_emit = false;
                    break;
                case '\n':
                    do_emit = false;
                    break;
                default:
                    if (e >= '0' && e <= '7') {
                        int oct = e - '0';
                        for (int k = 0; k < 2 && p < len && buf[p] >= '0' && buf[p] <= '7'; k++) {
                            oct = (oct << 3) | (buf[p++] - '0');
                        }
                        emit = (uint8_t)(oct & 0xFF);
                    } else {
                        emit = e;
                    }
                    break;
            }
        } else if (c == '\r') {
            if (p < len && buf[p] == '\n') p++;
            emit = '\n';
        } else {
            emit = c;
        }

        if (do_emit) {
            if (out_len == out_cap) {
                size_t new_cap = out_cap * 2;
                uint8_t *nb = (uint8_t *)malloc(new_cap);
                if (!nb) {
                    if (heap_alloc) free(out);
                    return NULL;
                }
                memcpy(nb, out, out_len);
                if (heap_alloc) free(out);
                out = nb;
                out_cap = new_cap;
                heap_alloc = true;
            }
            out[out_len++] = emit;
        }
    }

    *pos = p;
    bp_val *v = alloc_val(arena, BP_VAL_STR);
    if (v) {
        v->u.str.s = bp_arena_strdup(arena, (const char *)out, out_len);
        v->u.str.len = out_len;
    }
    if (heap_alloc) free(out);
    return v;
}

static bp_val *parse_hex_string(bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos + 1; /* skip '<' */
    uint8_t stack_buf[256];
    uint8_t *out = stack_buf;
    size_t out_len = 0;
    size_t out_cap = sizeof(stack_buf);
    bool heap_alloc = false;
    int hi = -1;

    while (p < len) {
        uint8_t c = buf[p++];
        if (c == '>') break;
        if (is_pdf_ws(c)) continue;
        int d = hex_val(c);
        if (d < 0) continue;
        if (hi < 0) {
            hi = d;
        } else {
            uint8_t byte = (uint8_t)((hi << 4) | d);
            hi = -1;
            if (out_len == out_cap) {
                size_t new_cap = out_cap * 2;
                uint8_t *nb = (uint8_t *)malloc(new_cap);
                if (!nb) {
                    if (heap_alloc) free(out);
                    return NULL;
                }
                memcpy(nb, out, out_len);
                if (heap_alloc) free(out);
                out = nb;
                out_cap = new_cap;
                heap_alloc = true;
            }
            out[out_len++] = byte;
        }
    }
    if (hi >= 0) {
        if (out_len == out_cap) {
            uint8_t *nb = (uint8_t *)malloc(out_cap + 1);
            if (!nb) {
                if (heap_alloc) free(out);
                return NULL;
            }
            memcpy(nb, out, out_len);
            if (heap_alloc) free(out);
            out = nb;
            heap_alloc = true;
        }
        out[out_len++] = (uint8_t)(hi << 4);
    }

    *pos = p;
    bp_val *v = alloc_val(arena, BP_VAL_STR);
    if (v) {
        v->u.str.s = bp_arena_strdup(arena, (const char *)out, out_len);
        v->u.str.len = out_len;
    }
    if (heap_alloc) free(out);
    return v;
}

static bp_val *parse_array(bp_doc *doc, bp_arena *arena, const uint8_t *buf,
                           size_t len, size_t *pos, int depth, int cur_obj_num) {
    *pos += 1; /* skip '[' */
    bp_val *stack_items[64];
    bp_val **items = stack_items;
    int count = 0;
    int cap = 64;
    bool heap_alloc = false;

    for (;;) {
        skip_ws_comments(buf, len, pos);
        if (*pos >= len) break;
        if (buf[*pos] == ']') {
            *pos += 1;
            break;
        }
        size_t before = *pos;
        bp_val *elem = parse_obj_depth(doc, arena, buf, len, pos, depth + 1, cur_obj_num);
        if (!elem) {
            if (*pos == before) *pos += 1;
            continue;
        }
        if (count == cap) {
            int new_cap = cap * 2;
            bp_val **ni = (bp_val **)malloc((size_t)new_cap * sizeof(bp_val *));
            if (!ni) {
                if (heap_alloc) free(items);
                return NULL;
            }
            memcpy(ni, items, (size_t)count * sizeof(bp_val *));
            if (heap_alloc) free(items);
            items = ni;
            cap = new_cap;
            heap_alloc = true;
        }
        items[count++] = elem;
    }

    bp_val *v = alloc_val(arena, BP_VAL_ARRAY);
    if (v) {
        v->u.arr.len = count;
        v->u.arr.cap = count;
        if (count > 0) {
            v->u.arr.items = (bp_val **)bp_arena_alloc(arena, (size_t)count * sizeof(bp_val *));
            if (v->u.arr.items) {
                memcpy(v->u.arr.items, items, (size_t)count * sizeof(bp_val *));
            } else {
                v->u.arr.len = 0;
            }
        }
    }
    if (heap_alloc) free(items);
    return v;
}

static bp_val *load_obj_depth(bp_doc *doc, bp_arena *arena, int obj_num, int depth);

static bp_val *parse_dict_and_stream(bp_doc *doc, bp_arena *arena, const uint8_t *buf,
                                     size_t len, size_t *pos, int depth, int cur_obj_num) {
    *pos += 2; /* skip "<<" */
    bp_dict_kv stack_kvs[32];
    bp_dict_kv *kvs = stack_kvs;
    int count = 0;
    int cap = 32;
    bool heap_alloc = false;
    /* Open-addressing hash table (0 = empty, idx + 1 = kvs[idx]) activated once
     * count >= 32 so huge dictionaries (e.g. 400k keys) parse in O(N), not O(N^2). */
    int *ht = NULL;
    int ht_cap = 0;

    for (;;) {
        skip_ws_comments(buf, len, pos);
        if (*pos + 1 < len && buf[*pos] == '>' && buf[*pos + 1] == '>') {
            *pos += 2;
            break;
        }
        if (*pos >= len) break;

        if (buf[*pos] != '/') {
            /* Recover from unexpected token */
            size_t before = *pos;
            (void)parse_obj_depth(doc, arena, buf, len, pos, depth + 1, cur_obj_num);
            if (*pos == before) *pos += 1;
            continue;
        }

        bp_val *key_val = parse_name(arena, buf, len, pos);
        if (!key_val) break;

        skip_ws_comments(buf, len, pos);
        if (*pos + 1 < len && buf[*pos] == '>' && buf[*pos + 1] == '>') {
            *pos += 2;
            break;
        }

        size_t before = *pos;
        bp_val *val = parse_obj_depth(doc, arena, buf, len, pos, depth + 1, cur_obj_num);
        if (!val) {
            if (*pos == before) *pos += 1;
            continue;
        }

        /* Update existing key if duplicated, else append */
        int found = -1;
        uint32_t kh = 0;
        if (ht) {
            const unsigned char *ks = (const unsigned char *)key_val->u.str.s;
            kh = 2166136261u;
            for (; *ks; ks++) kh = (kh ^ *ks) * 16777619u;
            int mask = ht_cap - 1;
            int slot = (int)(kh & (uint32_t)mask);
            while (ht[slot] != 0) {
                int idx = ht[slot] - 1;
                if (strcmp(kvs[idx].key, key_val->u.str.s) == 0) {
                    found = idx;
                    break;
                }
                slot = (slot + 1) & mask;
            }
        } else {
            for (int i = 0; i < count; i++) {
                if (strcmp(kvs[i].key, key_val->u.str.s) == 0) {
                    found = i;
                    break;
                }
            }
        }
        if (found >= 0) {
            kvs[found].val = val;
        } else {
            if (count == cap) {
                int new_cap = cap * 2;
                bp_dict_kv *nk = (bp_dict_kv *)malloc((size_t)new_cap * sizeof(bp_dict_kv));
                if (!nk) {
                    free(ht);
                    if (heap_alloc) free(kvs);
                    return NULL;
                }
                memcpy(nk, kvs, (size_t)count * sizeof(bp_dict_kv));
                if (heap_alloc) free(kvs);
                kvs = nk;
                cap = new_cap;
                heap_alloc = true;
            }
            kvs[count].key = key_val->u.str.s;
            kvs[count].val = val;
            int new_idx = count++;
            if (!ht && count >= 32) {
                ht_cap = 128;
                ht = (int *)calloc((size_t)ht_cap, sizeof(int));
                if (ht) {
                    int mask = ht_cap - 1;
                    for (int i = 0; i < count; i++) {
                        const unsigned char *ks = (const unsigned char *)kvs[i].key;
                        uint32_t h = 2166136261u;
                        for (; *ks; ks++) h = (h ^ *ks) * 16777619u;
                        int slot = (int)(h & (uint32_t)mask);
                        while (ht[slot] != 0) slot = (slot + 1) & mask;
                        ht[slot] = i + 1;
                    }
                }
            } else if (ht) {
                if (count * 2 >= ht_cap) {
                    int new_hcap = ht_cap * 2;
                    int *nht = (int *)calloc((size_t)new_hcap, sizeof(int));
                    if (nht) {
                        int mask = new_hcap - 1;
                        for (int i = 0; i < count; i++) {
                            const unsigned char *ks = (const unsigned char *)kvs[i].key;
                            uint32_t h = 2166136261u;
                            for (; *ks; ks++) h = (h ^ *ks) * 16777619u;
                            int slot = (int)(h & (uint32_t)mask);
                            while (nht[slot] != 0) slot = (slot + 1) & mask;
                            nht[slot] = i + 1;
                        }
                        free(ht);
                        ht = nht;
                        ht_cap = new_hcap;
                    } else {
                        free(ht);
                        ht = NULL;
                        ht_cap = 0;
                    }
                } else {
                    int mask = ht_cap - 1;
                    int slot = (int)(kh & (uint32_t)mask);
                    while (ht[slot] != 0) slot = (slot + 1) & mask;
                    ht[slot] = new_idx + 1;
                }
            }
        }
    }
    free(ht);

    bp_val *dict_val = alloc_val(arena, BP_VAL_DICT);
    if (dict_val) {
        dict_val->u.dict.len = count;
        dict_val->u.dict.cap = count;
        if (count > 0) {
            dict_val->u.dict.kvs = (bp_dict_kv *)bp_arena_alloc(arena, (size_t)count * sizeof(bp_dict_kv));
            if (dict_val->u.dict.kvs) {
                memcpy(dict_val->u.dict.kvs, kvs, (size_t)count * sizeof(bp_dict_kv));
            } else {
                dict_val->u.dict.len = 0;
            }
        }
    }
    if (heap_alloc) free(kvs);
    if (!dict_val) return NULL;

    /* Check if followed by "stream" keyword (only valid on direct doc->data objects;
     * cur_obj_num == -2 means dict-only peek during xref repair). */
    if (cur_obj_num != -2 && doc && buf >= doc->data && buf <= doc->data + doc->data_len) {
        size_t sp = *pos;
        skip_ws_comments(buf, len, &sp);
        if (sp + 6 <= len && memcmp(buf + sp, "stream", 6) == 0) {
            size_t eol = sp + 6;
            while (eol < len && (buf[eol] == ' ' || buf[eol] == '\t')) eol++;
            if (eol + 1 < len && buf[eol] == '\r' && buf[eol + 1] == '\n') {
                eol += 2;
            } else if (eol < len && (buf[eol] == '\n' || buf[eol] == '\r')) {
                eol += 1;
            } else {
                return dict_val;
            }

            size_t data_off = (size_t)((buf + eol) - doc->data);
            size_t slen = 0;
            bool have_len = false;
            bp_val *lv = bp_dict_get(dict_val, "Length");
            if (lv) {
                if (lv->type == BP_VAL_INT && lv->u.i >= 0) {
                    slen = (size_t)lv->u.i;
                    have_len = true;
                } else if (lv->type == BP_VAL_REF && depth < 12 && lv->u.ref.num != cur_obj_num) {
                    bp_val *rlv = load_obj_depth(doc, arena, lv->u.ref.num, depth + 1);
                    if (rlv && rlv->type == BP_VAL_INT && rlv->u.i >= 0) {
                        slen = (size_t)rlv->u.i;
                        have_len = true;
                    }
                }
            }

            if (have_len) {
                if (data_off + slen > doc->data_len) {
                    slen = (data_off < doc->data_len) ? (doc->data_len - data_off) : 0;
                }
                /* Verify that "endstream" actually appears after eol + slen; if
                 * /Length was truncated in a malformed PDF, scan forward for it. */
                size_t chk = eol + slen;
                while (chk < len && (buf[chk] == '\r' || buf[chk] == '\n' ||
                                     buf[chk] == ' '  || buf[chk] == '\t')) chk++;
                if (!(chk + 9 <= len && memcmp(buf + chk, "endstream", 9) == 0)) {
                    size_t scan = eol + slen;
                    size_t scan_lim = (len - scan > 1024u * 1024u) ? (scan + 1024u * 1024u) : len;
                    while (scan + 9 <= scan_lim) {
                        if (memcmp(buf + scan, "endstream", 9) == 0) {
                            size_t end_data = scan;
                            if (end_data > eol && buf[end_data - 1] == '\n') end_data--;
                            if (end_data > eol && buf[end_data - 1] == '\r') end_data--;
                            slen = end_data - eol;
                            break;
                        }
                        if (scan + 6 <= scan_lim && memcmp(buf + scan, "endobj", 6) == 0 &&
                            (scan == eol || is_pdf_ws(buf[scan - 1]))) {
                            break;
                        }
                        scan++;
                    }
                }
            } else {
                /* Fallback scan for endstream (bounded at endobj so missing endstream is O(1)) */
                size_t scan = eol;
                size_t scan_lim = (len - scan > 1024u * 1024u) ? (scan + 1024u * 1024u) : len;
                while (scan + 9 <= scan_lim) {
                    if (memcmp(buf + scan, "endstream", 9) == 0) break;
                    if (scan + 6 <= scan_lim && memcmp(buf + scan, "endobj", 6) == 0 &&
                        (scan == eol || is_pdf_ws(buf[scan - 1]))) break;
                    scan++;
                }
                size_t end_data = scan;
                if (end_data > eol && buf[end_data - 1] == '\n') end_data--;
                if (end_data > eol && buf[end_data - 1] == '\r') end_data--;
                slen = end_data - eol;
            }

            *pos = eol + slen;
            bp_val *stm = alloc_val(arena, BP_VAL_STREAM);
            if (!stm) return NULL;
            stm->u.stream.dict = dict_val;
            stm->u.stream.data_off = data_off;
            stm->u.stream.data_len = slen;
            stm->u.stream.obj_num = cur_obj_num;
            return stm;
        }
    }

    return dict_val;
}

static bp_val *parse_num_or_ref(bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos) {
    size_t start = *pos;
    size_t p = start;
    bool has_sign = false;
    bool has_dot = false;
    bool has_exp = false;

    if (p < len && (buf[p] == '+' || buf[p] == '-')) {
        has_sign = true;
        p++;
    }
    size_t digits_start = p;
    while (p < len && buf[p] >= '0' && buf[p] <= '9') p++;
    if (p < len && buf[p] == '.') {
        has_dot = true;
        p++;
        while (p < len && buf[p] >= '0' && buf[p] <= '9') p++;
    }
    if (p > digits_start && p < len && (buf[p] == 'e' || buf[p] == 'E')) {
        size_t ep = p + 1;
        if (ep < len && (buf[ep] == '+' || buf[ep] == '-')) ep++;
        if (ep < len && buf[ep] >= '0' && buf[ep] <= '9') {
            has_exp = true;
            p = ep;
            while (p < len && buf[p] >= '0' && buf[p] <= '9') p++;
        }
    }

    if (p == start || (has_sign && p == start + 1 && !has_dot)) {
        return NULL;
    }

    if (!has_sign && !has_dot && !has_exp) {
        /* Integer: check for indirect reference N G R */
        uint64_t iv = 0;
        bool overflow = false;
        for (size_t k = start; k < p; k++) {
            uint64_t d = (uint64_t)(buf[k] - '0');
            if (iv > ((uint64_t)INT64_MAX - d) / 10ULL) {
                overflow = true;
                break;
            }
            iv = iv * 10ULL + d;
        }

        if (!overflow && iv <= (uint64_t)INT_MAX) {
            size_t look = p;
            skip_ws_comments(buf, len, &look);
            int64_t gen = 0;
            if (parse_uint_token(buf, len, &look, &gen) && gen >= 0 && gen <= INT_MAX) {
                skip_ws_comments(buf, len, &look);
                if (look < len && buf[look] == 'R' && (look + 1 >= len || is_pdf_sep(buf[look + 1]))) {
                    *pos = look + 1;
                    bp_val *rv = alloc_val(arena, BP_VAL_REF);
                    if (rv) {
                        rv->u.ref.num = (int)iv;
                        rv->u.ref.gen = (int)gen;
                    }
                    return rv;
                }
            }
        }

        *pos = p;
        if (!overflow) {
            bp_val *v = alloc_val(arena, BP_VAL_INT);
            if (v) v->u.i = (int64_t)iv;
            return v;
        }
        size_t tmp_p = start;
        double dv = safe_parse_double(buf, len, &tmp_p);
        bp_val *v = alloc_val(arena, BP_VAL_REAL);
        if (v) v->u.r = dv;
        return v;
    }

    if (!has_dot && !has_exp) {
        /* Signed integer */
        bool neg = (buf[start] == '-');
        uint64_t iv = 0;
        bool overflow = false;
        for (size_t k = start + 1; k < p; k++) {
            uint64_t d = (uint64_t)(buf[k] - '0');
            uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
            if (iv > (limit - d) / 10ULL) {
                overflow = true;
                break;
            }
            iv = iv * 10ULL + d;
        }
        *pos = p;
        if (!overflow) {
            bp_val *v = alloc_val(arena, BP_VAL_INT);
            if (v) {
                if (neg) {
                    v->u.i = (iv == (uint64_t)INT64_MAX + 1ULL) ? INT64_MIN : -(int64_t)iv;
                } else {
                    v->u.i = (int64_t)iv;
                }
            }
            return v;
        }
        size_t tmp_p = start;
        double dv = safe_parse_double(buf, len, &tmp_p);
        bp_val *v = alloc_val(arena, BP_VAL_REAL);
        if (v) v->u.r = dv;
        return v;
    }

    size_t tmp_p = start;
    double dv = safe_parse_double(buf, len, &tmp_p);
    *pos = tmp_p;
    bp_val *v = alloc_val(arena, BP_VAL_REAL);
    if (v) v->u.r = dv;
    return v;
}

static bp_val *parse_obj_depth(bp_doc *doc, bp_arena *arena, const uint8_t *buf,
                               size_t len, size_t *pos, int depth, int cur_obj_num) {
    if (!arena || !buf || !pos || depth > 256) return NULL;
    skip_ws_comments(buf, len, pos);
    size_t p = *pos;
    if (p >= len) return NULL;

    uint8_t c = buf[p];
    if (c == '/') return parse_name(arena, buf, len, pos);
    if (c == '(') return parse_literal_string(arena, buf, len, pos);
    if (c == '<') {
        if (p + 1 < len && buf[p + 1] == '<') {
            return parse_dict_and_stream(doc, arena, buf, len, pos, depth, cur_obj_num);
        }
        return parse_hex_string(arena, buf, len, pos);
    }
    if (c == '[') return parse_array(doc, arena, buf, len, pos, depth, cur_obj_num);
    if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') {
        return parse_num_or_ref(arena, buf, len, pos);
    }
    if (p + 4 <= len && memcmp(buf + p, "true", 4) == 0 && (p + 4 >= len || is_pdf_sep(buf[p + 4]))) {
        *pos = p + 4;
        bp_val *v = alloc_val(arena, BP_VAL_BOOL);
        if (v) v->u.b = 1;
        return v;
    }
    if (p + 5 <= len && memcmp(buf + p, "false", 5) == 0 && (p + 5 >= len || is_pdf_sep(buf[p + 5]))) {
        *pos = p + 5;
        bp_val *v = alloc_val(arena, BP_VAL_BOOL);
        if (v) v->u.b = 0;
        return v;
    }
    if (p + 4 <= len && memcmp(buf + p, "null", 4) == 0 && (p + 4 >= len || is_pdf_sep(buf[p + 4]))) {
        *pos = p + 4;
        return alloc_val(arena, BP_VAL_NULL);
    }
    return NULL;
}

bp_val *bp_parse_obj_at(bp_doc *doc, bp_arena *arena, const uint8_t *buf, size_t len, size_t *pos) {
    return parse_obj_depth(doc, arena, buf, len, pos, 0, -1);
}

/* ==================== ObjStm LRU Cache & Object Loading ==================== */

static void free_objstm_slot(bp_objstm_slot *s) {
    free(s->buf);
    free(s->obj_nums);
    free(s->obj_offs);
    memset(s, 0, sizeof(*s));
    s->stm_obj_num = -1;
}

static _Thread_local int tls_objstm_active[16];
static _Thread_local int tls_objstm_depth = 0;

static bool decode_objstm(bp_doc *doc, int stm_num, int depth, bp_objstm_slot *out_slot) {
    memset(out_slot, 0, sizeof(*out_slot));
    out_slot->stm_obj_num = -1;

    if (tls_objstm_depth >= 16) return false;
    for (int i = 0; i < tls_objstm_depth; i++) {
        if (tls_objstm_active[i] == stm_num) return false;
    }
    tls_objstm_active[tls_objstm_depth++] = stm_num;

    bp_arena tmp_arena;
    bp_arena_init(&tmp_arena, 8192);
    bp_val *stm_val = load_obj_depth(doc, &tmp_arena, stm_num, depth + 1);
    if (!stm_val || stm_val->type != BP_VAL_STREAM) {
        bp_arena_free(&tmp_arena);
        tls_objstm_depth--;
        return false;
    }

    bp_val *nv = bp_dict_get_resolved(doc, &tmp_arena, stm_val->u.stream.dict, "N");
    bp_val *fv = bp_dict_get_resolved(doc, &tmp_arena, stm_val->u.stream.dict, "First");
    int n_objs = (int)bp_val_int(nv, 0);
    int64_t first_off = bp_val_int(fv, -1);
    if (n_objs <= 0 || first_off < 0) {
        bp_arena_free(&tmp_arena);
        tls_objstm_depth--;
        return false;
    }

    size_t dec_len = 0;
    uint8_t *dec_buf = bp_decode_stream(doc, &tmp_arena, stm_val, &dec_len);
    bp_arena_free(&tmp_arena);
    tls_objstm_depth--;
    if (!dec_buf || (size_t)first_off > dec_len) {
        free(dec_buf);
        return false;
    }

    int *obj_nums = (int *)malloc((size_t)n_objs * sizeof(int));
    size_t *obj_offs = (size_t *)malloc((size_t)n_objs * sizeof(size_t));
    if (!obj_nums || !obj_offs) {
        free(dec_buf);
        free(obj_nums);
        free(obj_offs);
        return false;
    }

    size_t pos = 0;
    size_t hdr_limit = (size_t)first_off;
    for (int i = 0; i < n_objs; i++) {
        skip_ws_comments(dec_buf, hdr_limit, &pos);
        int64_t onum = 0, ooff = 0;
        if (!parse_uint_token(dec_buf, hdr_limit, &pos, &onum)) {
            free(dec_buf);
            free(obj_nums);
            free(obj_offs);
            return false;
        }
        skip_ws_comments(dec_buf, hdr_limit, &pos);
        if (!parse_uint_token(dec_buf, hdr_limit, &pos, &ooff)) {
            free(dec_buf);
            free(obj_nums);
            free(obj_offs);
            return false;
        }
        obj_nums[i] = (int)onum;
        obj_offs[i] = (size_t)ooff;
    }

    out_slot->stm_obj_num = stm_num;
    out_slot->buf = dec_buf;
    out_slot->buf_len = dec_len;
    out_slot->n_objs = n_objs;
    out_slot->first_off = (size_t)first_off;
    out_slot->obj_nums = obj_nums;
    out_slot->obj_offs = obj_offs;
    return true;
}

static bp_val *load_from_objstm(bp_doc *doc, bp_arena *arena, int stm_num, uint32_t idx, int depth) {
    pthread_mutex_lock(&doc->cache_mu);
    bp_objstm_slot *hit = NULL;
    for (int i = 0; i < BP_OBJSTM_CACHE_SLOTS; i++) {
        if (doc->objstm_cache[i].stm_obj_num == stm_num) {
            hit = &doc->objstm_cache[i];
            break;
        }
    }

    if (hit) {
        hit->lru_tick = ++doc->objstm_tick;
        if (idx >= (uint32_t)hit->n_objs) {
            pthread_mutex_unlock(&doc->cache_mu);
            return NULL;
        }
        size_t pos = hit->first_off + hit->obj_offs[idx];
        bp_val *res = (pos < hit->buf_len)
            ? parse_obj_depth(doc, arena, hit->buf, hit->buf_len, &pos, 0, -1)
            : NULL;
        pthread_mutex_unlock(&doc->cache_mu);
        return res;
    }
    pthread_mutex_unlock(&doc->cache_mu);

    bp_objstm_slot new_slot;
    if (!decode_objstm(doc, stm_num, depth, &new_slot)) {
        return NULL;
    }

    pthread_mutex_lock(&doc->cache_mu);
    int max_slots = BP_OBJSTM_CACHE_SLOTS;
    if (doc->mem_budget_bytes > 0) {
        if (doc->mem_budget_bytes <= 48u * 1024u * 1024u) max_slots = 2;
        else if (doc->mem_budget_bytes <= 128u * 1024u * 1024u) max_slots = 4;
    }
    /* Re-check in case another thread inserted while unlocked */
    for (int i = 0; i < max_slots; i++) {
        if (doc->objstm_cache[i].stm_obj_num == stm_num) {
            hit = &doc->objstm_cache[i];
            break;
        }
    }
    if (hit) {
        free_objstm_slot(&new_slot);
    } else {
        int evict = 0;
        uint64_t best_tick = UINT64_MAX;
        for (int i = 0; i < max_slots; i++) {
            if (doc->objstm_cache[i].stm_obj_num < 0) {
                evict = i;
                break;
            }
            if (doc->objstm_cache[i].lru_tick < best_tick) {
                best_tick = doc->objstm_cache[i].lru_tick;
                evict = i;
            }
        }
        free_objstm_slot(&doc->objstm_cache[evict]);
        doc->objstm_cache[evict] = new_slot;
        hit = &doc->objstm_cache[evict];
    }

    hit->lru_tick = ++doc->objstm_tick;
    if (idx >= (uint32_t)hit->n_objs) {
        pthread_mutex_unlock(&doc->cache_mu);
        return NULL;
    }
    size_t pos = hit->first_off + hit->obj_offs[idx];
    bp_val *res = (pos < hit->buf_len)
        ? parse_obj_depth(doc, arena, hit->buf, hit->buf_len, &pos, 0, -1)
        : NULL;
    pthread_mutex_unlock(&doc->cache_mu);
    return res;
}

static inline bp_xref_entry bp_xref_get(const bp_doc *doc, int obj_num) {
    if (doc->xref32) {
        uint32_t v = doc->xref32[obj_num];
        if (v == 0u) return 0ULL;
        if ((v & 0x80000000u) == 0u) {
            return BP_XREF_MAKE(1, (uint64_t)v, 0ULL);
        }
        uint32_t slot = (v >> 14) & 0x1FFFFu;
        uint32_t idx = v & 0x3FFFu;
        int32_t stm_num = (slot > 0u && (int)slot <= doc->xref32_n_stms) ? doc->xref32_stms[slot] : 0;
        return BP_XREF_MAKE(2, (uint64_t)(uint32_t)stm_num, (uint64_t)idx);
    }
    return doc->xref[obj_num];
}

static bp_val *load_obj_depth(bp_doc *doc, bp_arena *arena, int obj_num, int depth) {
    if (!doc || !arena || obj_num <= 0 || obj_num >= doc->xref_cap || depth > 32) {
        return NULL;
    }
    bp_xref_entry e = bp_xref_get(doc, obj_num);
    int type = BP_XREF_TYPE(e);
    if (type == 0) return NULL;

    if (type == 1) {
        size_t off = (size_t)BP_XREF_HIGH(e);
        if (off >= doc->data_len) return NULL;

        size_t pos = off;
        skip_ws_comments(doc->data, doc->data_len, &pos);
        int64_t onum = 0, ogen = 0;
        if (!parse_uint_token(doc->data, doc->data_len, &pos, &onum)) return NULL;
        skip_ws_comments(doc->data, doc->data_len, &pos);
        if (!parse_uint_token(doc->data, doc->data_len, &pos, &ogen)) return NULL;
        skip_ws_comments(doc->data, doc->data_len, &pos);
        if (pos + 3 > doc->data_len || memcmp(doc->data + pos, "obj", 3) != 0) return NULL;
        if (pos + 3 < doc->data_len && !is_pdf_sep(doc->data[pos + 3])) return NULL;
        pos += 3;

        skip_ws_comments(doc->data, doc->data_len, &pos);
        if (pos + 6 <= doc->data_len && memcmp(doc->data + pos, "endobj", 6) == 0 &&
            (pos + 6 >= doc->data_len || is_pdf_sep(doc->data[pos + 6]))) {
            return alloc_val(arena, BP_VAL_NULL);
        }
        bp_val *parsed = NULL;
        /* Tolerate single-byte corrupted dict opener like "E< /Key ... >>" */
        if (pos + 2 < doc->data_len && doc->data[pos] != '<' && doc->data[pos + 1] == '<') {
            size_t probe = pos + 2;
            skip_ws_comments(doc->data, doc->data_len, &probe);
            if (probe < doc->data_len && doc->data[probe] == '/') {
                parsed = parse_dict_and_stream(doc, arena, doc->data, doc->data_len, &pos, depth, obj_num);
            }
        }
        if (!parsed) {
            parsed = parse_obj_depth(doc, arena, doc->data, doc->data_len, &pos, depth, obj_num);
        }
        if (parsed && doc->encrypted && obj_num != doc->encrypt_obj_num) {
            if (parsed->type == BP_VAL_STREAM) {
                parsed->u.stream.gen_num = (int)ogen;
                if (!bp_crypt_stream_exempt(doc, parsed->u.stream.dict) &&
                    !bp_crypt_decrypt_strings(doc, arena, parsed, obj_num, (int)ogen)) {
                    return NULL;
                }
            } else if (!bp_crypt_decrypt_strings(doc, arena, parsed, obj_num, (int)ogen)) {
                return NULL;
            }
        }
        return parsed;
    }

    if (type == 2) {
        int stm_num = (int)BP_XREF_HIGH(e);
        uint32_t idx = BP_XREF_LOW(e);
        return load_from_objstm(doc, arena, stm_num, idx, depth);
    }

    return NULL;
}

bp_val *bp_load_obj(bp_doc *doc, bp_arena *arena, int obj_num) {
    return load_obj_depth(doc, arena, obj_num, 0);
}

bp_val *bp_resolve(bp_doc *doc, bp_arena *arena, bp_val *v) {
    int hops = 0;
    while (v && v->type == BP_VAL_REF && hops < 16) {
        v = bp_load_obj(doc, arena, v->u.ref.num);
        hops++;
    }
    if (v && v->type == BP_VAL_REF) return NULL;
    return v;
}

bp_val *bp_dict_get_resolved(bp_doc *doc, bp_arena *arena, const bp_val *d, const char *key) {
    bp_val *v = bp_dict_get(d, key);
    return bp_resolve(doc, arena, v);
}

bool bp_read_rect(bp_doc *doc, bp_arena *arena, bp_val *arr, double out[4]) {
    bp_arena tmp;
    bool use_tmp = (arr && arr->type == BP_VAL_REF);
    if (use_tmp) {
        bp_arena_init(&tmp, 1024);
        arena = &tmp;
    }
    arr = bp_resolve(doc, arena, arr);
    if (!arr || arr->type != BP_VAL_ARRAY || arr->u.arr.len < 4) {
        if (use_tmp) bp_arena_free(&tmp);
        return false;
    }
    for (int i = 0; i < 4; i++) {
        bp_val *el = bp_resolve(doc, arena, arr->u.arr.items[i]);
        if (!el || (el->type != BP_VAL_INT && el->type != BP_VAL_REAL)) {
            if (use_tmp) bp_arena_free(&tmp);
            return false;
        }
        out[i] = bp_val_num(el, 0.0);
    }
    if (use_tmp) bp_arena_free(&tmp);
    return true;
}

bool bp_read_matrix(bp_doc *doc, bp_arena *arena, bp_val *arr, bp_mat *out) {
    bp_arena tmp;
    bool use_tmp = (arr && arr->type == BP_VAL_REF);
    if (use_tmp) {
        bp_arena_init(&tmp, 1024);
        arena = &tmp;
    }
    arr = bp_resolve(doc, arena, arr);
    if (!arr || arr->type != BP_VAL_ARRAY || arr->u.arr.len < 6) {
        if (use_tmp) bp_arena_free(&tmp);
        return false;
    }
    double v[6];
    for (int i = 0; i < 6; i++) {
        bp_val *el = bp_resolve(doc, arena, arr->u.arr.items[i]);
        if (!el || (el->type != BP_VAL_INT && el->type != BP_VAL_REAL)) {
            if (use_tmp) bp_arena_free(&tmp);
            return false;
        }
        v[i] = bp_val_num(el, 0.0);
    }
    if (use_tmp) bp_arena_free(&tmp);
    out->a = v[0]; out->b = v[1];
    out->c = v[2]; out->d = v[3];
    out->e = v[4]; out->f = v[5];
    return true;
}

/* ==================== XRef Loader (4-Byte Compact + 8-Byte Full) ==================== */

typedef struct xref_state {
    uint8_t *seen;
    int seen_cap;
    bool has_entries;
    /* Open-addressed hash map: stm_obj_num -> slot (1..xref32_n_stms) */
    int32_t *ht_keys;
    uint32_t *ht_vals;
    int ht_cap;
    int32_t last_stm_key;
    uint32_t last_stm_slot;
} xref_state;

static bool bp_xref_promote_to_64(bp_doc *doc) {
    if (!doc->xref32) return true;
    int cap = doc->xref_cap;
    bp_xref_entry *nx = (bp_xref_entry *)malloc((size_t)cap * sizeof(bp_xref_entry));
    if (!nx) return false;
    for (int i = 0; i < cap; i++) {
        nx[i] = bp_xref_get(doc, i);
    }
    free(doc->xref32);
    free(doc->xref32_stms);
    doc->xref32 = NULL;
    doc->xref32_stms = NULL;
    doc->xref32_n_stms = 0;
    doc->xref32_stm_cap = 0;
    doc->xref = nx;
    return true;
}

static uint32_t bp_xref32_intern_stm(bp_doc *doc, xref_state *st, int32_t stm_num) {
    if (stm_num <= 0) return 0;
    if (st->last_stm_key == stm_num && st->last_stm_slot != 0) {
        return st->last_stm_slot;
    }
    if (st->ht_cap == 0) {
        int cap = 4096;
        st->ht_keys = (int32_t *)calloc((size_t)cap, sizeof(int32_t));
        st->ht_vals = (uint32_t *)calloc((size_t)cap, sizeof(uint32_t));
        if (!st->ht_keys || !st->ht_vals) return 0;
        st->ht_cap = cap;
    }
    /* Grow hash table if > 60% full */
    if ((doc->xref32_n_stms + 2) * 5 >= st->ht_cap * 3) {
        int new_cap = st->ht_cap * 2;
        int32_t *nk = (int32_t *)calloc((size_t)new_cap, sizeof(int32_t));
        uint32_t *nv = (uint32_t *)calloc((size_t)new_cap, sizeof(uint32_t));
        if (!nk || !nv) { free(nk); free(nv); return 0; }
        uint32_t mask = (uint32_t)(new_cap - 1);
        for (int i = 0; i < st->ht_cap; i++) {
            int32_t k = st->ht_keys[i];
            if (k != 0) {
                uint32_t h = ((uint32_t)k * 2654435761u) & mask;
                while (nk[h] != 0) h = (h + 1u) & mask;
                nk[h] = k;
                nv[h] = st->ht_vals[i];
            }
        }
        free(st->ht_keys);
        free(st->ht_vals);
        st->ht_keys = nk;
        st->ht_vals = nv;
        st->ht_cap = new_cap;
    }
    uint32_t mask = (uint32_t)(st->ht_cap - 1);
    uint32_t h = ((uint32_t)stm_num * 2654435761u) & mask;
    while (st->ht_keys[h] != 0) {
        if (st->ht_keys[h] == stm_num) {
            st->last_stm_key = stm_num;
            st->last_stm_slot = st->ht_vals[h];
            return st->ht_vals[h];
        }
        h = (h + 1u) & mask;
    }
    if (doc->xref32_n_stms >= 131070) return 0; /* Overflow -> promote to 64-bit */
    if (doc->xref32_n_stms + 1 >= doc->xref32_stm_cap) {
        int ncap = doc->xref32_stm_cap ? doc->xref32_stm_cap * 2 : 256;
        int32_t *ns = (int32_t *)realloc(doc->xref32_stms, (size_t)ncap * sizeof(int32_t));
        if (!ns) return 0;
        doc->xref32_stms = ns;
        doc->xref32_stm_cap = ncap;
        if (doc->xref32_n_stms == 0) doc->xref32_stms[0] = 0;
    }
    uint32_t slot = (uint32_t)(++doc->xref32_n_stms);
    doc->xref32_stms[slot] = stm_num;
    st->ht_keys[h] = stm_num;
    st->ht_vals[h] = slot;
    st->last_stm_key = stm_num;
    st->last_stm_slot = slot;
    return slot;
}

static inline bool bp_xref_set(bp_doc *doc, xref_state *st, int obj_num, uint64_t type, uint64_t f2, uint64_t f3) {
    if (doc->xref32) {
        if (type == 0) {
            doc->xref32[obj_num] = 0u;
            return true;
        } else if (type == 1) {
            if (f2 > 0 && f2 < 0x80000000ULL && f3 == 0) {
                doc->xref32[obj_num] = (uint32_t)f2;
                return true;
            }
            if (f2 == 0) {
                doc->xref32[obj_num] = 0u;
                return true;
            }
        } else if (type == 2) {
            if (f2 > 0 && f2 <= INT_MAX && f3 < 16384ULL) {
                uint32_t slot = bp_xref32_intern_stm(doc, st, (int32_t)f2);
                if (slot != 0u) {
                    doc->xref32[obj_num] = 0x80000000u | (slot << 14) | (uint32_t)f3;
                    return true;
                }
            }
        }
        if (!bp_xref_promote_to_64(doc)) return false;
    }
    doc->xref[obj_num] = (type == 1) ? BP_XREF_MAKE(1, f2, f3)
                       : (type == 2) ? BP_XREF_MAKE(2, f2, f3) : 0ULL;
    return true;
}

static bool ensure_xref_cap(bp_doc *doc, xref_state *st, int needed, bool need_seen) {
    if (needed > doc->xref_cap) {
        int new_cap;
        if (doc->xref_cap == 0) {
            new_cap = needed > 256 ? needed : 256;
            bool try_compact = (doc->data_len < 0x7FFFFFFFULL);
            if (try_compact) {
                uint32_t *nx = (uint32_t *)calloc((size_t)new_cap, sizeof(uint32_t));
                if (!nx) return false;
                doc->xref32 = nx;
            } else {
                bp_xref_entry *nx = (bp_xref_entry *)calloc((size_t)new_cap, sizeof(bp_xref_entry));
                if (!nx) return false;
                doc->xref = nx;
            }
        } else {
            new_cap = doc->xref_cap;
            while (new_cap < needed) {
                if (new_cap > INT_MAX / 2) { new_cap = needed; break; }
                new_cap *= 2;
            }
            if (doc->xref32) {
                uint32_t *nx = (uint32_t *)realloc(doc->xref32, (size_t)new_cap * sizeof(uint32_t));
                if (!nx) return false;
                memset(nx + doc->xref_cap, 0, (size_t)(new_cap - doc->xref_cap) * sizeof(uint32_t));
                doc->xref32 = nx;
            } else {
                bp_xref_entry *nx = (bp_xref_entry *)realloc(doc->xref, (size_t)new_cap * sizeof(bp_xref_entry));
                if (!nx) return false;
                memset(nx + doc->xref_cap, 0, (size_t)(new_cap - doc->xref_cap) * sizeof(bp_xref_entry));
                doc->xref = nx;
            }
        }
        doc->xref_cap = new_cap;
    }

    if (need_seen || st->seen != NULL) {
        int new_bytes = (doc->xref_cap + 7) / 8;
        if (new_bytes > st->seen_cap) {
            int old_bytes = st->seen_cap;
            uint8_t *ns = (uint8_t *)realloc(st->seen, (size_t)new_bytes);
            if (!ns) return false;
            memset(ns + old_bytes, 0, (size_t)(new_bytes - old_bytes));
            st->seen = ns;
            st->seen_cap = new_bytes;
        }
    }
    return true;
}

static inline bool xref_is_seen(const xref_state *st, int obj_num) {
    return (st->seen[obj_num >> 3] & (1u << (obj_num & 7))) != 0;
}

static inline void xref_mark_seen(xref_state *st, int obj_num) {
    st->seen[obj_num >> 3] |= (uint8_t)(1u << (obj_num & 7));
}

static void xref_mark_range_seen(xref_state *st, int first, int count) {
    if (!st->seen || count <= 0) return;
    int end = first + count;
    int i = first;
    while (i < end && (i & 7) != 0) {
        xref_mark_seen(st, i);
        i++;
    }
    int byte_start = i >> 3;
    int byte_end = end >> 3;
    if (byte_end > byte_start) {
        memset(st->seen + byte_start, 0xFF, (size_t)(byte_end - byte_start));
        i = byte_end << 3;
    }
    while (i < end) {
        xref_mark_seen(st, i);
        i++;
    }
}

static uint64_t read_be_uint(const uint8_t *p, int w) {
    uint64_t v = 0;
    for (int i = 0; i < w; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static void xref_decode_fast_chunk(bp_xref_entry *xref, const uint8_t *ep, size_t take,
                                   int obj_num, int w1, int w2, int w3) {
    if (w1 == 1 && w2 == 6 && w3 == 2) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && (defined(__GNUC__) || defined(__clang__))
        for (size_t i = 0; i < take; i++, ep += 9) {
            uint8_t t = ep[0];
            uint64_t w;
            memcpy(&w, ep + 1, 8);
            w = __builtin_bswap64(w);
            uint64_t f2 = w >> 16;
            uint64_t f3 = w & 0xFFFFULL;
            uint64_t mask = -(uint64_t)((unsigned)(t - 1u) <= 1u);
            xref[obj_num++] = mask & ((((uint64_t)t) << 62) | ((f2 & 0x3FFFFFFFFFFULL) << 20) | f3);
        }
#else
        for (size_t i = 0; i < take; i++, ep += 9) {
            uint8_t t = ep[0];
            uint64_t f2 = ((uint64_t)ep[1] << 40) | ((uint64_t)ep[2] << 32) |
                          ((uint64_t)ep[3] << 24) | ((uint64_t)ep[4] << 16) |
                          ((uint64_t)ep[5] << 8)  | (uint64_t)ep[6];
            uint64_t f3 = ((uint64_t)ep[7] << 8) | (uint64_t)ep[8];
            uint64_t mask = -(uint64_t)((unsigned)(t - 1u) <= 1u);
            xref[obj_num++] = mask & ((((uint64_t)t) << 62) | ((f2 & 0x3FFFFFFFFFFULL) << 20) | f3);
        }
#endif
    } else if (w1 == 1 && w2 == 4 && w3 == 2) {
        for (size_t i = 0; i < take; i++, ep += 7) {
            uint8_t t = ep[0];
            uint64_t f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                          ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            uint64_t f3 = ((uint64_t)ep[5] << 8) | (uint64_t)ep[6];
            uint64_t mask = -(uint64_t)((unsigned)(t - 1u) <= 1u);
            xref[obj_num++] = mask & ((((uint64_t)t) << 62) | ((f2 & 0x3FFFFFFFFFFULL) << 20) | f3);
        }
    } else if (w1 == 1 && w2 == 4 && w3 == 1) {
        for (size_t i = 0; i < take; i++, ep += 6) {
            uint8_t t = ep[0];
            uint64_t f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                          ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            uint64_t f3 = ep[5];
            uint64_t mask = -(uint64_t)((unsigned)(t - 1u) <= 1u);
            xref[obj_num++] = mask & ((((uint64_t)t) << 62) | ((f2 & 0x3FFFFFFFFFFULL) << 20) | f3);
        }
    } else {
        size_t stride = (size_t)(w1 + w2 + w3);
        for (size_t i = 0; i < take; i++, ep += stride) {
            uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
            uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
            uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
            uint64_t mask = -(uint64_t)((unsigned)(type - 1u) <= 1u);
            xref[obj_num++] = mask & ((((uint64_t)type) << 62) | ((f2 & 0x3FFFFFFFFFFULL) << 20) | (f3 & 0xFFFFFULL));
        }
    }
}

static bool xref_decode_fast_chunk32(bp_doc *doc, xref_state *st, const uint8_t *ep, size_t take,
                                     int obj_num, int w1, int w2, int w3) {
    if (!doc->xref32) {
        xref_decode_fast_chunk(doc->xref, ep, take, obj_num, w1, w2, w3);
        return true;
    }
    uint32_t *x32 = doc->xref32;
    size_t stride = (size_t)(w1 + w2 + w3);
    int32_t last_stm = st->last_stm_key;
    uint32_t last_slot = st->last_stm_slot;

    for (size_t i = 0; i < take; i++, ep += stride, obj_num++) {
        uint64_t type, f2, f3;
        if (w1 == 1 && w2 == 6 && w3 == 2) {
            type = ep[0];
            f2 = ((uint64_t)ep[1] << 40) | ((uint64_t)ep[2] << 32) |
                 ((uint64_t)ep[3] << 24) | ((uint64_t)ep[4] << 16) |
                 ((uint64_t)ep[5] << 8)  | (uint64_t)ep[6];
            f3 = ((uint64_t)ep[7] << 8) | (uint64_t)ep[8];
        } else if (w1 == 1 && w2 == 4 && w3 == 2) {
            type = ep[0];
            f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                 ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            f3 = ((uint64_t)ep[5] << 8) | (uint64_t)ep[6];
        } else if (w1 == 1 && w2 == 4 && w3 == 1) {
            type = ep[0];
            f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                 ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            f3 = ep[5];
        } else {
            type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
            f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
            f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
        }

        if (type == 2) {
            if (f2 > 0 && f2 < 0x7FFFFFFFULL && f3 < 16384u) {
                uint32_t slot;
                if ((int32_t)f2 == last_stm && last_slot != 0u) {
                    slot = last_slot;
                } else {
                    slot = bp_xref32_intern_stm(doc, st, (int32_t)f2);
                    if (slot == 0u) goto promote;
                    last_stm = (int32_t)f2;
                    last_slot = slot;
                }
                x32[obj_num] = 0x80000000u | (slot << 14) | (uint32_t)f3;
                continue;
            }
            goto promote;
        } else if (type == 1) {
            if (f3 == 0 && f2 < 0x80000000ULL) {
                x32[obj_num] = (uint32_t)f2;
                continue;
            }
            goto promote;
        } else {
            x32[obj_num] = 0u;
            continue;
        }

    promote:
        if (!bp_xref_promote_to_64(doc)) return false;
        xref_decode_fast_chunk(doc->xref, ep, take - i, obj_num, w1, w2, w3);
        return true;
    }
    return true;
}

typedef struct bp_xref_par_frag {
    uint64_t entry_idx;
    uint8_t  bytes[24];
    uint8_t  filled;
    bool     active;
} bp_xref_par_frag;

#define BP_XREF_TC_SIZE 8192u
#define BP_XREF_TC_MASK (BP_XREF_TC_SIZE - 1u)

/* Per-thread open-addressed cache of (object-stream number -> slot).  A
 * direct-mapped cache thrashed once a document had a few thousand object
 * streams, sending most entries through the shared intern mutex. */
typedef struct bp_xref_par_tc {
    int32_t  stm[BP_XREF_TC_SIZE];
    uint32_t slot[BP_XREF_TC_SIZE];
    uint32_t count;
} bp_xref_par_tc;

typedef struct bp_xref_par_ctx {
    bp_doc *doc;
    xref_state *st;
    int64_t first;
    int64_t cnt;
    uint64_t total_bytes;
    size_t stride;
    int w1, w2, w3;
    pthread_mutex_t mu;
    bool aborted_promote;
    bp_xref_par_tc *tc;
    int n_tc;
    bp_xref_par_frag *frags;
    int n_frags;
    int cap_frags;
} bp_xref_par_ctx;

static inline bool bp_xref_par_put32(bp_xref_par_ctx *xc, bp_xref_par_tc *tc, uint64_t type,
                                      uint64_t f2, uint64_t f3, int obj_num,
                                      int32_t *last_stm, uint32_t *last_slot) {
    if (__builtin_expect(type == 2, 1)) {
        if (__builtin_expect(f2 > 0 && f2 < 0x7FFFFFFFULL && f3 < 16384u, 1)) {
            uint32_t slot;
            int32_t s32 = (int32_t)f2;
            if (s32 == *last_stm && *last_slot != 0u) {
                slot = *last_slot;
            } else if (tc) {
                uint32_t h = ((uint32_t)s32 * 2654435761u) & BP_XREF_TC_MASK;
                for (;;) {
                    int32_t k = tc->stm[h];
                    if (k == s32) { slot = tc->slot[h]; break; }
                    if (k == 0) {
                        pthread_mutex_lock(&xc->mu);
                        slot = bp_xref32_intern_stm(xc->doc, xc->st, s32);
                        pthread_mutex_unlock(&xc->mu);
                        if (slot == 0u) { xc->aborted_promote = true; return false; }
                        if (tc->count < BP_XREF_TC_SIZE * 3u / 4u) {
                            tc->stm[h] = s32;
                            tc->slot[h] = slot;
                            tc->count++;
                        }
                        break;
                    }
                    h = (h + 1u) & BP_XREF_TC_MASK;
                }
            } else {
                pthread_mutex_lock(&xc->mu);
                slot = bp_xref32_intern_stm(xc->doc, xc->st, s32);
                pthread_mutex_unlock(&xc->mu);
                if (slot == 0u) { xc->aborted_promote = true; return false; }
            }
            *last_stm = s32;
            *last_slot = slot;
            xc->doc->xref32[obj_num] = 0x80000000u | (slot << 14) | (uint32_t)f3;
            return true;
        }
        xc->aborted_promote = true;
        return false;
    } else if (type == 1) {
        if (__builtin_expect(f3 == 0 && f2 < 0x80000000ULL, 1)) {
            xc->doc->xref32[obj_num] = (uint32_t)f2;
            return true;
        }
        xc->aborted_promote = true;
        return false;
    }
    xc->doc->xref32[obj_num] = 0u;
    return true;
}

static bool bp_xref_par_decode_span32(bp_xref_par_ctx *xc, int tid, const uint8_t *ep, size_t take, int obj_num) {
    int w1 = xc->w1, w2 = xc->w2, w3 = xc->w3;
    bp_xref_par_tc *tc = (xc->tc && tid >= 0 && tid < xc->n_tc) ? &xc->tc[tid] : NULL;
    int32_t last_stm = -1;
    uint32_t last_slot = 0u;

    if (__builtin_expect(w1 == 1 && w2 == 6 && w3 == 2, 1)) {
        for (size_t i = 0; i < take; i++, ep += 9, obj_num++) {
            uint64_t type = ep[0];
            uint64_t f2 = ((uint64_t)ep[1] << 40) | ((uint64_t)ep[2] << 32) |
                          ((uint64_t)ep[3] << 24) | ((uint64_t)ep[4] << 16) |
                          ((uint64_t)ep[5] << 8)  | (uint64_t)ep[6];
            uint64_t f3 = ((uint64_t)ep[7] << 8) | (uint64_t)ep[8];
            if (!bp_xref_par_put32(xc, tc, type, f2, f3, obj_num, &last_stm, &last_slot)) return false;
        }
        return true;
    }

    size_t stride = (size_t)(w1 + w2 + w3);
    for (size_t i = 0; i < take; i++, ep += stride, obj_num++) {
        uint64_t type, f2, f3;
        if (w1 == 1 && w2 == 4 && w3 == 2) {
            type = ep[0];
            f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                 ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            f3 = ((uint64_t)ep[5] << 8) | (uint64_t)ep[6];
        } else if (w1 == 1 && w2 == 4 && w3 == 1) {
            type = ep[0];
            f2 = ((uint64_t)ep[1] << 24) | ((uint64_t)ep[2] << 16) |
                 ((uint64_t)ep[3] << 8)  | (uint64_t)ep[4];
            f3 = ep[5];
        } else {
            type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
            f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
            f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
        }
        if (!bp_xref_par_put32(xc, tc, type, f2, f3, obj_num, &last_stm, &last_slot)) return false;
    }
    return true;
}

static int bp_xref_par_submit_frag(bp_xref_par_ctx *xc, uint64_t entry_idx, size_t off_in_ent,
                                   const uint8_t *src, size_t flen) {
    uint8_t complete[24];
    bool done = false;

    pthread_mutex_lock(&xc->mu);
    int idx = -1;
    for (int i = 0; i < xc->n_frags; i++) {
        if (xc->frags[i].active && xc->frags[i].entry_idx == entry_idx) { idx = i; break; }
    }
    if (idx < 0) {
        for (int i = 0; i < xc->n_frags; i++) {
            if (!xc->frags[i].active) { idx = i; break; }
        }
        if (idx < 0) {
            if (xc->n_frags >= xc->cap_frags) {
                int nc = xc->cap_frags ? xc->cap_frags * 2 : 32;
                bp_xref_par_frag *nf = (bp_xref_par_frag *)realloc(xc->frags, (size_t)nc * sizeof(bp_xref_par_frag));
                if (!nf) { pthread_mutex_unlock(&xc->mu); return -1; }
                xc->frags = nf;
                xc->cap_frags = nc;
            }
            idx = xc->n_frags++;
        }
        xc->frags[idx].entry_idx = entry_idx;
        xc->frags[idx].filled = 0;
        xc->frags[idx].active = true;
    }
    memcpy(xc->frags[idx].bytes + off_in_ent, src, flen);
    xc->frags[idx].filled = (uint8_t)(xc->frags[idx].filled + flen);
    if ((size_t)xc->frags[idx].filled == xc->stride) {
        memcpy(complete, xc->frags[idx].bytes, xc->stride);
        xc->frags[idx].active = false;
        done = true;
    }
    pthread_mutex_unlock(&xc->mu);

    if (done && entry_idx < (uint64_t)xc->cnt) {
        int obj_num = (int)(xc->first + (int64_t)entry_idx);
        if (xc->doc->xref32) {
            if (!bp_xref_par_decode_span32(xc, -1, complete, 1u, obj_num)) return -1;
        } else {
            xref_decode_fast_chunk(xc->doc->xref, complete, 1u, obj_num, xc->w1, xc->w2, xc->w3);
        }
    }
    return 0;
}

static int bp_xref_par_on_chunk(int tid, uint64_t global_off,
                                const uint8_t *data, size_t len, void *vctx) {
    bp_xref_par_ctx *xc = (bp_xref_par_ctx *)vctx;
    if (global_off >= xc->total_bytes || len == 0) return 0;
    if (global_off + (uint64_t)len > xc->total_bytes) {
        len = (size_t)(xc->total_bytes - global_off);
    }

    size_t stride = xc->stride;
    size_t pos = 0;
    size_t mod = (size_t)(global_off % (uint64_t)stride);
    if (mod != 0) {
        uint64_t ent_idx = global_off / (uint64_t)stride;
        size_t need = stride - mod;
        size_t take = len < need ? len : need;
        if (bp_xref_par_submit_frag(xc, ent_idx, mod, data, take) != 0) return -1;
        pos += take;
        global_off += (uint64_t)take;
    }

    size_t rem = len - pos;
    size_t n_ent = rem / stride;
    if (n_ent > 0) {
        uint64_t ent_idx = global_off / (uint64_t)stride;
        int obj_num = (int)(xc->first + (int64_t)ent_idx);
        if (xc->doc->xref32) {
            if (!bp_xref_par_decode_span32(xc, tid, data + pos, n_ent, obj_num)) return -1;
        } else {
            xref_decode_fast_chunk(xc->doc->xref, data + pos, n_ent, obj_num, xc->w1, xc->w2, xc->w3);
        }
        pos += n_ent * stride;
        global_off += (uint64_t)(n_ent * stride);
    }

    size_t tail = len - pos;
    if (tail > 0) {
        uint64_t ent_idx = global_off / (uint64_t)stride;
        if (bp_xref_par_submit_frag(xc, ent_idx, 0, data + pos, tail) != 0) return -1;
    }
    return 0;
}

typedef struct xref_pipe_ctx {
    bp_xref_entry *xref;
    int w1, w2, w3;
    uint8_t *buf[2];
    pthread_mutex_t mu;
    pthread_cond_t cv_work;
    pthread_cond_t cv_done;
    bool has_job;
    bool stop;
    int job_buf_idx;
    int job_obj_start;
    size_t job_n_ent;
} xref_pipe_ctx;

static void *xref_pipe_worker(void *arg) {
    xref_pipe_ctx *p = (xref_pipe_ctx *)arg;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (!p->has_job && !p->stop) {
            pthread_cond_wait(&p->cv_work, &p->mu);
        }
        if (p->stop && !p->has_job) {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        int bidx = p->job_buf_idx;
        int obj_start = p->job_obj_start;
        size_t n_ent = p->job_n_ent;
        pthread_mutex_unlock(&p->mu);

        xref_decode_fast_chunk(p->xref, p->buf[bidx], n_ent, obj_start, p->w1, p->w2, p->w3);

        pthread_mutex_lock(&p->mu);
        p->has_job = false;
        pthread_cond_signal(&p->cv_done);
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

static bool parse_xref_stream(bp_doc *doc, xref_state *st, size_t off, int64_t *prev_out,
                              bool allow_override_free, char *err_buf, size_t err_cap);

/* Remember the trailer's /Encrypt reference and first /ID string. The
 * encryption dictionary itself is never encrypted; authentication happens
 * after load_xref() has finished and before the catalog is loaded. */
static void capture_trailer_crypt(bp_doc *doc, bp_val *dict) {
    if (!doc || !dict || dict->type != BP_VAL_DICT) return;
    if (doc->encrypt_obj_num == 0) {
        bp_val *enc = bp_dict_get(dict, "Encrypt");
        if (enc) {
            if (enc->type == BP_VAL_REF && enc->u.ref.num > 0)
                doc->encrypt_obj_num = enc->u.ref.num;
            else if (enc->type != BP_VAL_NULL)
                doc->encrypt_obj_num = -1; /* inline/malformed: fail closed */
        }
    }
    if (!doc->trailer_id0) {
        bp_val *id = bp_dict_get(dict, "ID");
        if (id && id->type == BP_VAL_ARRAY && id->u.arr.len > 0) {
            bp_val *first = id->u.arr.items[0];
            if (first && first->type == BP_VAL_STR && first->u.str.len > 0 &&
                first->u.str.len <= 4096) {
                uint8_t *copy = (uint8_t *)malloc(first->u.str.len);
                if (copy) {
                    memcpy(copy, first->u.str.s, first->u.str.len);
                    doc->trailer_id0 = copy;
                    doc->trailer_id0_len = first->u.str.len;
                }
            }
        }
    }
}

static bool parse_classic_xref(bp_doc *doc, xref_state *st, size_t off, int64_t *prev_out, char *err_buf, size_t err_cap) {
    const uint8_t *buf = doc->data;
    size_t len = doc->data_len;
    size_t pos = off + 4; /* past "xref" */

    for (;;) {
        skip_ws_comments(buf, len, &pos);
        if (pos + 7 <= len && memcmp(buf + pos, "trailer", 7) == 0 &&
            (pos + 7 >= len || is_pdf_sep(buf[pos + 7]))) {
            pos += 7;
            break;
        }
        int64_t start_obj = 0, count = 0;
        if (!parse_uint_token(buf, len, &pos, &start_obj)) {
            set_err(err_buf, err_cap, "Invalid classic xref subsection start");
            return false;
        }
        skip_ws_comments(buf, len, &pos);
        if (!parse_uint_token(buf, len, &pos, &count) || count < 0 || start_obj < 0) {
            set_err(err_buf, err_cap, "Invalid classic xref subsection count");
            return false;
        }
        if (start_obj > INT_MAX - count) {
            set_err(err_buf, err_cap, "XRef object count overflow");
            return false;
        }
        if (!ensure_xref_cap(doc, st, (int)(start_obj + count), true)) {
            set_err(err_buf, err_cap, "Out of memory growing XRef table");
            return false;
        }
        for (int64_t i = 0; i < count; i++) {
            skip_ws_comments(buf, len, &pos);
            int64_t eoff = 0, egen = 0;
            if (!parse_uint_token(buf, len, &pos, &eoff)) {
                set_err(err_buf, err_cap, "Malformed classic xref entry offset");
                return false;
            }
            skip_ws_comments(buf, len, &pos);
            if (!parse_uint_token(buf, len, &pos, &egen)) {
                set_err(err_buf, err_cap, "Malformed classic xref entry gen");
                return false;
            }
            skip_ws_comments(buf, len, &pos);
            if (pos >= len || (buf[pos] != 'n' && buf[pos] != 'f')) {
                set_err(err_buf, err_cap, "Malformed classic xref entry flag");
                return false;
            }
            uint8_t flag = buf[pos++];
            /* Tolerate off-by-one classic xref subsections ("1 N") whose first
             * entry is the object-0 free head ("0000000000 65535 f"). */
            if (i == 0 && start_obj == 1 && eoff == 0 && egen == 65535 && flag == 'f') {
                start_obj = 0;
            }
            int obj_num = (int)(start_obj + i);
            if (!xref_is_seen(st, obj_num)) {
                xref_mark_seen(st, obj_num);
                if (flag == 'n') {
                    if (!bp_xref_set(doc, st, obj_num, 1, (uint64_t)eoff, (uint64_t)egen)) {
                        set_err(err_buf, err_cap, "Out of memory");
                        return false;
                    }
                } else {
                    if (!bp_xref_set(doc, st, obj_num, 0, 0, 0)) {
                        set_err(err_buf, err_cap, "Out of memory");
                        return false;
                    }
                }
            }
        }
        st->has_entries = true;
    }

    bp_arena tmp;
    bp_arena_init(&tmp, 4096);
    bp_val *trailer = bp_parse_obj_at(doc, &tmp, buf, len, &pos);
    if (!trailer || trailer->type != BP_VAL_DICT) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Missing or invalid PDF trailer dictionary");
        return false;
    }

    int64_t sz = bp_val_int(bp_dict_get(trailer, "Size"), 0);
    if (sz > 0 && sz <= INT_MAX) {
        if (!ensure_xref_cap(doc, st, (int)sz, true)) {
            bp_arena_free(&tmp);
            set_err(err_buf, err_cap, "Out of memory");
            return false;
        }
    }

    capture_trailer_crypt(doc, trailer);

    bp_val *root = bp_dict_get(trailer, "Root");
    if (doc->root_obj_num <= 0 && root && root->type == BP_VAL_REF) {
        doc->root_obj_num = root->u.ref.num;
    }

    bp_val *xstm = bp_dict_get(trailer, "XRefStm");
    if (xstm && xstm->type == BP_VAL_INT && xstm->u.i > 0) {
        int64_t dummy_prev = -1;
        (void)parse_xref_stream(doc, st, (size_t)xstm->u.i, &dummy_prev, true, err_buf, err_cap);
    }

    bp_val *prev = bp_dict_get(trailer, "Prev");
    *prev_out = (prev && prev->type == BP_VAL_INT) ? prev->u.i : -1;
    bp_arena_free(&tmp);
    return true;
}

static bool parse_xref_stream(bp_doc *doc, xref_state *st, size_t off, int64_t *prev_out,
                              bool allow_override_free, char *err_buf, size_t err_cap) {
    const uint8_t *buf = doc->data;
    size_t len = doc->data_len;
    size_t pos = off;
    skip_ws_comments(buf, len, &pos);

    int64_t onum = 0, ogen = 0;
    if (!parse_uint_token(buf, len, &pos, &onum)) {
        set_err(err_buf, err_cap, "Invalid XRef stream object header");
        return false;
    }
    skip_ws_comments(buf, len, &pos);
    if (!parse_uint_token(buf, len, &pos, &ogen)) {
        set_err(err_buf, err_cap, "Invalid XRef stream gen");
        return false;
    }
    skip_ws_comments(buf, len, &pos);
    if (pos + 3 > len || memcmp(buf + pos, "obj", 3) != 0) {
        set_err(err_buf, err_cap, "Missing obj keyword in XRef stream");
        return false;
    }
    pos += 3;

    bp_arena tmp;
    bp_arena_init(&tmp, 8192);
    bp_val *stm = parse_obj_depth(doc, &tmp, buf, len, &pos, 0, (int)onum);
    if (!stm || stm->type != BP_VAL_STREAM) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Expected stream object for XRef stream");
        return false;
    }

    bp_val *dict = stm->u.stream.dict;
    if (!bp_val_is_name(bp_dict_get(dict, "Type"), "XRef")) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Stream is not /Type /XRef");
        return false;
    }

    capture_trailer_crypt(doc, dict);

    int64_t sz = bp_val_int(bp_dict_get(dict, "Size"), 0);
    if (sz <= 0 || sz > INT_MAX) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Invalid /Size in XRef stream");
        return false;
    }

    bp_val *root = bp_dict_get(dict, "Root");
    if (doc->root_obj_num <= 0 && root && root->type == BP_VAL_REF) {
        doc->root_obj_num = root->u.ref.num;
    }

    bp_val *prev = bp_dict_get(dict, "Prev");
    *prev_out = (prev && prev->type == BP_VAL_INT) ? prev->u.i : -1;

    bp_val *w_arr = bp_dict_get(dict, "W");
    if (!w_arr || w_arr->type != BP_VAL_ARRAY || w_arr->u.arr.len < 3) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Invalid /W array in XRef stream");
        return false;
    }
    int w1 = (int)bp_val_int(w_arr->u.arr.items[0], 0);
    int w2 = (int)bp_val_int(w_arr->u.arr.items[1], 0);
    int w3 = (int)bp_val_int(w_arr->u.arr.items[2], 0);
    if (w1 < 0 || w2 < 0 || w3 < 0 || w1 > 8 || w2 > 8 || w3 > 8 || (w1 + w2 + w3) == 0) {
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Unsupported /W field widths in XRef stream");
        return false;
    }

    bp_val *idx_arr = bp_dict_get(dict, "Index");
    typedef struct xref_pair {
        int64_t first;
        int64_t cnt;
    } xref_pair;
    xref_pair stack_pairs[32];
    xref_pair *pairs = stack_pairs;
    int n_pairs = 1;
    bool pairs_heap = false;
    if (idx_arr && idx_arr->type == BP_VAL_ARRAY && idx_arr->u.arr.len >= 2) {
        n_pairs = idx_arr->u.arr.len / 2;
        if (n_pairs > 32) {
            pairs = (xref_pair *)malloc((size_t)n_pairs * sizeof(xref_pair));
            if (!pairs) {
                bp_arena_free(&tmp);
                set_err(err_buf, err_cap, "Out of memory");
                return false;
            }
            pairs_heap = true;
        }
        for (int p = 0; p < n_pairs; p++) {
            pairs[p].first = bp_val_int(idx_arr->u.arr.items[p * 2], 0);
            pairs[p].cnt = bp_val_int(idx_arr->u.arr.items[p * 2 + 1], 0);
        }
    } else {
        pairs[0].first = 0;
        pairs[0].cnt = sz;
    }

    int max_needed = (int)sz;
    int valid_pairs = 0;
    for (int p = 0; p < n_pairs; p++) {
        if (pairs[p].first < 0 || pairs[p].cnt < 0 || pairs[p].first > INT_MAX - pairs[p].cnt) break;
        int pair_end = (int)(pairs[p].first + pairs[p].cnt);
        if (pair_end > max_needed) {
            max_needed = pair_end;
        }
        valid_pairs++;
    }

    bool fast_unseen = (!st->has_entries && !allow_override_free && valid_pairs == 1);
    bool need_seen = st->has_entries || allow_override_free || (*prev_out >= 0) || (valid_pairs > 1);
    if (!ensure_xref_cap(doc, st, max_needed, need_seen)) {
        if (pairs_heap) free(pairs);
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Out of memory");
        return false;
    }

    size_t stride = (size_t)(w1 + w2 + w3);

    /* Fast streaming path for plain FlateDecode (or uncompressed) XRef streams */
    bp_val *filter_val = bp_dict_get_resolved(doc, &tmp, dict, "Filter");
    bp_val *dp_val = bp_dict_get_resolved(doc, &tmp, dict, "DecodeParms");
    if (!dp_val) dp_val = bp_dict_get_resolved(doc, &tmp, dict, "DP");
    int pred = 1;
    if (dp_val && dp_val->type == BP_VAL_DICT) {
        pred = (int)bp_val_int(bp_dict_get_resolved(doc, &tmp, dp_val, "Predictor"), 1);
    }
    bool is_plain_flate = filter_val && filter_val->type == BP_VAL_NAME &&
        (strcmp(filter_val->u.str.s, "FlateDecode") == 0 || strcmp(filter_val->u.str.s, "Fl") == 0) &&
        (!dp_val || (dp_val->type == BP_VAL_DICT && pred <= 1));
    bool is_uncompressed = (!filter_val);

    size_t stm_off = stm->u.stream.data_off;
    size_t stm_len = stm->u.stream.data_len;

    if ((is_plain_flate || is_uncompressed) && stm_off <= doc->data_len && stm_len <= doc->data_len - stm_off) {
        const size_t IO_CHUNK = 1048576;
        const size_t OUT_CHUNK = 524288;
        bool use_pipe = is_plain_flate && fast_unseen && valid_pairs == 1 &&
                        !doc->xref32 &&
                        pairs[0].cnt >= 262144 && OUT_CHUNK >= stride * 64;
        uint8_t *in_buf = (doc->fd >= 0 && is_plain_flate) ? (uint8_t *)malloc(IO_CHUNK) : NULL;
        uint8_t *out_buf = (uint8_t *)malloc(OUT_CHUNK + 64);
        uint8_t *out_buf2 = use_pipe ? (uint8_t *)malloc(OUT_CHUNK + 64) : NULL;
        if (use_pipe && !out_buf2) use_pipe = false;

        if ((doc->fd >= 0 && is_plain_flate && !in_buf) || !out_buf) {
            free(in_buf);
            free(out_buf);
            free(out_buf2);
            if (pairs_heap) free(pairs);
            bp_arena_free(&tmp);
            set_err(err_buf, err_cap, "Out of memory");
            return false;
        }

        int cur_pair = 0;
        int64_t pair_i = 0;
        int64_t single_pair_decoded = 0;
        bool stream_ok = false;

        if (is_uncompressed) {
            size_t in_pos = 0;
            size_t carry = 0;
            stream_ok = true;
            while (in_pos < stm_len && cur_pair < valid_pairs) {
                size_t want = stm_len - in_pos;
                if (want > OUT_CHUNK) want = OUT_CHUNK;
                if (doc->fd >= 0) {
                    if (!pread_all(doc->fd, out_buf + carry, want, stm_off + in_pos)) {
                        stream_ok = false;
                        break;
                    }
                } else {
                    memcpy(out_buf + carry, doc->data + stm_off + in_pos, want);
                }
                in_pos += want;
                size_t avail = carry + want;
                size_t n_ent = avail / stride;
                size_t ent_idx = 0;
                while (ent_idx < n_ent && cur_pair < valid_pairs) {
                    int64_t rem = pairs[cur_pair].cnt - pair_i;
                    size_t take = (n_ent - ent_idx < (size_t)rem) ? (n_ent - ent_idx) : (size_t)rem;
                    const uint8_t *ep = out_buf + ent_idx * stride;
                    int obj_num = (int)(pairs[cur_pair].first + pair_i);
                    if (fast_unseen) {
                        if (!xref_decode_fast_chunk32(doc, st, ep, take, obj_num, w1, w2, w3)) {
                            stream_ok = false;
                            break;
                        }
                    } else {
                        for (size_t i = 0; i < take; i++, ep += stride, obj_num++) {
                            uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
                            uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
                            uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
                            if (!xref_is_seen(st, obj_num) || (allow_override_free && bp_xref_get(doc, obj_num) == 0)) {
                                xref_mark_seen(st, obj_num);
                                if (!bp_xref_set(doc, st, obj_num, type, f2, f3)) {
                                    stream_ok = false;
                                    break;
                                }
                            }
                        }
                    }
                    ent_idx += take;
                    pair_i += (int64_t)take;
                    if (fast_unseen) single_pair_decoded += (int64_t)take;
                    if (pair_i == pairs[cur_pair].cnt) { cur_pair++; pair_i = 0; }
                }
                size_t consumed = n_ent * stride;
                carry = avail - consumed;
                if (carry > 0) memmove(out_buf, out_buf + consumed, carry);
            }
        } else {
            bool par_xref_done = false;
            if (is_plain_flate && fast_unseen && valid_pairs == 1 &&
                stm_len >= 1024u * 1024u && stride > 0 && stride <= 24u &&
                doc->num_threads >= 4 &&
                (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes >= 256u * 1024u * 1024u)) {
                bp_xref_par_ctx xc;
                memset(&xc, 0, sizeof(xc));
                xc.doc = doc;
                xc.st = st;
                xc.first = pairs[0].first;
                xc.cnt = pairs[0].cnt;
                xc.total_bytes = (uint64_t)pairs[0].cnt * (uint64_t)stride;
                xc.stride = stride;
                xc.w1 = w1; xc.w2 = w2; xc.w3 = w3;
                pthread_mutex_init(&xc.mu, NULL);

                int pnt = doc->num_threads > 16 ? 16 : doc->num_threads;
                xc.tc = (bp_xref_par_tc *)calloc((size_t)pnt, sizeof(bp_xref_par_tc));
                xc.n_tc = xc.tc ? pnt : 0;
                bp_par_flate_opts pfo;
                memset(&pfo, 0, sizeof(pfo));
                if (doc->fd >= 0) {
                    pfo.use_pread = true;
                    pfo.fd = doc->fd;
                    pfo.file_off = stm_off;
                } else {
                    pfo.src = doc->data + stm_off;
                }
                pfo.src_len = stm_len;
                pfo.work_steal = true;
                pfo.num_threads = pnt;
                pfo.chunk_comp_bytes = 512u * 1024u;
                pfo.on_chunk = bp_xref_par_on_chunk;
                pfo.ctx = &xc;

                uint64_t pf_tot = 0;
                int prc = bp_par_flate_run(&pfo, &pf_tot);
                pthread_mutex_destroy(&xc.mu);
                free(xc.tc);
                free(xc.frags);
                if (prc == 0 && !xc.aborted_promote) {
                    int64_t dec_ent = (int64_t)(pf_tot / (uint64_t)stride);
                    if (dec_ent > pairs[0].cnt) dec_ent = pairs[0].cnt;
                    single_pair_decoded = dec_ent;
                    stream_ok = true;
                    par_xref_done = true;
                }
            }

            if (!par_xref_done) {
            int wbits_try[2] = {0, -15};
            uint8_t *out_bufs[2] = {out_buf, out_buf2};
            for (int attempt = 0; attempt < 2; attempt++) {
                bp_zstream zs;
                memset(&zs, 0, sizeof(zs));
                int rc = (wbits_try[attempt] == 0) ? bp_inflateInit(&zs) : bp_inflateInit2(&zs, wbits_try[attempt]);
                if (rc != Z_OK) break;

                size_t in_pos = 0;
                size_t carry = 0;
                size_t total_out = 0;
                bool retry_raw = false;
                cur_pair = 0;
                pair_i = 0;
                single_pair_decoded = 0;

                int cur_buf = 0;
                bool pipe_started = false;
                pthread_t pipe_th;
                xref_pipe_ctx pctx;

                for (;;) {
                    if (zs.avail_in == 0 && in_pos < stm_len) {
                        size_t chunk = stm_len - in_pos;
                        if (chunk > IO_CHUNK) chunk = IO_CHUNK;
                        if (doc->fd >= 0) {
                            if (!pread_all(doc->fd, in_buf, chunk, stm_off + in_pos)) {
                                stream_ok = false;
                                break;
                            }
                            zs.next_in = (Bytef *)in_buf;
                        } else {
                            zs.next_in = (Bytef *)(uintptr_t)(doc->data + stm_off + in_pos);
                        }
                        zs.avail_in = (uInt)chunk;
                        in_pos += chunk;
                    }

                    uint8_t *active_out = use_pipe ? out_bufs[cur_buf] : out_buf;
                    zs.next_out = (Bytef *)(active_out + carry);
                    zs.avail_out = (uInt)OUT_CHUNK;
                    int iret = bp_inflate(&zs, Z_NO_FLUSH);
                    size_t produced = OUT_CHUNK - (size_t)zs.avail_out;
                    total_out += produced;

                    size_t avail = carry + produced;
                    size_t n_ent = avail / stride;
                    size_t consumed = n_ent * stride;
                    size_t new_carry = avail - consumed;

                    if (use_pipe) {
                        size_t take = 0;
                        int obj_start = 0;
                        if (n_ent > 0 && cur_pair < valid_pairs) {
                            int64_t rem = pairs[0].cnt - pair_i;
                            take = (n_ent < (size_t)rem) ? n_ent : (size_t)rem;
                            obj_start = (int)(pairs[0].first + pair_i);
                        }
                        if (take > 0) {
                            if (!pipe_started) {
                                memset(&pctx, 0, sizeof(pctx));
                                pctx.xref = doc->xref;
                                pctx.w1 = w1; pctx.w2 = w2; pctx.w3 = w3;
                                pctx.buf[0] = out_bufs[0];
                                pctx.buf[1] = out_bufs[1];
                                pthread_mutex_init(&pctx.mu, NULL);
                                pthread_cond_init(&pctx.cv_work, NULL);
                                pthread_cond_init(&pctx.cv_done, NULL);
                                if (pthread_create(&pipe_th, NULL, xref_pipe_worker, &pctx) == 0) {
                                    pipe_started = true;
                                } else {
                                    pthread_mutex_destroy(&pctx.mu);
                                    pthread_cond_destroy(&pctx.cv_work);
                                    pthread_cond_destroy(&pctx.cv_done);
                                    use_pipe = false;
                                }
                            }
                            if (pipe_started) {
                                pthread_mutex_lock(&pctx.mu);
                                while (pctx.has_job) {
                                    pthread_cond_wait(&pctx.cv_done, &pctx.mu);
                                }
                                if (new_carry > 0) {
                                    memcpy(out_bufs[cur_buf ^ 1], active_out + consumed, new_carry);
                                }
                                pctx.job_buf_idx = cur_buf;
                                pctx.job_obj_start = obj_start;
                                pctx.job_n_ent = take;
                                pctx.has_job = true;
                                pthread_cond_signal(&pctx.cv_work);
                                pthread_mutex_unlock(&pctx.mu);

                                cur_buf ^= 1;
                                pair_i += (int64_t)take;
                                single_pair_decoded += (int64_t)take;
                                if (pair_i == pairs[0].cnt) { cur_pair++; pair_i = 0; }
                            } else {
                                xref_decode_fast_chunk(doc->xref, active_out, take, obj_start, w1, w2, w3);
                                pair_i += (int64_t)take;
                                single_pair_decoded += (int64_t)take;
                                if (pair_i == pairs[0].cnt) { cur_pair++; pair_i = 0; }
                                if (new_carry > 0) memmove(active_out, active_out + consumed, new_carry);
                            }
                        } else {
                            if (new_carry > 0) memmove(active_out, active_out + consumed, new_carry);
                        }
                        carry = new_carry;
                    } else {
                        size_t ent_idx = 0;
                        while (ent_idx < n_ent && cur_pair < valid_pairs) {
                            int64_t rem = pairs[cur_pair].cnt - pair_i;
                            size_t take = (n_ent - ent_idx < (size_t)rem) ? (n_ent - ent_idx) : (size_t)rem;
                            const uint8_t *ep = out_buf + ent_idx * stride;
                            int obj_num = (int)(pairs[cur_pair].first + pair_i);

                            if (fast_unseen) {
                                if (!xref_decode_fast_chunk32(doc, st, ep, take, obj_num, w1, w2, w3)) {
                                    stream_ok = false;
                                    break;
                                }
                            } else {
                                for (size_t i = 0; i < take; i++, ep += stride, obj_num++) {
                                    uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
                                    uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
                                    uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
                                    if (!xref_is_seen(st, obj_num) || (allow_override_free && bp_xref_get(doc, obj_num) == 0)) {
                                        xref_mark_seen(st, obj_num);
                                        if (!bp_xref_set(doc, st, obj_num, type, f2, f3)) {
                                            stream_ok = false;
                                            break;
                                        }
                                    }
                                }
                            }
                            ent_idx += take;
                            pair_i += (int64_t)take;
                            if (fast_unseen) single_pair_decoded += (int64_t)take;
                            if (pair_i == pairs[cur_pair].cnt) { cur_pair++; pair_i = 0; }
                        }
                        carry = new_carry;
                        if (carry > 0) memmove(out_buf, out_buf + consumed, carry);
                    }

                    if (iret == Z_STREAM_END || cur_pair >= valid_pairs) {
                        stream_ok = true;
                        break;
                    }
                    if (iret == Z_OK || iret == Z_BUF_ERROR) {
                        if (zs.avail_out == 0 || in_pos < stm_len) continue;
                        stream_ok = (total_out > 0 || stm_len == 0);
                        break;
                    }
                    if (iret == Z_DATA_ERROR && attempt == 0 && total_out == 0) {
                        retry_raw = true;
                        break;
                    }
                    stream_ok = (total_out > 0);
                    break;
                }
                if (pipe_started) {
                    pthread_mutex_lock(&pctx.mu);
                    while (pctx.has_job) {
                        pthread_cond_wait(&pctx.cv_done, &pctx.mu);
                    }
                    pctx.stop = true;
                    pthread_cond_signal(&pctx.cv_work);
                    pthread_mutex_unlock(&pctx.mu);
                    pthread_join(pipe_th, NULL);
                    pthread_mutex_destroy(&pctx.mu);
                    pthread_cond_destroy(&pctx.cv_work);
                    pthread_cond_destroy(&pctx.cv_done);
                }
                bp_inflateEnd(&zs);
                if (!retry_raw) break;
            }
            }
        }

        free(in_buf);
        free(out_buf);
        free(out_buf2);
#ifdef POSIX_FADV_DONTNEED
        if (doc->fd >= 0 && stm_len >= 65536 &&
            doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 128u * 1024u * 1024u) {
            (void)posix_fadvise(doc->fd, (off_t)stm_off, (off_t)stm_len, POSIX_FADV_DONTNEED);
        }
#endif

        if (!stream_ok) {
            if (pairs_heap) free(pairs);
            bp_arena_free(&tmp);
            set_err(err_buf, err_cap, "Failed to decompress XRef stream");
            return false;
        }
        if (fast_unseen && need_seen && single_pair_decoded > 0) {
            xref_mark_range_seen(st, (int)pairs[0].first, (int)single_pair_decoded);
        }
        st->has_entries = true;
        if (pairs_heap) free(pairs);
        bp_arena_free(&tmp);
        return true;
    }

    /* General fallback for predictors or non-Flate XRef streams */
    if (!ensure_xref_cap(doc, st, max_needed, true)) {
        if (pairs_heap) free(pairs);
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Out of memory");
        return false;
    }

    size_t dec_len = 0;
    uint8_t *dec = bp_decode_stream(doc, &tmp, stm, &dec_len);
    if (!dec) {
        if (pairs_heap) free(pairs);
        bp_arena_free(&tmp);
        set_err(err_buf, err_cap, "Failed to decompress XRef stream");
        return false;
    }

    size_t dpos = 0;
    for (int p = 0; p < valid_pairs; p++) {
        int64_t first = pairs[p].first;
        int64_t cnt = pairs[p].cnt;
        for (int64_t i = 0; i < cnt && dpos + stride <= dec_len; i++) {
            const uint8_t *ep = dec + dpos;
            uint64_t type = (w1 == 0) ? 1 : read_be_uint(ep, w1);
            uint64_t f2 = (w2 == 0) ? 0 : read_be_uint(ep + w1, w2);
            uint64_t f3 = (w3 == 0) ? 0 : read_be_uint(ep + w1 + w2, w3);
            dpos += stride;

            int obj_num = (int)(first + i);
            if (!xref_is_seen(st, obj_num) || (allow_override_free && bp_xref_get(doc, obj_num) == 0)) {
                xref_mark_seen(st, obj_num);
                if (!bp_xref_set(doc, st, obj_num, type, f2, f3)) {
                    free(dec);
                    if (pairs_heap) free(pairs);
                    bp_arena_free(&tmp);
                    set_err(err_buf, err_cap, "Out of memory");
                    return false;
                }
            }
        }
    }
    st->has_entries = true;

    free(dec);
    if (pairs_heap) free(pairs);
    bp_arena_free(&tmp);
    return true;
}

/* Linear xref recovery fallback for malformed/hand-edited PDFs whose startxref
 * or xref table/stream is shifted, truncated, or missing. Scans indirect object
 * headers ("<num> <gen> obj") and trailer dictionaries (or /Type /XRef dicts),
 * keeping the last occurrence of each object so incremental updates win. */
static bool bp_recover_xref_scan(bp_doc *doc, char *err_buf, size_t err_cap) {
    const uint8_t *buf = doc->data;
    size_t len = doc->data_len;
    if (!buf || len < 16 || len > 64u * 1024u * 1024u) return false;

    /* Reset any partial xref table left by the failed primary parse */
    free(doc->xref);
    doc->xref = NULL;
    free(doc->xref32);
    doc->xref32 = NULL;
    doc->xref_cap = 0;
    doc->root_obj_num = 0;

    xref_state st = {0};
    int fallback_catalog = 0;
    int found_objs = 0;

    size_t i = 0;
    while (i < len) {
        /* Advance to start of token at line/whitespace boundary */
        if (i > 0 && !is_pdf_ws(buf[i - 1]) && buf[i - 1] != '>' && buf[i - 1] != ']') {
            const uint8_t *nl = (const uint8_t *)memchr(buf + i, '\n', len - i);
            size_t cr_lim = nl ? (size_t)(nl - (buf + i)) : (len - i);
            const uint8_t *cr = (const uint8_t *)memchr(buf + i, '\r', cr_lim);
            if (cr) i = (size_t)(cr - buf) + 1;
            else if (nl) i = (size_t)(nl - buf) + 1;
            else break;
            continue;
        }
        while (i < len && is_pdf_ws(buf[i])) i++;
        if (i >= len) break;

        /* Check for "trailer" */
        if (buf[i] == 't' && i + 7 <= len && memcmp(buf + i, "trailer", 7) == 0 &&
            (i + 7 >= len || is_pdf_sep(buf[i + 7]))) {
            size_t tp = i + 7;
            bp_arena tmp;
            bp_arena_init(&tmp, 4096);
            bp_val *tr = bp_parse_obj_at(doc, &tmp, buf, len, &tp);
            if (tr && tr->type == BP_VAL_DICT) {
                capture_trailer_crypt(doc, tr);
                bp_val *root = bp_dict_get(tr, "Root");
                if (root && root->type == BP_VAL_REF && root->u.ref.num > 0) {
                    doc->root_obj_num = root->u.ref.num;
                }
            }
            bp_arena_free(&tmp);
            i = (tp > i) ? tp : (i + 7);
            continue;
        }

        /* Check for "<obj_num> <gen> obj" */
        if (buf[i] >= '1' && buf[i] <= '9') {
            size_t obj_start = i;
            size_t p = i;
            int64_t onum = 0, ogen = 0;
            if (parse_uint_token(buf, len, &p, &onum) && onum > 0 && onum <= 500000 &&
                p < len && is_pdf_ws(buf[p])) {
                while (p < len && is_pdf_ws(buf[p])) p++;
                if (parse_uint_token(buf, len, &p, &ogen) && ogen >= 0 && ogen <= 65535 &&
                    p < len && is_pdf_ws(buf[p])) {
                    while (p < len && is_pdf_ws(buf[p])) p++;
                    if (p + 3 <= len && memcmp(buf + p, "obj", 3) == 0 &&
                        (p + 3 >= len || is_pdf_sep(buf[p + 3]))) {
                        if (ensure_xref_cap(doc, &st, (int)onum + 1, false)) {
                            /* Overwrite directly so later incremental objects win */
                            bp_xref_set(doc, &st, (int)onum, 1, (uint64_t)obj_start, (uint64_t)ogen);
                            found_objs++;
                        }
                        /* Peek at object dict to spot /Type /Catalog or /Type /XRef */
                        size_t dp = p + 3;
                        skip_ws_comments(buf, len, &dp);
                        if (dp + 2 <= len && buf[dp] == '<' && buf[dp + 1] == '<') {
                            bp_arena tmp;
                            bp_arena_init(&tmp, 4096);
                            size_t dpend = dp;
                            bp_val *d = parse_obj_depth(doc, &tmp, buf, len, &dpend, 0, -2);
                            bp_val *dict = (d && d->type == BP_VAL_STREAM) ? d->u.stream.dict : d;
                            if (dict && dict->type == BP_VAL_DICT) {
                                bp_val *ty = bp_dict_get(dict, "Type");
                                if (ty && ty->type == BP_VAL_NAME) {
                                    if (strcmp(ty->u.str.s, "Catalog") == 0) {
                                        fallback_catalog = (int)onum;
                                    } else if (strcmp(ty->u.str.s, "XRef") == 0) {
                                        capture_trailer_crypt(doc, dict);
                                        bp_val *root = bp_dict_get(dict, "Root");
                                        if (root && root->type == BP_VAL_REF && root->u.ref.num > 0) {
                                            doc->root_obj_num = root->u.ref.num;
                                        }
                                    }
                                }
                            }
                            bp_arena_free(&tmp);
                        }
                        i = p + 3;
                        continue;
                    }
                }
            }
        }

        /* Advance to next line */
        const uint8_t *nl = (const uint8_t *)memchr(buf + i, '\n', len - i);
        size_t cr_lim = nl ? (size_t)(nl - (buf + i)) : (len - i);
        const uint8_t *cr = (const uint8_t *)memchr(buf + i, '\r', cr_lim);
        if (cr) i = (size_t)(cr - buf) + 1;
        else if (nl) i = (size_t)(nl - buf) + 1;
        else break;
    }

    free(st.seen);
    free(st.ht_keys);
    free(st.ht_vals);

    if (doc->root_obj_num <= 0 && fallback_catalog > 0) {
        doc->root_obj_num = fallback_catalog;
    }
    if (found_objs > 0 && doc->root_obj_num > 0) {
        if (err_buf && err_cap > 0) err_buf[0] = '\0';
        return true;
    }
    return false;
}

static bool load_xref(bp_doc *doc, char *err_buf, size_t err_cap) {
    const uint8_t *buf = doc->data;
    size_t len = doc->data_len;
    size_t search_start = (len > 16384) ? (len - 16384) : 0;

    /* Find LAST occurrence of "startxref" in tail */
    size_t sx_pos = SIZE_MAX;
    for (size_t i = len; i >= search_start + 9; i--) {
        size_t p = i - 9;
        if (memcmp(buf + p, "startxref", 9) == 0 &&
            (p == 0 || is_pdf_sep(buf[p - 1])) &&
            (p + 9 >= len || is_pdf_sep(buf[p + 9]))) {
            sx_pos = p + 9;
            break;
        }
    }
    if (sx_pos == SIZE_MAX) {
        if (bp_recover_xref_scan(doc, err_buf, err_cap)) return true;
        set_err(err_buf, err_cap, "startxref not found near EOF");
        return false;
    }

    skip_ws_comments(buf, len, &sx_pos);
    int64_t cur_off = 0;
    if (!parse_uint_token(buf, len, &sx_pos, &cur_off) || (size_t)cur_off >= len) {
        if (bp_recover_xref_scan(doc, err_buf, err_cap)) return true;
        set_err(err_buf, err_cap, "Invalid startxref offset");
        return false;
    }

    xref_state st = {0};
    int64_t visited[128];
    int n_visited = 0;
    bool ok = true;

    while (cur_off >= 0 && (size_t)cur_off < len) {
        bool seen_off = false;
        for (int i = 0; i < n_visited; i++) {
            if (visited[i] == cur_off) { seen_off = true; break; }
        }
        if (seen_off || n_visited >= 128) break;
        visited[n_visited++] = cur_off;

        size_t p = (size_t)cur_off;
        skip_ws_comments(buf, len, &p);
        int64_t prev = -1;
        bool is_classic = (p + 4 <= len && memcmp(buf + p, "xref", 4) == 0 &&
                           (p + 4 >= len || is_pdf_sep(buf[p + 4])));
        if (n_visited == 1) {
            doc->last_startxref = cur_off;
            doc->last_xref_is_stream = !is_classic;
        }
        if (is_classic) {
            ok = parse_classic_xref(doc, &st, p, &prev, err_buf, err_cap);
        } else {
            ok = parse_xref_stream(doc, &st, p, &prev, false, err_buf, err_cap);
        }
        if (!ok) break;
        cur_off = prev;
    }

    free(st.seen);
    free(st.ht_keys);
    free(st.ht_vals);
    if (!ok || doc->root_obj_num <= 0) {
        if (bp_recover_xref_scan(doc, err_buf, err_cap)) return true;
    }
    return ok;
}

/* ==================== Cgroup & Affinity Hardware Detection ==================== */

static void bp_detect_hw_limits(int *threads_out, size_t *mem_budget_out) {
    int cpus = 0;
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        cpus = CPU_COUNT(&set);
    }
#endif
    if (cpus <= 0) {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        long ncpu = (long)si.dwNumberOfProcessors;
#else
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        cpus = (ncpu >= 1 && ncpu <= 64) ? (int)ncpu : (ncpu > 64 ? 64 : 4);
    }

    size_t mem_limit = 0;
#ifdef _WIN32
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) {
        mem_limit = (size_t)ms.ullTotalPhys;
    }
#elif defined(__APPLE__)
    uint64_t mem_sz = 0;
    size_t mem_sz_len = sizeof(mem_sz);
    if (sysctlbyname("hw.memsize", &mem_sz, &mem_sz_len, NULL, 0) == 0 && mem_sz > 0) {
        mem_limit = (size_t)mem_sz;
    }
#elif defined(__linux__)
    /* Cgroup v2 cpu.max: "<quota|max> <period>" */
    FILE *f = fopen("/sys/fs/cgroup/cpu.max", "r");
    if (f) {
        char qbuf[64] = {0};
        long long period = 0;
        if (fscanf(f, "%63s %lld", qbuf, &period) == 2 && period > 0 && strcmp(qbuf, "max") != 0) {
            long long quota = strtoll(qbuf, NULL, 10);
            if (quota > 0) {
                int cg_cpus = (int)((quota + period - 1) / period);
                if (cg_cpus < 1) cg_cpus = 1;
                if (cg_cpus < cpus) cpus = cg_cpus;
            }
        }
        fclose(f);
    } else {
        /* Cgroup v1 fallback */
        FILE *fq = fopen("/sys/fs/cgroup/cpu/cpu.cfs_quota_us", "r");
        FILE *fp = fopen("/sys/fs/cgroup/cpu/cpu.cfs_period_us", "r");
        if (fq && fp) {
            long long quota = 0, period = 0;
            if (fscanf(fq, "%lld", &quota) == 1 && fscanf(fp, "%lld", &period) == 1 && quota > 0 && period > 0) {
                int cg_cpus = (int)((quota + period - 1) / period);
                if (cg_cpus < 1) cg_cpus = 1;
                if (cg_cpus < cpus) cpus = cg_cpus;
            }
        }
        if (fq) fclose(fq);
        if (fp) fclose(fp);
    }

    /* Cgroup v2 memory.max */
    f = fopen("/sys/fs/cgroup/memory.max", "r");
    if (f) {
        char mbuf[64] = {0};
        if (fscanf(f, "%63s", mbuf) == 1 && strcmp(mbuf, "max") != 0) {
            unsigned long long v = strtoull(mbuf, NULL, 10);
            if (v > 0 && v < (1ULL << 50)) mem_limit = (size_t)v;
        }
        fclose(f);
    } else {
        f = fopen("/sys/fs/cgroup/memory/memory.limit_in_bytes", "r");
        if (f) {
            unsigned long long v = 0;
            if (fscanf(f, "%llu", &v) == 1 && v > 0 && v < (1ULL << 50)) mem_limit = (size_t)v;
            fclose(f);
        }
    }

    /* Host MemTotal cap from /proc/meminfo */
    f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            unsigned long long kb = 0;
            if (sscanf(line, "MemTotal: %llu kB", &kb) == 1 && kb > 0) {
                size_t total_b = (size_t)kb * 1024u;
                if (mem_limit == 0 || total_b < mem_limit) mem_limit = total_b;
                break;
            }
        }
        fclose(f);
    }
#endif

    const char *env_mem = getenv("KRET_PDF_MEM_MB");
    if (env_mem && env_mem[0]) {
        long mb = strtol(env_mem, NULL, 10);
        if (mb >= 8) mem_limit = (size_t)mb * 1024u * 1024u;
    }

#if defined(__linux__) && defined(__GLIBC__)
    if (mem_limit > 0 && mem_limit <= 96u * 1024u * 1024u) {
        (void)mallopt(M_MMAP_THRESHOLD, 128 * 1024);
        (void)mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    }
#endif

    /* Cap default threads to avoid wasting stack/scratch RAM on high-core hosts or tiny RAM devices */
    if (cpus > 16) cpus = 16;
    if (mem_limit > 0) {
        if (mem_limit <= 80u * 1024u * 1024u) {
            if (cpus > 1) cpus = 1;
        } else if (mem_limit <= 128u * 1024u * 1024u) {
            if (cpus > 2) cpus = 2;
        } else if (mem_limit <= 256u * 1024u * 1024u) {
            if (cpus > 4) cpus = 4;
        }
    }

    const char *env_th = getenv("KRET_PDF_THREADS");
    if (env_th && env_th[0]) {
        long t = strtol(env_th, NULL, 10);
        if (t >= 1 && t <= 64) cpus = (int)t;
    }
    if (cpus < 1) cpus = 1;

    *threads_out = cpus;
    *mem_budget_out = mem_limit;
}

/* ==================== Document Lifecycle ==================== */

static bp_doc *open_common(bp_doc *doc, const char *password, char *err_buf, size_t err_cap) {
    /* Verify %PDF- header within first 1024 bytes */
    size_t hdr_limit = doc->data_len < 1024 ? doc->data_len : 1024;
    bool has_hdr = false;
    for (size_t i = 0; i + 5 <= hdr_limit; i++) {
        if (memcmp(doc->data + i, "%PDF-", 5) == 0) {
            has_hdr = true;
            break;
        }
    }
    if (!has_hdr) {
        set_err(err_buf, err_cap, "Missing %PDF- header");
        bp_close(doc);
        return NULL;
    }

    bp_detect_hw_limits(&doc->num_threads, &doc->mem_budget_bytes);

    bp_arena_init(&doc->meta_arena, 64 * 1024);
    pthread_mutex_init(&doc->cache_mu, NULL);
    for (int i = 0; i < BP_OBJSTM_CACHE_SLOTS; i++) {
        doc->objstm_cache[i].stm_obj_num = -1;
    }

    if (!load_xref(doc, err_buf, err_cap)) {
        bp_close(doc);
        return NULL;
    }

    bool xref_recovered = false;
    bp_val *catalog = NULL;
    bp_val *pages_root = NULL;
    for (;;) {
        if (doc->encrypt_obj_num != 0 && !doc->encrypted) {
            if (!bp_crypt_load_setup(doc, &doc->meta_arena, password, err_buf, err_cap)) {
                if (!xref_recovered && bp_recover_xref_scan(doc, err_buf, err_cap)) {
                    xref_recovered = true;
                    continue;
                }
                bp_close(doc);
                return NULL;
            }
        }
        if (doc->root_obj_num <= 0) {
            if (!xref_recovered && bp_recover_xref_scan(doc, err_buf, err_cap)) {
                xref_recovered = true;
                continue;
            }
            set_err(err_buf, err_cap, "Missing /Root catalog reference");
            bp_close(doc);
            return NULL;
        }

        catalog = bp_load_obj(doc, &doc->meta_arena, doc->root_obj_num);
        if (!catalog || catalog->type != BP_VAL_DICT) {
            if (!xref_recovered && bp_recover_xref_scan(doc, err_buf, err_cap)) {
                xref_recovered = true;
                continue;
            }
            set_err(err_buf, err_cap, "Invalid /Root catalog object");
            bp_close(doc);
            return NULL;
        }

        bp_val *pages_ref = bp_dict_get(catalog, "Pages");
        if (!pages_ref || pages_ref->type != BP_VAL_REF) {
            if (!xref_recovered && bp_recover_xref_scan(doc, err_buf, err_cap)) {
                xref_recovered = true;
                continue;
            }
            set_err(err_buf, err_cap, "Missing /Pages reference in catalog");
            bp_close(doc);
            return NULL;
        }
        doc->pages_root_obj_num = pages_ref->u.ref.num;

        bp_val *outlines_ref = bp_dict_get(catalog, "Outlines");
        if (outlines_ref && outlines_ref->type == BP_VAL_REF) {
            doc->outlines_obj_num = outlines_ref->u.ref.num;
        }

        /* Read /Count from /Pages root ONLY - O(1), no page tree traversal! */
        pages_root = bp_load_obj(doc, &doc->meta_arena, doc->pages_root_obj_num);
        if (!pages_root || pages_root->type != BP_VAL_DICT) {
            if (!xref_recovered && bp_recover_xref_scan(doc, err_buf, err_cap)) {
                xref_recovered = true;
                continue;
            }
            set_err(err_buf, err_cap, "Invalid /Pages root object");
            bp_close(doc);
            return NULL;
        }
        break;
    }

    int64_t cnt = bp_val_int(bp_dict_get_resolved(doc, &doc->meta_arena, pages_root, "Count"), -1);
    if (cnt < 0 || cnt > INT_MAX) {
        /* Fallback if root is a single /Page */
        if (bp_val_is_name(bp_dict_get(pages_root, "Type"), "Page")) {
            cnt = 1;
        } else {
            set_err(err_buf, err_cap, "Invalid /Count on /Pages root");
            bp_close(doc);
            return NULL;
        }
    }
    doc->page_count = (int)cnt;
    return doc;
}

const char *bp_version(void) {
    return KRET_PDF_ENGINE_VERSION;
}

bp_doc *bp_open_file_password(const char *path, const char *password,
                              char *err_buf, size_t err_cap) {
    if (!path) {
        set_err(err_buf, err_cap, "NULL file path");
        return NULL;
    }
#ifdef _WIN32
    int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        set_err(err_buf, err_cap, strerror(errno));
        return NULL;
    }
    struct _stat64 st;
    if (_fstat64(fd, &st) != 0 || st.st_size < 8) {
        close(fd);
        set_err(err_buf, err_cap, "Invalid or too-small file");
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    HANDLE fh = (HANDLE)_get_osfhandle(fd);
    HANDLE hmap = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!hmap) {
        close(fd);
        set_err(err_buf, err_cap, "CreateFileMapping failed");
        return NULL;
    }
    void *mapped = MapViewOfFile(hmap, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(hmap);
    if (!mapped) {
        close(fd);
        set_err(err_buf, err_cap, "MapViewOfFile failed");
        return NULL;
    }
#else
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        set_err(err_buf, err_cap, strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 8) {
        close(fd);
        set_err(err_buf, err_cap, "Invalid or too-small file");
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    void *mapped = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        set_err(err_buf, err_cap, strerror(errno));
        return NULL;
    }
    posix_madvise(mapped, len, POSIX_MADV_RANDOM);
#endif

    bp_doc *doc = (bp_doc *)calloc(1, sizeof(bp_doc));
    if (!doc) {
#ifdef _WIN32
        UnmapViewOfFile(mapped);
#else
        munmap(mapped, len);
#endif
        close(fd);
        set_err(err_buf, err_cap, "Out of memory");
        return NULL;
    }
    doc->data = (const uint8_t *)mapped;
    doc->data_len = len;
    doc->owns_mmap = true;
    doc->fd = fd;
    return open_common(doc, password, err_buf, err_cap);
}

bp_doc *bp_open_file(const char *path, char *err_buf, size_t err_cap) {
    return bp_open_file_password(path, NULL, err_buf, err_cap);
}

bp_doc *bp_open_memory_password(const uint8_t *data, size_t len, const char *password,
                                char *err_buf, size_t err_cap) {
    if (!data || len < 8) {
        set_err(err_buf, err_cap, "Invalid memory buffer");
        return NULL;
    }
    bp_doc *doc = (bp_doc *)calloc(1, sizeof(bp_doc));
    if (!doc) {
        set_err(err_buf, err_cap, "Out of memory");
        return NULL;
    }
    doc->data = data;
    doc->data_len = len;
    doc->owns_mmap = false;
    doc->fd = -1;
    return open_common(doc, password, err_buf, err_cap);
}

bp_doc *bp_open_memory(const uint8_t *data, size_t len, char *err_buf, size_t err_cap) {
    return bp_open_memory_password(data, len, NULL, err_buf, err_cap);
}

void bp_trim_caches(bp_doc *doc) {
    if (!doc) return;
    pthread_mutex_lock(&doc->cache_mu);
    for (int i = 0; i < BP_OBJSTM_CACHE_SLOTS; i++) {
        free_objstm_slot(&doc->objstm_cache[i]);
    }
    for (int i = 0; i < doc->form_cache_len; i++) {
        free(doc->form_cache[i].rgba);
    }
    doc->form_cache_len = 0;
    doc->form_cache_bytes = 0;
    for (int i = 0; i < doc->aa_cache_len; i++) {
        free(doc->aa_cache[i].rgba);
    }
    doc->aa_cache_len = 0;
    doc->aa_cache_bytes = 0;
    doc->aa_seen_len = 0;
    doc->aa_seen_next = 0;
    for (int i = 0; i < doc->sh_cache_len; i++) {
        free(doc->sh_cache[i].rgba);
    }
    doc->sh_cache_len = 0;
    for (int i = 0; i < 8; i++) {
        if (doc->smask_cache[i].lum && doc->smask_cache[i].in_use == 0) {
            free(doc->smask_cache[i].lum);
            memset(&doc->smask_cache[i], 0, sizeof(doc->smask_cache[i]));
        }
    }
    if (doc->fonts) {
        bp_font_cache_trim(doc->fonts);
    }
    pthread_mutex_unlock(&doc->cache_mu);
    /* bp_docfonts_trim() takes doc->cache_mu itself, so it runs after the
     * unlock above. Programs still referenced by a live arena stay alive. */
    bp_docfonts_trim(doc);
    /* Explicit prefetch trim: drop queued speculative neighbours and release
     * the reusable render buffer. An in-flight step (possible only if the
     * owner is stepping from another thread) discards its pass and frees its
     * buffer when the callback returns. NULL for documents that never opted
     * in, so the default path does no prefetch work. */
    if (doc->prefetch) bp_prefetch_trim(doc->prefetch);
    /* The page cache has its own lock and an atomically attached slot (a
     * concurrent lazy render may install one), so trim through the slot API
     * rather than reading doc->pagecache directly. */
    bp_pagecache_trim_slot(&doc->pagecache);
    /* Drop retained display-list pages; in-flight replays keep their own pin. */
    bp_dlist_trim_slot(&doc->dlist);
    /* The search cache also has its own lock and an atomically attached slot;
     * trimming retires pinned entries for their in-flight searches to free. */
    bp_layout_searchcache_trim(doc);
#if defined(__linux__) && defined(__GLIBC__)
    (void)malloc_trim(0);
#endif
}

void bp_close(bp_doc *doc) {
    if (!doc) return;

    for (int i = 0; i < BP_OBJSTM_CACHE_SLOTS; i++) {
        free_objstm_slot(&doc->objstm_cache[i]);
    }
    bp_form_edits_destroy(doc);
    /* Free the per-document decoded font-program cache before its document
     * mutex goes away: bp_docfonts_destroy() locks doc->cache_mu. It is a
     * no-op when the cache was never created (including early bp_close() on
     * a partially opened bp_doc), and does not create one. */
    bp_docfonts_destroy(doc);
    /* Join any prefetch step before the page cache it renders through is
     * destroyed. bp_prefetch_destroy() waits for a step that is inside its
     * render callback to return; doc->prefetch is NULL unless the viewer
     * opted in, so this is a single NULL check by default. */
    if (doc->prefetch) {
        bp_prefetch_destroy(doc->prefetch);
        doc->prefetch = NULL;
    }
    /* Free retained page images before the document goes away. The slot is
     * detached atomically so a stale cache pointer can never be reached
     * through the document afterwards. */
    bp_pagecache_destroy_slot(&doc->pagecache);
    bp_dlist_destroy_slot(&doc->dlist);
    bp_layout_searchcache_destroy(doc);
    pthread_mutex_destroy(&doc->cache_mu);

    free(doc->tree_idx.page_objs);
    free(doc->tree_idx.mb_pages);
    free(doc->tree_idx.mb_rects);
    free(doc->tree_idx.rot_pages);
    free(doc->tree_idx.rot_vals);
    free(doc->tree_idx.res_pages);
    free(doc->tree_idx.res_objs);
    free(doc->tree_idx.res_node_objs);
    free(__atomic_load_n(&doc->tree_kid_cache, __ATOMIC_RELAXED));

    for (int i = 0; i < doc->form_cache_len; i++) {
        free(doc->form_cache[i].rgba);
    }
    free(doc->form_cache);

    for (int i = 0; i < doc->aa_cache_len; i++) {
        free(doc->aa_cache[i].rgba);
    }
    free(doc->aa_cache);

    for (int i = 0; i < doc->sh_cache_len; i++) {
        free(doc->sh_cache[i].rgba);
    }
    free(doc->sh_cache);
    for (int i = 0; i < 8; i++) {
        free(doc->smask_cache[i].lum);
    }

    if (doc->fonts) {
        bp_font_cache_destroy(doc->fonts);
    }

    bp_crypt_clear(doc);
    bp_arena_free(&doc->meta_arena);
    free(doc->xref);
    free(doc->xref32);
    free(doc->xref32_stms);

    if (doc->owns_mmap && doc->data) {
#ifdef _WIN32
        UnmapViewOfFile((const void *)doc->data);
#else
        munmap((void *)doc->data, doc->data_len);
#endif
    }
    if (doc->fd >= 0) {
        close(doc->fd);
    }
    free(doc);
#if defined(__linux__) && defined(__GLIBC__)
    (void)malloc_trim(0);
#endif
}

/* ==================== Opt-In Manual-Navigation Adjacent Prefetch ==================== */

static int bp_doc_prefetch_render(void *ctx, int page_idx, int wpx, int hpx,
                                  const bp_render_opts *opts, uint8_t *rgba_out) {
    return bp_render_page((bp_doc *)ctx, page_idx, wpx, hpx, opts, rgba_out);
}

/* Cooperative and opt-in: the object is created by the first valid manual
 * navigation request and never before, so viewers that do not ask for
 * prefetch keep prefetch == NULL and pay nothing. The render callback is
 * bp_render_page() on the same document. It runs only inside
 * bp_doc_prefetch_step(), which the owner calls on its rendering thread (or
 * inside the same per-document serialization used for foreground renders),
 * never on a background thread: one bp_doc is not a concurrent-render API. */
int bp_doc_prefetch_note_manual_nav(bp_doc *doc, int page_idx, int wpx, int hpx,
                                    const bp_render_opts *opts, int direction) {
    if (!doc) return 0;
    /* Impossible requests create nothing, but still cancel older speculative
     * work if a prefetch object already exists. */
    if (doc->page_count <= 1 || page_idx < 0 || page_idx >= doc->page_count) {
        if (doc->prefetch) bp_prefetch_cancel(doc->prefetch);
        return 0;
    }
    if (!doc->prefetch) {
        /* Tight-memory documents keep no page images (budget 0), so prefetch
         * stays a no-op and does not even allocate its small object. */
        size_t budget = bp_pagecache_budget(doc->mem_budget_bytes);
        if (budget == 0) return 0;
        bp_prefetch *pf = bp_prefetch_create(budget, bp_doc_prefetch_render, doc);
        if (!pf) return 0;
        doc->prefetch = pf;
    }
    return bp_prefetch_note_manual_nav(doc->prefetch, page_idx, doc->page_count,
                                       wpx, hpx, opts, direction);
}

/* At most one bounded render pass per call: one bp_render_page() of one
 * adjacent page, never two callbacks at once. Returns 1 when a pass ran (call
 * again while idle), 0 when there is nothing to do, the work was superseded
 * or the pass could not be allocated, and negative when the render failed. */
int bp_doc_prefetch_step(bp_doc *doc) {
    if (!doc || !doc->prefetch) return 0;
    bp_prefetch_status st = bp_prefetch_step(doc->prefetch);
    if (st == BP_PREFETCH_PROGRESS || st == BP_PREFETCH_DONE) return 1;
    if (st == BP_PREFETCH_FAILED) return -1;
    return 0;
}

void bp_doc_prefetch_cancel(bp_doc *doc) {
    if (doc && doc->prefetch) bp_prefetch_cancel(doc->prefetch);
}

int bp_page_count(const bp_doc *doc) {
    return doc ? doc->page_count : 0;
}

/* ==================== Lightweight Parallel Page-Tree Scanner ==================== */

typedef struct mb_rec {
    int32_t obj_num;
    double rect[4];
} mb_rec;

typedef struct rot_rec {
    int32_t obj_num;
    int32_t rot;
} rot_rec;

typedef struct res_rec {
    int32_t obj_num;
    int32_t res_obj; /* >0 if indirect ref, -1 if inline dict */
} res_rec;

#define PT_WORKER_SAMPLES 64

typedef struct pt_worker_out {
    int32_t *kids_pool;
    int32_t kids_len;
    int32_t kids_cap;

    mb_rec *mbs;
    int mb_len, mb_cap;

    rot_rec *rots;
    int rot_len, rot_cap;

    res_rec *ress;
    int res_len, res_cap;

    uint32_t inl2_count;
    int32_t  inl2_samples[PT_WORKER_SAMPLES];
} pt_worker_out;

#define PT_F_INLINE2 (1ULL << 63)
#define PT_F_POOL    (1ULL << 62)
#define PT_ATTR_MB   1u
#define PT_ATTR_ROT  2u
#define PT_ATTR_RES  4u

typedef struct pt_scan_ctx {
    bp_doc *doc;
    const int *stm_list;
    int n_stm;
    int root_stm_num;
    atomic_int next_stm;

    uint64_t *nodes;
    uint8_t  *leaf_bits;

    pt_worker_out *workers;
    int num_workers;
} pt_scan_ctx;

static inline void pt_mark_leaf(pt_scan_ctx *ctx, int obj_num) {
    __atomic_fetch_or(&ctx->leaf_bits[obj_num >> 3], (uint8_t)(1u << (obj_num & 7)), __ATOMIC_RELAXED);
}

static inline bool pt_is_leaf(const pt_scan_ctx *ctx, int obj_num) {
    return (ctx->leaf_bits[obj_num >> 3] & (uint8_t)(1u << (obj_num & 7))) != 0;
}

static inline uint8_t pt_node_kind(uint64_t v) {
    if (v >> 62) return 1;
    return (uint8_t)((v >> 57) & 3u);
}

static inline uint8_t pt_node_attr(uint64_t v) {
    if (v & PT_F_INLINE2) return (uint8_t)((v >> 60) & 7u);
    if (v & PT_F_POOL)    return (uint8_t)((v >> 59) & 7u);
    return (uint8_t)((v >> 53) & 7u);
}

static inline bool pt_node_od_checked(uint64_t v) {
    return ((v >> 62) == 0) && (((v >> 56) & 1u) != 0);
}

static inline int32_t pt_node_klen(uint64_t v) {
    if (v & PT_F_INLINE2) return 2;
    if (v & PT_F_POOL)    return (int32_t)((v >> 28) & 0x1FFFFFFu);
    return (int32_t)((v >> 52) & 1u);
}

static inline int32_t pt_node_kid(const pt_scan_ctx *ctx, uint64_t v, int32_t idx) {
    if (v & PT_F_INLINE2) {
        return (idx == 0) ? (int32_t)(v & 0x3FFFFFFFu) : (int32_t)((v >> 30) & 0x3FFFFFFFu);
    }
    if (v & PT_F_POOL) {
        return ctx->workers[(v >> 53) & 63u].kids_pool[(size_t)(v & 0xFFFFFFFu) + (size_t)idx];
    }
    return (int32_t)(v & 0x3FFFFFFFu);
}

static inline uint64_t pt_make_leaf_page(bool od) {
    return (2ULL << 57) | (od ? (1ULL << 56) : 0ULL);
}

static inline uint64_t pt_make_pages_01(int32_t klen, int32_t kid0, uint8_t attr, bool od) {
    return (1ULL << 57) | (od ? (1ULL << 56) : 0ULL) |
           ((uint64_t)(attr & 7u) << 53) |
           (klen ? ((1ULL << 52) | (uint64_t)(kid0 & 0x3FFFFFFF)) : 0ULL);
}

static inline uint64_t pt_make_pages_2(int32_t kid0, int32_t kid1, uint8_t attr) {
    return PT_F_INLINE2 | ((uint64_t)(attr & 7u) << 60) |
           ((uint64_t)(kid1 & 0x3FFFFFFF) << 30) | (uint64_t)(kid0 & 0x3FFFFFFF);
}

static inline uint64_t pt_make_pages_pool(int tid, int32_t klen, int32_t kids_off, uint8_t attr) {
    return PT_F_POOL | ((uint64_t)(attr & 7u) << 59) |
           ((uint64_t)(tid & 63) << 53) |
           ((uint64_t)(klen & 0x1FFFFFF) << 28) | (uint64_t)(kids_off & 0xFFFFFFF);
}

/* Fast allocation-free value skipper for scanning non-target PDF dict values */
static void scan_skip_val(const uint8_t *buf, size_t len, size_t *pos) {
    size_t p = *pos;
    while (p < len && (k_pdf_cls[buf[p]] & BP_CC_WS)) p++;
    if (p < len && buf[p] == '%') skip_ws_comments(buf, len, &p);
    if (p >= len) { *pos = p; return; }

    int nest = 0;
    for (;;) {
        if (nest == 0) {
            while (p < len && (k_pdf_cls[buf[p]] & BP_CC_WS)) p++;
            if (p < len && buf[p] == '%') skip_ws_comments(buf, len, &p);
        }
        if (p >= len) break;

        uint8_t c = buf[p];
        if (c == '/') {
            p++;
            while (p < len && !(k_pdf_cls[buf[p]] & BP_CC_SEP)) p++;
            if (nest == 0) break;
        } else if (!(k_pdf_cls[c] & BP_CC_DEL) && !(k_pdf_cls[c] & BP_CC_WS)) {
            /* Number, boolean, null, or N G R */
            uint8_t first_c = c;
            p++;
            while (p < len && !(k_pdf_cls[buf[p]] & BP_CC_SEP)) p++;
            if (nest == 0) {
                if (k_pdf_cls[first_c] & BP_CC_DIG) {
                    size_t look = p;
                    while (look < len && (k_pdf_cls[buf[look]] & BP_CC_WS)) look++;
                    if (look < len && buf[look] == '%') skip_ws_comments(buf, len, &look);
                    if (look < len && (k_pdf_cls[buf[look]] & BP_CC_DIG)) {
                        while (look < len && (k_pdf_cls[buf[look]] & BP_CC_DIG)) look++;
                        if (look >= len || (k_pdf_cls[buf[look]] & BP_CC_SEP)) {
                            while (look < len && (k_pdf_cls[buf[look]] & BP_CC_WS)) look++;
                            if (look < len && buf[look] == '%') skip_ws_comments(buf, len, &look);
                            if (look < len && buf[look] == 'R' &&
                                (look + 1 >= len || (k_pdf_cls[buf[look + 1]] & BP_CC_SEP))) {
                                p = look + 1;
                            }
                        }
                    }
                }
                break;
            }
        } else if (c == '[') {
            p++;
            nest++;
        } else if (c == ']') {
            if (nest == 0) break;
            p++;
            nest--;
            if (nest == 0) break;
        } else if (c == '<') {
            if (p + 1 < len && buf[p + 1] == '<') {
                p += 2;
                nest++;
            } else {
                p++;
                while (p < len && buf[p] != '>') p++;
                if (p < len) p++;
                if (nest == 0) break;
            }
        } else if (c == '>') {
            if (p + 1 < len && buf[p + 1] == '>') {
                if (nest == 0) break;
                p += 2;
                nest--;
                if (nest == 0) break;
            } else {
                p++;
                if (nest == 0) break;
            }
        } else if (c == '(') {
            p++;
            int pdepth = 1;
            while (p < len && pdepth > 0) {
                uint8_t sc = buf[p++];
                if (sc == '\\') {
                    if (p < len) p++;
                } else if (sc == '(') {
                    pdepth++;
                } else if (sc == ')') {
                    pdepth--;
                }
            }
            if (nest == 0) break;
        } else if (c == '%') {
            p++;
            while (p < len && buf[p] != '\n' && buf[p] != '\r') p++;
        } else {
            p++;
        }
    }
    *pos = p;
}

static size_t scan_read_name(const uint8_t *buf, size_t len, size_t *pos, char *out, size_t out_cap) {
    size_t p = *pos + 1; /* skip '/' */
    size_t n = 0;
    while (p < len && !is_pdf_sep(buf[p])) {
        char ch;
        if (buf[p] == '#' && p + 2 < len) {
            int h1 = hex_val(buf[p + 1]);
            int h2 = hex_val(buf[p + 2]);
            if (h1 >= 0 && h2 >= 0) {
                ch = (char)((h1 << 4) | h2);
                p += 3;
                if (n + 1 < out_cap) out[n++] = ch;
                continue;
            }
        }
        ch = (char)buf[p++];
        if (n + 1 < out_cap) out[n++] = ch;
    }
    out[n] = '\0';
    *pos = p;
    return n;
}

static bool worker_push_kid(pt_worker_out *w, int32_t **local_kids, int *lk_len, int *lk_cap, int32_t kid) {
    (void)w;
    if (*lk_len == *lk_cap) {
        int nc = (*lk_cap) * 2;
        int32_t *nk = (int32_t *)malloc((size_t)nc * sizeof(int32_t));
        if (!nk) return false;
        memcpy(nk, *local_kids, (size_t)(*lk_len) * sizeof(int32_t));
        if (*lk_cap > 64) free(*local_kids);
        *local_kids = nk;
        *lk_cap = nc;
    }
    (*local_kids)[(*lk_len)++] = kid;
    return true;
}

static bool worker_grow_kids_pool(pt_worker_out *w, int32_t needed_extra) {
    if (w->kids_len + needed_extra <= w->kids_cap) return true;
    int32_t nc = w->kids_cap ? w->kids_cap : 65536;
    while (nc < w->kids_len + needed_extra) nc *= 2;
    int32_t *np = (int32_t *)bp_vm_realloc(w->kids_pool,
                                            (size_t)w->kids_cap * sizeof(int32_t),
                                            (size_t)nc * sizeof(int32_t));
    if (!np) return false;
    w->kids_pool = np;
    w->kids_cap = nc;
    return true;
}

static void pt_store_pages_node(pt_scan_ctx *ctx, int tid, pt_worker_out *w,
                                int obj_num, const int32_t *local_kids, int lk_len, uint8_t attr) {
    if (lk_len <= 1) {
        ctx->nodes[obj_num] = pt_make_pages_01(lk_len, lk_len ? local_kids[0] : 0, attr, false);
    } else if (lk_len == 2) {
        ctx->nodes[obj_num] = pt_make_pages_2(local_kids[0], local_kids[1], attr);
        if (attr == 0) {
            uint32_t idx = w->inl2_count++;
            if (idx < PT_WORKER_SAMPLES) {
                w->inl2_samples[idx] = obj_num;
            } else {
                uint32_t h32 = (uint32_t)(((uint64_t)(idx + 1u) * 2654435761ULL) >> 16);
                uint32_t r = (uint32_t)(((uint64_t)h32 * (uint64_t)(idx + 1u)) >> 32);
                if (r < PT_WORKER_SAMPLES) w->inl2_samples[r] = obj_num;
            }
        }
    } else if (lk_len <= 0x01FFFFFF) {
        if (worker_grow_kids_pool(w, lk_len) && w->kids_len <= 0x0FFFFFFF) {
            ctx->nodes[obj_num] = pt_make_pages_pool(tid, lk_len, w->kids_len, attr);
            memcpy(w->kids_pool + w->kids_len, local_kids, (size_t)lk_len * sizeof(int32_t));
            w->kids_len += lk_len;
        }
    }
}

static void scan_page_or_pages_dict(pt_scan_ctx *ctx, int tid, pt_worker_out *w,
                                    int obj_num, const uint8_t *buf, size_t len, size_t pos) {
    while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
    if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);
    if (pos + 1 >= len || buf[pos] != '<' || buf[pos + 1] != '<') return;
    pos += 2;

    int kind = 0; /* 1 = Pages, 2 = Page */
    int32_t kids_stack[64];
    int32_t *local_kids = kids_stack;
    int lk_len = 0;
    int lk_cap = 64;
    int xref_cap = ctx->doc->xref_cap;

    size_t mb_pos = 0, rot_pos = 0, res_pos = 0;
    char key_buf[64];
    char val_buf[64];

    for (;;) {
        while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
        if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);
        if (pos + 1 < len && buf[pos] == '>' && buf[pos + 1] == '>') {
            pos += 2;
            break;
        }
        if (pos >= len) break;
        if (buf[pos] != '/') {
            size_t before = pos;
            scan_skip_val(buf, len, &pos);
            if (pos == before) pos++;
            continue;
        }

        const char *kptr = NULL;
        size_t klen = 0;
        {
            size_t ks = pos + 1;
            size_t kp = ks;
            bool has_hex = false;
            while (kp < len && !(k_pdf_cls[buf[kp]] & BP_CC_SEP)) {
                if (buf[kp] == '#') has_hex = true;
                kp++;
            }
            if (!has_hex) {
                kptr = (const char *)(buf + ks);
                klen = kp - ks;
                pos = kp;
            } else {
                klen = scan_read_name(buf, len, &pos, key_buf, sizeof(key_buf));
                kptr = key_buf;
            }
        }

        while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
        if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);

        if (klen == 4 && memcmp(kptr, "Type", 4) == 0) {
            if (pos < len && buf[pos] == '/') {
                const char *vptr = NULL;
                size_t vlen = 0;
                size_t vs = pos + 1;
                size_t vp = vs;
                bool has_hex = false;
                while (vp < len && !(k_pdf_cls[buf[vp]] & BP_CC_SEP)) {
                    if (buf[vp] == '#') has_hex = true;
                    vp++;
                }
                if (!has_hex) {
                    vptr = (const char *)(buf + vs);
                    vlen = vp - vs;
                    pos = vp;
                } else {
                    vlen = scan_read_name(buf, len, &pos, val_buf, sizeof(val_buf));
                    vptr = val_buf;
                }
                if (vlen == 5 && memcmp(vptr, "Pages", 5) == 0) {
                    kind = 1;
                } else if (vlen == 4 && memcmp(vptr, "Page", 4) == 0) {
                    /* Leaf page found: record immediately and exit without scanning rest! */
                    pt_mark_leaf(ctx, obj_num);
                    if (lk_cap > 64) free(local_kids);
                    return;
                } else {
                    /* Not /Pages or /Page -> skip entire object immediately */
                    if (lk_cap > 64) free(local_kids);
                    return;
                }
            } else {
                scan_skip_val(buf, len, &pos);
            }
        } else if (klen == 4 && memcmp(kptr, "Kids", 4) == 0) {
            if (pos < len && buf[pos] == '[') {
                pos++;
                for (;;) {
                    while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
                    if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);
                    if (pos >= len) break;
                    if (buf[pos] == ']') { pos++; break; }

                    /* Fast inline parse for "<obj> 0 R" or "<obj> <gen> R" */
                    size_t p2 = pos;
                    if ((unsigned)(buf[p2] - '0') <= 9u) {
                        uint64_t rn = (uint64_t)(buf[p2++] - '0');
                        while (p2 < len && (unsigned)(buf[p2] - '0') <= 9u) {
                            rn = rn * 10u + (uint64_t)(buf[p2++] - '0');
                        }
                        if (p2 - pos <= 9u) {
                            if (p2 + 4u <= len && memcmp(buf + p2, " 0 R", 4) == 0 &&
                                (p2 + 4u == len || (k_pdf_cls[buf[p2 + 4u]] & BP_CC_SEP))) {
                                pos = p2 + 4u;
                                if (rn > 0 && rn < (uint64_t)xref_cap) {
                                    worker_push_kid(w, &local_kids, &lk_len, &lk_cap, (int32_t)rn);
                                }
                                continue;
                            }
                            if (p2 < len && (k_pdf_cls[buf[p2]] & BP_CC_WS)) {
                                while (p2 < len && (k_pdf_cls[buf[p2]] & BP_CC_WS)) p2++;
                                if (p2 < len && (unsigned)(buf[p2] - '0') <= 9u) {
                                    while (p2 < len && (unsigned)(buf[p2] - '0') <= 9u) p2++;
                                    if (p2 < len && (k_pdf_cls[buf[p2]] & BP_CC_WS)) {
                                        while (p2 < len && (k_pdf_cls[buf[p2]] & BP_CC_WS)) p2++;
                                        if (p2 < len && buf[p2] == 'R' &&
                                            (p2 + 1 >= len || (k_pdf_cls[buf[p2 + 1]] & BP_CC_SEP))) {
                                            pos = p2 + 1;
                                            if (rn > 0 && rn < (uint64_t)xref_cap) {
                                                worker_push_kid(w, &local_kids, &lk_len, &lk_cap, (int32_t)rn);
                                            }
                                            continue;
                                        }
                                    }
                                }
                            }
                        }
                    }

                    int64_t ref_n = 0, ref_g = 0;
                    size_t save = pos;
                    if (parse_uint_token(buf, len, &pos, &ref_n)) {
                        while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
                        if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);
                        if (parse_uint_token(buf, len, &pos, &ref_g)) {
                            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
                            if (pos < len && buf[pos] == '%') skip_ws_comments(buf, len, &pos);
                            if (pos < len && buf[pos] == 'R' && (pos + 1 >= len || (k_pdf_cls[buf[pos + 1]] & BP_CC_SEP))) {
                                pos++;
                                if (ref_n > 0 && ref_n < (int64_t)xref_cap) {
                                    worker_push_kid(w, &local_kids, &lk_len, &lk_cap, (int32_t)ref_n);
                                }
                                continue;
                            }
                        }
                    }
                    pos = save;
                    size_t before = pos;
                    scan_skip_val(buf, len, &pos);
                    if (pos == before) pos++;
                }
            } else {
                scan_skip_val(buf, len, &pos);
            }
        } else if (klen == 8 && memcmp(kptr, "MediaBox", 8) == 0) {
            mb_pos = pos;
            size_t before = pos;
            scan_skip_val(buf, len, &pos);
            if (pos == before) pos++;
        } else if (klen == 6 && memcmp(kptr, "Rotate", 6) == 0) {
            rot_pos = pos;
            size_t before = pos;
            scan_skip_val(buf, len, &pos);
            if (pos == before) pos++;
        } else if (klen == 9 && memcmp(kptr, "Resources", 9) == 0) {
            res_pos = pos;
            size_t before = pos;
            scan_skip_val(buf, len, &pos);
            if (pos == before) pos++;
        } else {
            /* Fast inline skip for simple integers (/Count N) and indirect refs (/Parent N 0 R) */
            if (pos < len && (unsigned)(buf[pos] - '0') <= 9u) {
                size_t p2 = pos + 1u;
                while (p2 < len && (unsigned)(buf[p2] - '0') <= 9u) p2++;
                if (p2 + 4u <= len && memcmp(buf + p2, " 0 R", 4) == 0 &&
                    (p2 + 4u == len || (k_pdf_cls[buf[p2 + 4u]] & BP_CC_SEP))) {
                    pos = p2 + 4u;
                    continue;
                }
                if (p2 < len && (buf[p2] == '/' || buf[p2] == '>' || buf[p2] == ' ')) {
                    if (buf[p2] == ' ') {
                        size_t p3 = p2 + 1u;
                        while (p3 < len && buf[p3] == ' ') p3++;
                        if (p3 < len && (buf[p3] == '/' || buf[p3] == '>')) {
                            pos = p3;
                            continue;
                        }
                    } else {
                        pos = p2;
                        continue;
                    }
                }
            }
            size_t before = pos;
            scan_skip_val(buf, len, &pos);
            if (pos == before) pos++;
        }
    }

    if (kind == 0 && obj_num == ctx->doc->pages_root_obj_num && lk_len > 0) {
        kind = 1;
    }

    if (kind == 1) {
        bool has_mb = false;
        double mb[4] = {0, 0, 0, 0};
        if (mb_pos > 0 && mb_pos < len && buf[mb_pos] == '[') {
            size_t mp = mb_pos + 1;
            bool ok = true;
            for (int i = 0; i < 4; i++) {
                skip_ws_comments(buf, len, &mp);
                size_t before = mp;
                mb[i] = safe_parse_double(buf, len, &mp);
                if (mp == before) { ok = false; break; }
            }
            skip_ws_comments(buf, len, &mp);
            if (ok && mp < len && buf[mp] == ']') {
                has_mb = true;
            }
        }

        bool has_rot = false;
        int32_t rot = 0;
        if (rot_pos > 0 && rot_pos < len) {
            size_t rp = rot_pos;
            int64_t rn = 0, rg = 0;
            bool is_ref = false;
            if (parse_uint_token(buf, len, &rp, &rn)) {
                skip_ws_comments(buf, len, &rp);
                if (parse_uint_token(buf, len, &rp, &rg)) {
                    skip_ws_comments(buf, len, &rp);
                    if (rp < len && buf[rp] == 'R' && (rp + 1 >= len || is_pdf_sep(buf[rp + 1]))) {
                        is_ref = true;
                    }
                }
            }
            if (!is_ref) {
                rp = rot_pos;
                double rv = safe_parse_double(buf, len, &rp);
                if (rp > rot_pos) {
                    rot = (int32_t)rv;
                    has_rot = true;
                }
            }
        }

        bool has_res = false;
        int32_t res_obj = -1;
        if (res_pos > 0 && res_pos < len) {
            size_t sp2 = res_pos;
            int64_t ref_n = 0, ref_g = 0;
            bool is_ref = false;
            if (parse_uint_token(buf, len, &sp2, &ref_n)) {
                skip_ws_comments(buf, len, &sp2);
                if (parse_uint_token(buf, len, &sp2, &ref_g)) {
                    skip_ws_comments(buf, len, &sp2);
                    if (sp2 < len && buf[sp2] == 'R' && (sp2 + 1 >= len || is_pdf_sep(buf[sp2 + 1]))) {
                        is_ref = true;
                    }
                }
            }
            has_res = true;
            if (is_ref) res_obj = (int32_t)ref_n;
        }

        uint8_t attr = 0;
        if (has_mb)  attr |= PT_ATTR_MB;
        if (has_rot) attr |= PT_ATTR_ROT;
        if (has_res) attr |= PT_ATTR_RES;

        pt_store_pages_node(ctx, tid, w, obj_num, local_kids, lk_len, attr);

        if (has_mb) {
            if (w->mb_len == w->mb_cap) {
                w->mb_cap = w->mb_cap ? w->mb_cap * 2 : 64;
                w->mbs = (mb_rec *)realloc(w->mbs, (size_t)w->mb_cap * sizeof(mb_rec));
            }
            if (w->mbs) {
                w->mbs[w->mb_len].obj_num = obj_num;
                memcpy(w->mbs[w->mb_len].rect, mb, sizeof(mb));
                w->mb_len++;
            }
        }
        if (has_rot) {
            if (w->rot_len == w->rot_cap) {
                w->rot_cap = w->rot_cap ? w->rot_cap * 2 : 64;
                w->rots = (rot_rec *)realloc(w->rots, (size_t)w->rot_cap * sizeof(rot_rec));
            }
            if (w->rots) {
                w->rots[w->rot_len].obj_num = obj_num;
                w->rots[w->rot_len].rot = rot;
                w->rot_len++;
            }
        }
        if (has_res) {
            if (w->res_len == w->res_cap) {
                w->res_cap = w->res_cap ? w->res_cap * 2 : 64;
                w->ress = (res_rec *)realloc(w->ress, (size_t)w->res_cap * sizeof(res_rec));
            }
            if (w->ress) {
                w->ress[w->res_len].obj_num = obj_num;
                w->ress[w->res_len].res_obj = res_obj;
                w->res_len++;
            }
        }
    }

    if (lk_cap > 64) free(local_kids);
}

/* Fast path for the common /Type /Pages dictionary shape (key order and whitespace
 * free, no attributes, indirect-ref /Kids array, direct /Count, /Parent ref).
 * Returns true when the object was fully classified; false tells the caller to run
 * the fully general scan_page_or_pages_dict() on the same bytes. */
static bool scan_pages_dict_fast(pt_scan_ctx *ctx, int tid, pt_worker_out *w,
                                 int obj_num, const uint8_t *buf, size_t len, size_t pos) {
    while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
    if (pos + 2 > len || buf[pos] != '<' || buf[pos + 1] != '<') return false;
    pos += 2;

    int32_t kids_stack[64];
    int32_t *local_kids = kids_stack;
    int lk_len = 0, lk_cap = 64;
    int xref_cap = ctx->doc->xref_cap;
    bool saw_pages = false;

    for (;;) {
        while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
        if (pos + 1 < len && buf[pos] == '>' && buf[pos + 1] == '>') { pos += 2; break; }
        if (pos + 2 >= len || buf[pos] != '/') goto fallback;
        uint8_t c1 = buf[pos + 1];
        if (c1 == 'T') {
            if (pos + 6 > len || memcmp(buf + pos, "/Type", 5) != 0 ||
                !(k_pdf_cls[buf[pos + 5]] & BP_CC_SEP)) goto fallback;
            pos += 5;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos >= len || buf[pos] != '/') goto fallback;
            pos++;
            if (pos + 5 <= len && memcmp(buf + pos, "Pages", 5) == 0 &&
                (pos + 5 == len || (k_pdf_cls[buf[pos + 5]] & BP_CC_SEP))) {
                pos += 5;
                saw_pages = true;
            } else if (pos + 4 <= len && memcmp(buf + pos, "Page", 4) == 0 &&
                       (pos + 4 == len || (k_pdf_cls[buf[pos + 4]] & BP_CC_SEP))) {
                pt_mark_leaf(ctx, obj_num);
                if (lk_cap > 64) free(local_kids);
                return true;
            } else {
                goto fallback;
            }
        } else if (c1 == 'K') {
            if (pos + 6 > len || memcmp(buf + pos, "/Kids", 5) != 0 ||
                !(k_pdf_cls[buf[pos + 5]] & BP_CC_SEP)) goto fallback;
            pos += 5;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos >= len || buf[pos] != '[') goto fallback;
            pos++;
            for (;;) {
                if (pos >= len) goto fallback;
                uint8_t kc = buf[pos];
                if (k_pdf_cls[kc] & BP_CC_WS) { pos++; continue; }
                if (kc == ']') { pos++; break; }
                if ((unsigned)(kc - '0') > 9u) goto fallback;
                size_t q = pos;
                uint64_t rn = 0;
                do {
                    rn = rn * 10u + (uint64_t)(buf[q] - '0');
                    q++;
                } while (q < len && (unsigned)(buf[q] - '0') <= 9u);
                if (q - pos > 9u || q >= len) goto fallback;
                if (buf[q] == ' ' && q + 4 <= len && buf[q + 1] == '0' && buf[q + 2] == ' ' &&
                    buf[q + 3] == 'R' && (q + 4 == len || (k_pdf_cls[buf[q + 4]] & BP_CC_SEP))) {
                    q += 4;
                } else {
                    if (!(k_pdf_cls[buf[q]] & BP_CC_WS)) goto fallback;
                    while (q < len && (k_pdf_cls[buf[q]] & BP_CC_WS)) q++;
                    if (q + 2 > len || (unsigned)(buf[q] - '0') > 9u) goto fallback;
                    while (q < len && (unsigned)(buf[q] - '0') <= 9u) q++;
                    if (q >= len || !(k_pdf_cls[buf[q]] & BP_CC_WS)) goto fallback;
                    while (q < len && (k_pdf_cls[buf[q]] & BP_CC_WS)) q++;
                    if (q >= len || buf[q] != 'R') goto fallback;
                    q++;
                    if (q < len && !(k_pdf_cls[buf[q]] & BP_CC_SEP)) goto fallback;
                }
                pos = q;
                if (rn > 0 && rn < (uint64_t)xref_cap) {
                    if (!worker_push_kid(w, &local_kids, &lk_len, &lk_cap, (int32_t)rn)) goto fallback;
                }
            }
        } else if (c1 == 'C') {
            if (pos + 7 > len || memcmp(buf + pos, "/Count", 6) != 0 ||
                !(k_pdf_cls[buf[pos + 6]] & BP_CC_SEP)) goto fallback;
            pos += 6;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos >= len || (unsigned)(buf[pos] - '0') > 9u) goto fallback;
            while (pos < len && (unsigned)(buf[pos] - '0') <= 9u) pos++;
            if (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) {
                size_t q = pos;
                while (q < len && (k_pdf_cls[buf[q]] & BP_CC_WS)) q++;
                /* indirect reference ("N G R") value -> general parser */
                if (q < len && (unsigned)(buf[q] - '0') <= 9u) goto fallback;
            } else if (pos < len && !(k_pdf_cls[buf[pos]] & BP_CC_SEP)) {
                goto fallback;
            }
        } else if (c1 == 'P') {
            if (pos + 8 > len || memcmp(buf + pos, "/Parent", 7) != 0 ||
                !(k_pdf_cls[buf[pos + 7]] & BP_CC_SEP)) goto fallback;
            pos += 7;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos + 4 > len || (unsigned)(buf[pos] - '0') > 9u) goto fallback;
            while (pos < len && (unsigned)(buf[pos] - '0') <= 9u) pos++;
            if (pos >= len || !(k_pdf_cls[buf[pos]] & BP_CC_WS)) goto fallback;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos + 2 > len || (unsigned)(buf[pos] - '0') > 9u) goto fallback;
            while (pos < len && (unsigned)(buf[pos] - '0') <= 9u) pos++;
            if (pos >= len || !(k_pdf_cls[buf[pos]] & BP_CC_WS)) goto fallback;
            while (pos < len && (k_pdf_cls[buf[pos]] & BP_CC_WS)) pos++;
            if (pos >= len || buf[pos] != 'R') goto fallback;
            pos++;
            if (pos < len && !(k_pdf_cls[buf[pos]] & BP_CC_SEP)) goto fallback;
        } else {
            goto fallback;
        }
    }

    if (saw_pages || (obj_num == ctx->doc->pages_root_obj_num && lk_len > 0)) {
        pt_store_pages_node(ctx, tid, w, obj_num, local_kids, lk_len, 0);
    }
    if (lk_cap > 64) free(local_kids);
    return true;

fallback:
    if (lk_cap > 64) free(local_kids);
    return false;
}

typedef struct worker_arg {
    pt_scan_ctx *ctx;
    int tid;
} worker_arg;

typedef struct pt_cand {
    int onum;
    uint32_t idx;
    uint32_t start;
    uint32_t end;
} pt_cand;

typedef struct pt_worker_scratch {
    uint8_t *io_buf;
    size_t io_cap;
    uint8_t *dec_buf;
    size_t dec_cap;
    int *obj_nums;
    size_t obj_nums_cap;
    size_t *obj_offs;
    size_t obj_offs_cap;
    pt_cand *cands;
    size_t cands_cap;
    bp_zstream zs;
    bool zs_init;
} pt_worker_scratch;

static void pt_worker_scratch_free(pt_worker_scratch *sc) {
    if (sc->zs_init) bp_inflateEnd(&sc->zs);
    bp_vm_free(sc->io_buf, sc->io_cap);
    bp_vm_free(sc->dec_buf, sc->dec_cap);
    bp_vm_free(sc->obj_nums, sc->obj_nums_cap * sizeof(int));
    bp_vm_free(sc->obj_offs, sc->obj_offs_cap * sizeof(size_t));
    bp_vm_free(sc->cands, sc->cands_cap * sizeof(pt_cand));
}

static inline bool is_confirmed_flat_page(const uint8_t *p, const uint8_t *pos) {
    const uint8_t *s = p;
    const uint8_t *slash_page = pos - 3;
    while (s < slash_page && (k_pdf_cls[*s] & BP_CC_WS)) s++;
    if (s + 2 > slash_page || s[0] != '<' || s[1] != '<') return false;
    const uint8_t *dict_body = s + 2;

    const uint8_t *t = slash_page;
    while (t > dict_body && (k_pdf_cls[t[-1]] & BP_CC_WS)) t--;
    if (t < dict_body + 5 || memcmp(t - 5, "/Type", 5) != 0) return false;
    const uint8_t *before_type = t - 5;

    const uint8_t *bt = before_type;
    while (bt > dict_body && (k_pdf_cls[bt[-1]] & BP_CC_WS)) bt--;
    if (bt > dict_body) {
        if (bt[-1] == ']') {
            /* array value ended before /Type */
        } else if (bt[-1] == 'R' && bt - 1 > dict_body && (k_pdf_cls[bt[-2]] & BP_CC_WS)) {
            const uint8_t *d = bt - 2;
            while (d > dict_body && (k_pdf_cls[d[-1]] & BP_CC_WS)) d--;
            if (d == dict_body || !(k_pdf_cls[d[-1]] & BP_CC_DIG)) return false;
        } else {
            return false;
        }
    }

    {
        const uint8_t *q = dict_body;
#if defined(__ARM_NEON) || defined(__aarch64__)
        if (before_type - q >= 16) {
            const uint8x16_t u_hash = vdupq_n_u8('#');
            const uint8x16_t u_pct  = vdupq_n_u8('%');
            const uint8x16_t u_lp   = vdupq_n_u8('(');
            const uint8x16_t u_rp   = vdupq_n_u8(')');
            const uint8x16_t u_lt   = vdupq_n_u8('<');
            const uint8x16_t u_gt   = vdupq_n_u8('>');
            for (; q + 16 <= before_type; q += 16) {
                uint8x16_t v = vld1q_u8(q);
                uint8x16_t m = vceqq_u8(v, u_hash);
                m = vorrq_u8(m, vceqq_u8(v, u_pct));
                m = vorrq_u8(m, vceqq_u8(v, u_lp));
                m = vorrq_u8(m, vceqq_u8(v, u_rp));
                m = vorrq_u8(m, vceqq_u8(v, u_lt));
                m = vorrq_u8(m, vceqq_u8(v, u_gt));
                if (vmaxvq_u8(m)) return false;
            }
        }
#endif
        for (; q < before_type; q++) {
            if (k_pdf_cls[*q] & BP_CC_UNSAFE) return false;
        }
    }
    return true;
}

#if defined(__ARM_NEON) || defined(__aarch64__)
static inline int slice_hits(const uint8_t *p, const uint8_t *cur, const uint8_t *end,
                             uint64_t lo_m, uint64_t hi_m) {
    while (lo_m || hi_m) {
        int b;
        if (lo_m) { b = __builtin_ctzll(lo_m) >> 3; lo_m &= lo_m - 1; }
        else { b = 8 + (__builtin_ctzll(hi_m) >> 3); hi_m &= hi_m - 1; }
        const uint8_t *q0 = cur + b;
        if (*q0 == '#') return 2;
        const uint8_t *pos = q0 + 3;
        if (pos + 2 >= end) return is_confirmed_flat_page(p, pos) ? 1 : 2;
        if (k_pdf_cls[pos[2]] & BP_CC_SEP) return is_confirmed_flat_page(p, pos) ? 1 : 2;
        if (pos[2] == 's' && (pos + 3 >= end || (k_pdf_cls[pos[3]] & BP_CC_SEP))) return 2;
    }
    return 0;
}
#endif

/* Returns 0=not page/pages, 1=confirmed top-level /Type /Page leaf, 2=general candidate */
static inline int slice_maybe_page_ex(const uint8_t *p, size_t n) {
    if (n < 5) return 0;
    const uint8_t *end = p + n;
    /* Fast path for canonical dicts starting with << /Type /... */
    {
        const uint8_t *s = p;
        while (s < end && (k_pdf_cls[*s] & BP_CC_WS)) s++;
        if (s >= end) return 0;
        if (s[0] != '%') {
            if (s + 1 >= end || s[0] != '<' || s[1] != '<') return 0;
            const uint8_t *q = s + 2;
            while (q < end && (k_pdf_cls[*q] & BP_CC_WS)) q++;
            if (q + 6 <= end && memcmp(q, "/Type", 5) == 0 && (k_pdf_cls[q[5]] & BP_CC_SEP)) {
                q += 5;
                while (q < end && (k_pdf_cls[*q] & BP_CC_WS)) q++;
                if (q < end && q[0] == '/') {
                    const uint8_t *vs = q + 1;
                    const uint8_t *vp = vs;
                    bool has_hex = false;
                    while (vp < end && !(k_pdf_cls[*vp] & BP_CC_SEP)) {
                        if (*vp == '#') has_hex = true;
                        vp++;
                    }
                    if (!has_hex) {
                        size_t vlen = (size_t)(vp - vs);
                        if (vlen == 4 && memcmp(vs, "Page", 4) == 0) return 1;
                        if (vlen == 5 && memcmp(vs, "Pages", 5) == 0) return 2;
                        return 0;
                    }
                    return 2;
                }
            }
        }
    }
    const uint8_t *cur = p;
#if defined(__ARM_NEON) || defined(__aarch64__)
    {
        const uint8x16_t v_hash = vdupq_n_u8('#');
        const uint8x16_t v_sl = vdupq_n_u8('/');
        const uint8x16_t v_P = vdupq_n_u8('P');
        const uint8x16_t v_a = vdupq_n_u8('a');
        const uint8x16_t v_g = vdupq_n_u8('g');
        while (cur + 19 <= end) {
            uint8x16_t v0 = vld1q_u8(cur);
            uint8x16_t v1 = vld1q_u8(cur + 1);
            uint8x16_t v2 = vld1q_u8(cur + 2);
            uint8x16_t v3 = vld1q_u8(cur + 3);
            uint8x16_t m = vorrq_u8(vceqq_u8(v0, v_hash),
                            vandq_u8(vandq_u8(vceqq_u8(v0, v_sl), vceqq_u8(v1, v_P)),
                                     vandq_u8(vceqq_u8(v2, v_a), vceqq_u8(v3, v_g))));
            uint64x2_t m64 = vreinterpretq_u64_u8(m);
            uint64_t lo_m = vgetq_lane_u64(m64, 0);
            uint64_t hi_m = vgetq_lane_u64(m64, 1);
            if (lo_m | hi_m) {
                int hitr = slice_hits(p, cur, end, lo_m, hi_m);
                if (hitr) return hitr;
            }
            cur += 16;
        }
        if (n >= 19) {
            const uint8_t *base = end - 19;
            uint8x16_t v0 = vld1q_u8(base);
            uint8x16_t v1 = vld1q_u8(base + 1);
            uint8x16_t v2 = vld1q_u8(base + 2);
            uint8x16_t v3 = vld1q_u8(base + 3);
            uint8x16_t m = vorrq_u8(vceqq_u8(v0, v_hash),
                            vandq_u8(vandq_u8(vceqq_u8(v0, v_sl), vceqq_u8(v1, v_P)),
                                     vandq_u8(vceqq_u8(v2, v_a), vceqq_u8(v3, v_g))));
            uint64x2_t m64 = vreinterpretq_u64_u8(m);
            uint64_t lo_m = vgetq_lane_u64(m64, 0);
            uint64_t hi_m = vgetq_lane_u64(m64, 1);
            if (lo_m | hi_m) {
                int hitr = slice_hits(p, base, end, lo_m, hi_m);
                if (hitr) return hitr;
            }
            for (const uint8_t *q = cur < end - 3 ? end - 3 : cur; q < end; q++) {
                if (*q == '#') return 2;
            }
            return 0;
        }
    }
#else
    const uint64_t maskG = 0x6767676767676767ULL; /* 'g' */
    const uint64_t maskH = 0x2323232323232323ULL; /* '#' */
    const uint64_t lo = 0x0101010101010101ULL;
    const uint64_t hi = 0x8080808080808080ULL;
    while (cur + 8 <= end) {
        uint64_t w;
        memcpy(&w, cur, 8);
        uint64_t xG = w ^ maskG;
        uint64_t xH = w ^ maskH;
        uint64_t hit = (((xG - lo) & ~xG) | ((xH - lo) & ~xH)) & hi;
        if (hit) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ && (defined(__GNUC__) || defined(__clang__))
            do {
                int b = __builtin_ctzll(hit) >> 3;
                hit &= hit - 1;
                const uint8_t *pos = cur + b;
                if (*pos == '#') return 2;
                if (pos >= p + 3 && pos[-3] == '/' && pos[-2] == 'P' && pos[-1] == 'a' &&
                    pos + 1 < end && pos[1] == 'e') {
                    if (pos + 2 == end || (k_pdf_cls[pos[2]] & BP_CC_SEP)) {
                        return is_confirmed_flat_page(p, pos) ? 1 : 2;
                    }
                    if (pos[2] == 's' && (pos + 3 == end || (k_pdf_cls[pos[3]] & BP_CC_SEP))) {
                        return 2;
                    }
                }
            } while (hit);
#else
            for (int b = 0; b < 8; b++) {
                const uint8_t *pos = cur + b;
                if (*pos == '#') return 2;
                if (pos >= p + 3 && pos[-3] == '/' && pos[-2] == 'P' && pos[-1] == 'a' &&
                    pos + 1 < end && pos[1] == 'e') {
                    if (pos + 2 == end || (k_pdf_cls[pos[2]] & BP_CC_SEP)) {
                        return is_confirmed_flat_page(p, pos) ? 1 : 2;
                    }
                    if (pos[2] == 's' && (pos + 3 == end || (k_pdf_cls[pos[3]] & BP_CC_SEP))) {
                        return 2;
                    }
                }
            }
#endif
        }
        cur += 8;
    }
#endif
    while (cur < end) {
        if (*cur == '#') return 2;
        if (cur >= p + 3 && cur[-3] == '/' && cur[-2] == 'P' && cur[-1] == 'a' &&
            cur + 1 < end && cur[1] == 'e') {
            if (cur + 2 == end || (k_pdf_cls[cur[2]] & BP_CC_SEP)) {
                return is_confirmed_flat_page(p, cur) ? 1 : 2;
            }
            if (cur[2] == 's' && (cur + 3 == end || (k_pdf_cls[cur[3]] & BP_CC_SEP))) {
                return 2;
            }
        }
        cur++;
    }
    return 0;
}

static inline bool slice_maybe_page(const uint8_t *p, size_t n) {
    return slice_maybe_page_ex(p, n) != 0;
}

/* Spec-exact SIMD pre-filter over an entire ObjStm body: returns false only if
 * neither "/Page" (which also prefixes "/Pages") nor '#' (hex-escaped name) appears anywhere. */
static bool objstm_body_has_page_or_hash(const uint8_t *p, size_t n) {
    if (n < 5) return false;
    const uint8_t *cur = p;
    const uint8_t *end = p + n;
#if defined(__AVX2__)
    const __m256i vg = _mm256_set1_epi8('g');
    const __m256i vh = _mm256_set1_epi8('#');
    while (cur + 32 <= end) {
        __m256i v = _mm256_loadu_si256((const __m256i *)cur);
        uint32_t m = (uint32_t)_mm256_movemask_epi8(
            _mm256_or_si256(_mm256_cmpeq_epi8(v, vg), _mm256_cmpeq_epi8(v, vh)));
        while (m) {
            unsigned b = (unsigned)__builtin_ctz(m);
            m &= m - 1u;
            const uint8_t *pos = cur + b;
            if (*pos == '#') return true;
            if (pos >= p + 3 && pos[-3] == '/' && pos[-2] == 'P' && pos[-1] == 'a' &&
                pos + 1 < end && pos[1] == 'e') {
                return true;
            }
        }
        cur += 32;
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t vg = vdupq_n_u8((uint8_t)'g');
    const uint8x16_t vh = vdupq_n_u8((uint8_t)'#');
    while (cur + 16 <= end) {
        uint8x16_t v = vld1q_u8(cur);
        uint8x16_t eq = vorrq_u8(vceqq_u8(v, vg), vceqq_u8(v, vh));
        if (vmaxvq_u8(eq) != 0u) {
            for (int b = 0; b < 16; b++) {
                const uint8_t *pos = cur + b;
                if (*pos == '#') return true;
                if (*pos == 'g' && pos >= p + 3 && pos[-3] == '/' && pos[-2] == 'P' && pos[-1] == 'a' &&
                    pos + 1 < end && pos[1] == 'e') {
                    return true;
                }
            }
        }
        cur += 16;
    }
#endif
    const uint64_t maskG = 0x6767676767676767ULL;
    const uint64_t maskH = 0x2323232323232323ULL;
    const uint64_t lo = 0x0101010101010101ULL;
    const uint64_t hi = 0x8080808080808080ULL;
    while (cur + 8 <= end) {
        uint64_t w;
        memcpy(&w, cur, 8);
        uint64_t xG = w ^ maskG;
        uint64_t xH = w ^ maskH;
        uint64_t hit = (((xG - lo) & ~xG) | ((xH - lo) & ~xH)) & hi;
        if (hit) {
            for (int b = 0; b < 8; b++) {
                const uint8_t *pos = cur + b;
                if (*pos == '#') return true;
                if (*pos == 'g' && pos >= p + 3 && pos[-3] == '/' && pos[-2] == 'P' && pos[-1] == 'a' &&
                    pos + 1 < end && pos[1] == 'e') {
                    return true;
                }
            }
        }
        cur += 8;
    }
    while (cur < end) {
        if (*cur == '#') return true;
        if (*cur == 'g' && cur >= p + 3 && cur[-3] == '/' && cur[-2] == 'P' && cur[-1] == 'a' &&
            cur + 1 < end && cur[1] == 'e') {
            return true;
        }
        cur++;
    }
    return false;
}

static bool parse_direct_uint_not_ref(const uint8_t *buf, size_t len, size_t *pos, int64_t *out) {
    size_t save = *pos;
    int64_t v = 0, g = 0;
    if (!parse_uint_token(buf, len, pos, &v)) {
        *pos = save;
        return false;
    }
    size_t after_v = *pos;
    skip_ws_comments(buf, len, pos);
    if (parse_uint_token(buf, len, pos, &g)) {
        skip_ws_comments(buf, len, pos);
        if (*pos < len && buf[*pos] == 'R' && (*pos + 1 >= len || is_pdf_sep(buf[*pos + 1]))) {
            *pos = save;
            return false; /* indirect reference */
        }
    }
    *pos = after_v;
    *out = v;
    return true;
}

static bool worker_scan_objstm_pread(pt_scan_ctx *ctx, int tid, pt_worker_out *w,
                                     pt_worker_scratch *sc, int stm_num) {
    bp_doc *doc = ctx->doc;
    if (doc->fd < 0 || stm_num <= 0 || stm_num >= doc->xref_cap) return false;
    bp_xref_entry se = bp_xref_get(doc, stm_num);
    if (BP_XREF_TYPE(se) != 1) return false;

    size_t file_off = (size_t)BP_XREF_HIGH(se);
    if (file_off >= doc->data_len) return false;

    size_t target_init = 65536u;
    size_t init_read = doc->data_len - file_off;
    if (init_read > target_init) init_read = target_init;
    if (sc->io_cap < target_init) {
        size_t nc = target_init;
        uint8_t *nb = (uint8_t *)bp_vm_realloc(sc->io_buf, sc->io_cap, nc);
        if (!nb) return false;
        sc->io_buf = nb;
        sc->io_cap = nc;
    }
    if (!pread_all(doc->fd, sc->io_buf, init_read, file_off)) return false;

    const uint8_t *hdr = sc->io_buf;
    size_t pos = 0;
    skip_ws_comments(hdr, init_read, &pos);
    int64_t onum_h = 0, ogen_h = 0;
    if (!parse_uint_token(hdr, init_read, &pos, &onum_h)) return false;
    skip_ws_comments(hdr, init_read, &pos);
    if (!parse_uint_token(hdr, init_read, &pos, &ogen_h)) return false;
    skip_ws_comments(hdr, init_read, &pos);
    if (pos + 3 > init_read || memcmp(hdr + pos, "obj", 3) != 0) return false;
    if (pos + 3 < init_read && !is_pdf_sep(hdr[pos + 3])) return false;
    pos += 3;

    skip_ws_comments(hdr, init_read, &pos);
    if (pos + 1 >= init_read || hdr[pos] != '<' || hdr[pos + 1] != '<') return false;
    pos += 2;

    int64_t n_objs = -1, first_off = -1, slen = -1;
    bool has_filter = false, is_flate = false, has_dp = false, dict_closed = false;
    char key[64], val_name[64];

    for (;;) {
        skip_ws_comments(hdr, init_read, &pos);
        if (pos + 1 < init_read && hdr[pos] == '>' && hdr[pos + 1] == '>') {
            pos += 2;
            dict_closed = true;
            break;
        }
        if (pos >= init_read) return false;
        if (hdr[pos] != '/') return false;

        scan_read_name(hdr, init_read, &pos, key, sizeof(key));
        skip_ws_comments(hdr, init_read, &pos);

        if (strcmp(key, "N") == 0) {
            if (!parse_direct_uint_not_ref(hdr, init_read, &pos, &n_objs)) return false;
        } else if (strcmp(key, "First") == 0) {
            if (!parse_direct_uint_not_ref(hdr, init_read, &pos, &first_off)) return false;
        } else if (strcmp(key, "Length") == 0) {
            if (!parse_direct_uint_not_ref(hdr, init_read, &pos, &slen)) return false;
        } else if (strcmp(key, "Filter") == 0) {
            has_filter = true;
            if (pos >= init_read || hdr[pos] != '/') return false;
            scan_read_name(hdr, init_read, &pos, val_name, sizeof(val_name));
            if (strcmp(val_name, "FlateDecode") == 0 || strcmp(val_name, "Fl") == 0) {
                is_flate = true;
            } else {
                return false;
            }
        } else if (strcmp(key, "DecodeParms") == 0 || strcmp(key, "DP") == 0) {
            has_dp = true;
            return false;
        } else {
            size_t before = pos;
            scan_skip_val(hdr, init_read, &pos);
            if (pos >= init_read || pos == before) return false;
        }
    }

    if (!dict_closed || n_objs <= 0 || first_off < 0 || slen < 0 || has_dp) return false;
    if (has_filter && !is_flate) return false;

    skip_ws_comments(hdr, init_read, &pos);
    if (pos + 6 > init_read || memcmp(hdr + pos, "stream", 6) != 0) return false;
    size_t eol = pos + 6;
    while (eol < init_read && (hdr[eol] == ' ' || hdr[eol] == '\t')) eol++;
    if (eol + 1 < init_read && hdr[eol] == '\r' && hdr[eol + 1] == '\n') {
        eol += 2;
    } else if (eol < init_read && (hdr[eol] == '\n' || hdr[eol] == '\r')) {
        eol += 1;
    } else {
        return false;
    }

    size_t data_off = file_off + eol;
    if (data_off > doc->data_len || (size_t)slen > doc->data_len - data_off) return false;

    size_t need_io = (size_t)slen;
    size_t avail = (init_read > eol) ? (init_read - eol) : 0;
    if (avail > need_io) avail = need_io;
    size_t total_need = eol + need_io;
    if (total_need > sc->io_cap) {
        size_t nc = sc->io_cap;
        while (nc < total_need) nc *= 2;
        uint8_t *nb = (uint8_t *)bp_vm_realloc(sc->io_buf, sc->io_cap, nc);
        if (!nb) return false;
        sc->io_buf = nb;
        sc->io_cap = nc;
    }
    if (avail < need_io) {
        if (!pread_all(doc->fd, sc->io_buf + eol + avail, need_io - avail, data_off + avail)) {
            return false;
        }
    }

    const uint8_t *stm_bytes = sc->io_buf + eol;
    const uint8_t *dec_buf = NULL;
    size_t dec_len = 0;

    if (!has_filter) {
        dec_buf = stm_bytes;
        dec_len = need_io;
    } else {
        if (sc->dec_cap < 262144u) {
            size_t nc = 262144u;
            uint8_t *nd = (uint8_t *)bp_vm_realloc(sc->dec_buf, sc->dec_cap, nc);
            if (!nd) return false;
            sc->dec_buf = nd;
            sc->dec_cap = nc;
        }
        size_t out_pos = 0;
        bool ok = false;

        /* Fast pure-u8 RFC 1951 inflate (~2.5x faster than libz for standard ObjStm streams);
         * cleanly falls back to streaming libz if output exceeds sc->dec_cap or stream is non-standard. */
        if (bp_fast_zlib_inflate_into(stm_bytes, need_io, sc->dec_buf, sc->dec_cap, &out_pos) == 0) {
            ok = true;
        }

        if (!ok) {
            if (!sc->zs_init) {
                if (bp_inflateInit(&sc->zs) != Z_OK) return false;
                sc->zs_init = true;
            } else {
                if (bp_inflateReset(&sc->zs) != Z_OK) return false;
            }
            sc->zs.next_in = (Bytef *)(uintptr_t)stm_bytes;
            sc->zs.avail_in = (uInt)need_io;
            out_pos = 0;
            for (;;) {
                if (out_pos == sc->dec_cap) {
                    size_t nc = sc->dec_cap * 2;
                    uint8_t *nd = (uint8_t *)bp_vm_realloc(sc->dec_buf, sc->dec_cap, nc);
                    if (!nd) break;
                    sc->dec_buf = nd;
                    sc->dec_cap = nc;
                }
                sc->zs.next_out = (Bytef *)(sc->dec_buf + out_pos);
                sc->zs.avail_out = (uInt)(sc->dec_cap - out_pos);
                int iret = bp_inflate(&sc->zs, Z_NO_FLUSH);
                out_pos = sc->dec_cap - (size_t)sc->zs.avail_out;
                if (iret == Z_STREAM_END) { ok = true; break; }
                if (iret == Z_OK || iret == Z_BUF_ERROR) {
                    if (sc->zs.avail_out == 0) continue;
                    ok = (out_pos > 0);
                    break;
                }
                if (iret == Z_DATA_ERROR && out_pos == 0) {
                    return false; /* fallback handles raw deflate */
                }
                ok = (out_pos > 0);
                break;
            }
        }
        if (!ok) return false;
        dec_buf = sc->dec_buf;
        dec_len = out_pos;
    }

    if ((size_t)first_off > dec_len) return false;

    /* Spec-exact early skip: if this ObjStm does not hold pages_root and its body contains
     * neither "/Page" (including "/Pages") nor '#', it cannot contain any Page/Pages object. */
    if (stm_num != ctx->root_stm_num &&
        !objstm_body_has_page_or_hash(dec_buf + first_off, dec_len - (size_t)first_off)) {
        return true;
    }

    if ((size_t)n_objs > sc->cands_cap) {
        size_t nc = (size_t)n_objs < 2048 ? 2048 : (size_t)n_objs;
        pt_cand *nc_buf = (pt_cand *)bp_vm_realloc(sc->cands, sc->cands_cap * sizeof(pt_cand), nc * sizeof(pt_cand));
        if (!nc_buf) return false;
        sc->cands = nc_buf;
        sc->cands_cap = nc;
    }

    size_t hpos = 0;
    size_t hdr_limit = (size_t)first_off;
    int n_cands = 0;
    int pages_root = doc->pages_root_obj_num;
    int xref_cap = doc->xref_cap;

    /* Single streaming pass over the ObjStm header: pair i+1's offset gives object i's end,
     * so the pair arrays are never materialised. If offsets are not monotonic (or a header
     * token is malformed) we bail out and the caller's generic path handles this stream. */
    bool have_cur = false;
    int cur_onum = 0;
    size_t cur_off = 0;
    for (int i = 0; i <= (int)n_objs; i++) {
        int next_onum = 0;
        size_t next_off = 0;
        bool have_next = false;
        if (i < (int)n_objs) {
            while (hpos < hdr_limit && dec_buf[hpos] == ' ') hpos++;
            bool got = false;
            if (hpos < hdr_limit && (unsigned)(dec_buf[hpos] - '0') <= 9u) {
                uint64_t onum = (uint64_t)(dec_buf[hpos++] - '0');
                while (hpos < hdr_limit && (unsigned)(dec_buf[hpos] - '0') <= 9u) {
                    onum = onum * 10u + (uint64_t)(dec_buf[hpos++] - '0');
                }
                while (hpos < hdr_limit && dec_buf[hpos] == ' ') hpos++;
                if (hpos < hdr_limit && (unsigned)(dec_buf[hpos] - '0') <= 9u) {
                    uint64_t ooff = (uint64_t)(dec_buf[hpos++] - '0');
                    while (hpos < hdr_limit && (unsigned)(dec_buf[hpos] - '0') <= 9u) {
                        ooff = ooff * 10u + (uint64_t)(dec_buf[hpos++] - '0');
                    }
                    next_onum = (int)onum;
                    next_off = (size_t)ooff;
                    got = true;
                }
            }
            if (!got) {
                skip_ws_comments(dec_buf, hdr_limit, &hpos);
                int64_t onum = 0, ooff = 0;
                if (!parse_uint_token(dec_buf, hdr_limit, &hpos, &onum)) return false;
                skip_ws_comments(dec_buf, hdr_limit, &hpos);
                if (!parse_uint_token(dec_buf, hdr_limit, &hpos, &ooff)) return false;
                next_onum = (int)onum;
                next_off = (size_t)ooff;
            }
            have_next = true;
        }
        if (have_cur) {
            if (have_next && next_off < cur_off) return false; /* non-monotonic: generic path */
            int onum = cur_onum;
            size_t start = (size_t)first_off + cur_off;
            size_t end = have_next ? ((size_t)first_off + next_off) : dec_len;
            if (end > dec_len) end = dec_len;
            if (onum > 0 && onum < xref_cap && start < end) {
                if (onum != pages_root) {
                    int kind_hint = slice_maybe_page_ex(dec_buf + start, end - start);
                    if (kind_hint != 0) {
                        sc->cands[n_cands++] = (pt_cand){onum, (uint32_t)(i - 1), (uint32_t)start,
                                                         (kind_hint == 1) ? 0u : (uint32_t)end};
                    }
                } else {
                    sc->cands[n_cands++] = (pt_cand){onum, (uint32_t)(i - 1), (uint32_t)start, (uint32_t)end};
                }
            }
        }
        cur_onum = next_onum;
        cur_off = next_off;
        have_cur = have_next;
    }

    uint32_t expect_xref32_hi = 0u;
    const uint32_t *xref32 = doc->xref32;
    if (xref32) {
        int ns = doc->xref32_n_stms;
        for (int s = 1; s <= ns; s++) {
            if (doc->xref32_stms[s] == stm_num) {
                expect_xref32_hi = 0x80000000u | ((uint32_t)s << 14);
                break;
            }
        }
    }

    int pend_byte = -1;
    uint8_t pend_mask = 0;
    for (int k = 0; k < n_cands; k++) {
#if defined(__GNUC__) || defined(__clang__)
        if (k + 32 < n_cands) {
            int p_onum = sc->cands[k + 32].onum;
            if (xref32) __builtin_prefetch(&xref32[p_onum], 0, 1);
            else __builtin_prefetch(&doc->xref[p_onum], 0, 1);
            if (sc->cands[k + 32].end != 0) __builtin_prefetch(&ctx->nodes[p_onum], 1, 1);
        }
#endif
        pt_cand c = sc->cands[k];
        if (expect_xref32_hi && c.idx < 0x4000u) {
            if (xref32[c.onum] != (expect_xref32_hi | c.idx)) continue;
        } else {
            bp_xref_entry xe = bp_xref_get(doc, c.onum);
            if (BP_XREF_TYPE(xe) != 2 || (int)BP_XREF_HIGH(xe) != stm_num || BP_XREF_LOW(xe) != c.idx) {
                continue;
            }
        }
        if (c.end == 0) {
            int bi = c.onum >> 3;
            uint8_t bm = (uint8_t)(1u << (c.onum & 7));
            if (bi == pend_byte) {
                pend_mask |= bm;
            } else {
                if (pend_byte >= 0) {
                    __atomic_fetch_or(&ctx->leaf_bits[pend_byte], pend_mask, __ATOMIC_RELAXED);
                }
                pend_byte = bi;
                pend_mask = bm;
            }
        } else if (!scan_pages_dict_fast(ctx, tid, w, c.onum, dec_buf, c.end, c.start)) {
            scan_page_or_pages_dict(ctx, tid, w, c.onum, dec_buf, c.end, c.start);
        }
    }
    if (pend_byte >= 0) {
        __atomic_fetch_or(&ctx->leaf_bits[pend_byte], pend_mask, __ATOMIC_RELAXED);
    }
    return true;
}

static void *pt_scan_worker(void *arg) {
    worker_arg *wa = (worker_arg *)arg;
    pt_scan_ctx *ctx = wa->ctx;
    int tid = wa->tid;
    pt_worker_out *w = &ctx->workers[tid];
    bp_doc *doc = ctx->doc;
    pt_worker_scratch sc;
    memset(&sc, 0, sizeof(sc));

    /* Grab and scan ObjStm objects (type-1 nodes are resolved lazily during DFS) */
    for (;;) {
        int idx = atomic_fetch_add(&ctx->next_stm, 1);
        if (idx >= ctx->n_stm) break;
        int stm_num = ctx->stm_list[idx];

        if (worker_scan_objstm_pread(ctx, tid, w, &sc, stm_num)) {
            continue;
        }

        bp_objstm_slot slot;
        if (!decode_objstm(doc, stm_num, 0, &slot)) continue;

        for (int i = 0; i < slot.n_objs; i++) {
            int onum = slot.obj_nums[i];
            if (onum <= 0 || onum >= doc->xref_cap) continue;
            /* Ensure this ObjStm is still the authoritative XRef entry for onum */
            bp_xref_entry xe = bp_xref_get(doc, onum);
            if (BP_XREF_TYPE(xe) != 2 || (int)BP_XREF_HIGH(xe) != stm_num || BP_XREF_LOW(xe) != (uint32_t)i) {
                continue;
            }
            size_t start = slot.first_off + slot.obj_offs[i];
            if (start < slot.buf_len) {
                if (onum != doc->pages_root_obj_num &&
                    !slice_maybe_page(slot.buf + start, slot.buf_len - start)) {
                    continue;
                }
                scan_page_or_pages_dict(ctx, tid, w, onum, slot.buf, slot.buf_len, start);
            }
        }
        free_objstm_slot(&slot);
    }

    pt_worker_scratch_free(&sc);
    return NULL;
}

static int cmp_mb_rec(const void *a, const void *b) {
    int32_t oa = ((const mb_rec *)a)->obj_num;
    int32_t ob = ((const mb_rec *)b)->obj_num;
    return (oa > ob) - (oa < ob);
}

static int cmp_rot_rec(const void *a, const void *b) {
    int32_t oa = ((const rot_rec *)a)->obj_num;
    int32_t ob = ((const rot_rec *)b)->obj_num;
    return (oa > ob) - (oa < ob);
}

static int cmp_res_rec(const void *a, const void *b) {
    int32_t oa = ((const res_rec *)a)->obj_num;
    int32_t ob = ((const res_rec *)b)->obj_num;
    return (oa > ob) - (oa < ob);
}

static const mb_rec *find_mb_rec(const mb_rec *arr, int n, int32_t obj_num) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (arr[mid].obj_num == obj_num) return &arr[mid];
        if (arr[mid].obj_num < obj_num) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static const rot_rec *find_rot_rec(const rot_rec *arr, int n, int32_t obj_num) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (arr[mid].obj_num == obj_num) return &arr[mid];
        if (arr[mid].obj_num < obj_num) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

static const res_rec *find_res_rec(const res_rec *arr, int n, int32_t obj_num) {
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (arr[mid].obj_num == obj_num) return &arr[mid];
        if (arr[mid].obj_num < obj_num) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}

typedef struct dfs_frame {
    int32_t node_obj;
    int32_t kid_idx;
    uint8_t pushed_flags;
} dfs_frame;

typedef struct res_stack_entry {
    int res_obj;
    int node_obj;
} res_stack_entry;

static void record_mb_override(bp_page_tree_index *idx, int *cap, int page_idx, const double r[4]) {
    if (idx->mb_count > 0 && idx->mb_pages[idx->mb_count - 1] == page_idx) {
        memcpy(idx->mb_rects[idx->mb_count - 1], r, 4 * sizeof(double));
        return;
    }
    if (idx->mb_count == *cap) {
        *cap = (*cap) ? (*cap) * 2 : 64;
        idx->mb_pages = (int *)realloc(idx->mb_pages, (size_t)(*cap) * sizeof(int));
        idx->mb_rects = (double (*)[4])realloc(idx->mb_rects, (size_t)(*cap) * sizeof(*idx->mb_rects));
    }
    idx->mb_pages[idx->mb_count] = page_idx;
    memcpy(idx->mb_rects[idx->mb_count], r, 4 * sizeof(double));
    idx->mb_count++;
}

static void record_rot_override(bp_page_tree_index *idx, int *cap, int page_idx, int rot) {
    if (idx->rot_count > 0 && idx->rot_pages[idx->rot_count - 1] == page_idx) {
        idx->rot_vals[idx->rot_count - 1] = rot;
        return;
    }
    if (idx->rot_count == *cap) {
        *cap = (*cap) ? (*cap) * 2 : 64;
        idx->rot_pages = (int *)realloc(idx->rot_pages, (size_t)(*cap) * sizeof(int));
        idx->rot_vals = (int *)realloc(idx->rot_vals, (size_t)(*cap) * sizeof(int));
    }
    idx->rot_pages[idx->rot_count] = page_idx;
    idx->rot_vals[idx->rot_count] = rot;
    idx->rot_count++;
}

static void record_res_override(bp_page_tree_index *idx, int *cap, int page_idx, int res_obj, int node_obj) {
    if (idx->res_count > 0 && idx->res_pages[idx->res_count - 1] == page_idx) {
        idx->res_objs[idx->res_count - 1] = res_obj;
        idx->res_node_objs[idx->res_count - 1] = node_obj;
        return;
    }
    if (idx->res_count == *cap) {
        *cap = (*cap) ? (*cap) * 2 : 64;
        idx->res_pages = (int *)realloc(idx->res_pages, (size_t)(*cap) * sizeof(int));
        idx->res_objs = (int *)realloc(idx->res_objs, (size_t)(*cap) * sizeof(int));
        idx->res_node_objs = (int *)realloc(idx->res_node_objs, (size_t)(*cap) * sizeof(int));
    }
    idx->res_pages[idx->res_count] = page_idx;
    idx->res_objs[idx->res_count] = res_obj;
    idx->res_node_objs[idx->res_count] = node_obj;
    idx->res_count++;
}

static int upper_bound_le(const int *arr, int n, int key) {
    int lo = 0, hi = n - 1, ans = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (arr[mid] <= key) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

typedef struct od_node_info {
    uint8_t kind;
    bool has_mb;
    double mb[4];
    bool has_rot;
    int32_t rot;
    bool has_res;
    int32_t res_obj;
} od_node_info;

static bool resolve_unscanned_tree_node(bp_doc *doc, pt_scan_ctx *ctx, int node, od_node_info *info) {
    memset(info, 0, sizeof(*info));
    if (node <= 0 || node >= doc->xref_cap) return false;
    if (pt_node_od_checked(ctx->nodes[node])) return false;
    ctx->nodes[node] |= (1ULL << 56);

    bp_arena tmp;
    bp_arena_init(&tmp, 4096);
    bp_val *nd = NULL;

    bp_xref_entry e = bp_xref_get(doc, node);
    if (BP_XREF_TYPE(e) == 1 && doc->fd >= 0) {
        size_t off = (size_t)BP_XREF_HIGH(e);
        if (off < doc->data_len) {
            uint8_t sbuf[4096];
            size_t want = doc->data_len - off;
            if (want > sizeof(sbuf)) want = sizeof(sbuf);
            if (pread_all(doc->fd, sbuf, want, off)) {
                size_t pos = 0;
                skip_ws_comments(sbuf, want, &pos);
                int64_t hn = 0, hg = 0;
                if (parse_uint_token(sbuf, want, &pos, &hn)) {
                    skip_ws_comments(sbuf, want, &pos);
                    if (parse_uint_token(sbuf, want, &pos, &hg)) {
                        skip_ws_comments(sbuf, want, &pos);
                        if (pos + 3 <= want && memcmp(sbuf + pos, "obj", 3) == 0 &&
                            (pos + 3 == want || is_pdf_sep(sbuf[pos + 3]))) {
                            pos += 3;
                            bp_val *parsed = bp_parse_obj_at(doc, &tmp, sbuf, want, &pos);
                            if (parsed && parsed->type == BP_VAL_DICT && (want < sizeof(sbuf) || pos < want)) {
                                nd = parsed;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!nd) {
        nd = bp_load_obj(doc, &tmp, node);
    }
    if (!nd || nd->type != BP_VAL_DICT) {
        bp_arena_free(&tmp);
        return false;
    }

    bp_val *tv = bp_dict_get(nd, "Type");
    if (bp_val_is_name(tv, "Page")) {
        pt_mark_leaf(ctx, node);
        ctx->nodes[node] = pt_make_leaf_page(true);
        info->kind = 2;
        bp_arena_free(&tmp);
        return true;
    }

    bp_val *kv = bp_dict_get_resolved(doc, &tmp, nd, "Kids");
    if (!bp_val_is_name(tv, "Pages") && (!kv || kv->type != BP_VAL_ARRAY)) {
        bp_arena_free(&tmp);
        return false;
    }

    info->kind = 1;
    uint8_t attr = 0;

    if (bp_read_rect(doc, &tmp, bp_dict_get(nd, "MediaBox"), info->mb)) {
        info->has_mb = true;
        attr |= PT_ATTR_MB;
    }
    bp_val *rv = bp_dict_get_resolved(doc, &tmp, nd, "Rotate");
    if (rv && (rv->type == BP_VAL_INT || rv->type == BP_VAL_REAL)) {
        info->rot = (int32_t)bp_val_int(rv, 0);
        info->has_rot = true;
        attr |= PT_ATTR_ROT;
    }
    bp_val *resv = bp_dict_get(nd, "Resources");
    if (resv) {
        info->has_res = true;
        info->res_obj = (resv->type == BP_VAL_REF) ? resv->u.ref.num : -1;
        attr |= PT_ATTR_RES;
    }

    int32_t kcnt = 0;
    int32_t first2[2] = {0, 0};
    if (kv && kv->type == BP_VAL_ARRAY && kv->u.arr.len > 0) {
        for (int i = 0; i < kv->u.arr.len; i++) {
            bp_val *el = kv->u.arr.items[i];
            if (el && el->type == BP_VAL_REF && el->u.ref.num > 0 && el->u.ref.num < doc->xref_cap) {
                if (kcnt < 2) first2[kcnt] = el->u.ref.num;
                kcnt++;
            }
        }
    }

    if (kcnt <= 1) {
        ctx->nodes[node] = pt_make_pages_01(kcnt, first2[0], attr, true);
    } else if (kcnt == 2) {
        ctx->nodes[node] = pt_make_pages_2(first2[0], first2[1], attr);
    } else if (kcnt <= 0x01FFFFFF) {
        pt_worker_out *w0 = &ctx->workers[0];
        if (worker_grow_kids_pool(w0, kcnt) && w0->kids_len <= 0x0FFFFFFF) {
            int32_t off = w0->kids_len;
            for (int i = 0; i < kv->u.arr.len; i++) {
                bp_val *el = kv->u.arr.items[i];
                if (el && el->type == BP_VAL_REF && el->u.ref.num > 0 && el->u.ref.num < doc->xref_cap) {
                    w0->kids_pool[w0->kids_len++] = el->u.ref.num;
                }
            }
            ctx->nodes[node] = pt_make_pages_pool(0, kcnt, off, attr);
        } else {
            ctx->nodes[node] = pt_make_pages_01(0, 0, attr, true);
        }
    } else {
        ctx->nodes[node] = pt_make_pages_01(0, 0, attr, true);
    }

    bp_arena_free(&tmp);
    return true;
}

#define PT_MAX_SPLITTERS 8192
#define PT_SPLIT_HT_SIZE 32768
#define PT_SPLIT_HT_MASK (PT_SPLIT_HT_SIZE - 1)

typedef struct pt_chain_seg {
    int32_t start_node;
    int32_t tail_node;
    int    *pre_pages;
    int     pre_len;
    int    *suf_pages;
    int     suf_len;
    bool    used;
} pt_chain_seg;

typedef struct pt_chain_ctx {
    const pt_scan_ctx *scan;
    int                cap;
    const int32_t     *ht_key;
    const int16_t     *ht_val;
    pt_chain_seg      *segs;
    int                n_segs;
    atomic_int         next_seg;
    int                round_end;
    pthread_mutex_t    mu;
    int32_t           *pending;
    int                n_pending, cap_pending;
} pt_chain_ctx;

/* A chain walk that stops because the next child carries page-tree
 * attributes (or is not a plain 2-kid node) leaves the subtree after that
 * attribute to the serial DFS.  Record the chain child of that blocker so a
 * later round can start a fresh segment right there, keeping the DFS jumping
 * segment to segment instead of walking node by node. */
static void pt_chain_note_cont(pt_chain_ctx *cc, int32_t next_kid, uint64_t cn) {
    const pt_scan_ctx *scan = cc->scan;
    int cap = cc->cap;
    if (pt_node_kind(cn) != 1 || pt_node_attr(cn) == 0 || !(cn & PT_F_INLINE2)) return;
    int32_t wk0 = (int32_t)(cn & 0x3FFFFFFFu);
    int32_t wk1 = (int32_t)((cn >> 30) & 0x3FFFFFFFu);
    (void)next_kid;
    if (wk0 <= 0 || wk0 >= cap || wk1 <= 0 || wk1 >= cap) return;
    bool l0 = pt_is_leaf(scan, wk0);
    bool l1 = pt_is_leaf(scan, wk1);
    if (l0 == l1) return;
    int32_t cont = l0 ? wk1 : wk0;
    uint64_t cr = scan->nodes[cont];
    if (pt_node_kind(cr) != 1 || pt_node_attr(cr) != 0) return;
    pthread_mutex_lock(&cc->mu);
    if (cc->n_pending == cc->cap_pending) {
        int nc = cc->cap_pending ? cc->cap_pending * 2 : 256;
        int32_t *np = (int32_t *)realloc(cc->pending, (size_t)nc * sizeof(int32_t));
        if (np) { cc->pending = np; cc->cap_pending = nc; }
    }
    if (cc->n_pending < cc->cap_pending) cc->pending[cc->n_pending++] = cont;
    pthread_mutex_unlock(&cc->mu);
}

static inline int pt_split_find(const int32_t *ht_key, const int16_t *ht_val, int32_t obj) {
    uint32_t h = ((uint32_t)obj * 2654435761u) & PT_SPLIT_HT_MASK;
    for (;;) {
        int32_t k = ht_key[h];
        if (k == obj) return (int)ht_val[h];
        if (k == 0) return -1;
        h = (h + 1u) & PT_SPLIT_HT_MASK;
    }
}

static void *pt_chain_worker(void *arg) {
    pt_chain_ctx *cc = (pt_chain_ctx *)arg;
    const pt_scan_ctx *scan = cc->scan;
    const uint64_t *nodes = scan->nodes;
    int cap = cc->cap;
    const int32_t *ht_key = cc->ht_key;
    const int16_t *ht_val = cc->ht_val;

    for (;;) {
        int sid = atomic_fetch_add_explicit(&cc->next_seg, 1, memory_order_relaxed);
        if (sid >= cc->round_end) break;

        pt_chain_seg *seg = &cc->segs[sid];
        int32_t start_node = seg->start_node;
        int32_t cur = start_node;
        int *pre = NULL, pre_len = 0, pre_cap = 0;
        int *suf = NULL, suf_len = 0, suf_cap = 0;

        uint64_t nr = nodes[cur];
        if ((nr & PT_F_INLINE2) && pt_node_attr(nr) == 0 && !pt_is_leaf(scan, cur)) {
            for (int steps = 0; steps < cap; steps++) {
                int32_t pk0 = (int32_t)(nr & 0x3FFFFFFFu);
                int32_t pk1 = (int32_t)((nr >> 30) & 0x3FFFFFFFu);
                if (pk0 <= 0 || pk0 >= cap || pk1 <= 0 || pk1 >= cap) break;
                bool l0 = pt_is_leaf(scan, pk0);
                bool l1 = pt_is_leaf(scan, pk1);
                if (l0 == l1) break;
                int32_t page_kid = l0 ? pk0 : pk1;
                int32_t next_kid = l0 ? pk1 : pk0;
                uint64_t cn = nodes[next_kid];
                if (pt_node_kind(cn) != 1 || pt_node_attr(cn) != 0) {
                    pt_chain_note_cont(cc, next_kid, cn);
                    break;
                }

                if (l0) {
                    if (pre_len == pre_cap) {
                        int nc = pre_cap ? pre_cap * 2 : 2048;
                        int *np = (int *)realloc(pre, (size_t)nc * sizeof(int));
                        if (!np) break;
                        pre = np; pre_cap = nc;
                    }
                    pre[pre_len++] = page_kid;
                } else {
                    if (suf_len == suf_cap) {
                        int nc = suf_cap ? suf_cap * 2 : 2048;
                        int *np = (int *)realloc(suf, (size_t)nc * sizeof(int));
                        if (!np) break;
                        suf = np; suf_cap = nc;
                    }
                    suf[suf_len++] = page_kid;
                }
                cur = next_kid;
                if (cur == start_node) break;
                if (pt_split_find(ht_key, ht_val, cur) >= 0) break;
                if (!(cn & PT_F_INLINE2)) break;
                nr = cn;
            }
        }
        /* Reverse suf in parallel so DFS can emit it with a single forward memcpy */
        for (int a = 0, b = suf_len - 1; a < b; a++, b--) {
            int tmp = suf[a]; suf[a] = suf[b]; suf[b] = tmp;
        }
        if (pre_len == 0 && suf_len == 0) {
            free(pre); free(suf);
            seg->pre_pages = NULL; seg->pre_len = 0;
            seg->suf_pages = NULL; seg->suf_len = 0;
            seg->tail_node = start_node;
        } else {
            seg->pre_pages = pre; seg->pre_len = pre_len;
            seg->suf_pages = suf; seg->suf_len = suf_len;
            seg->tail_node = cur;
        }
    }
    return NULL;
}

static bool bp_build_page_tree_index(bp_doc *doc) {
    if (doc->tree_idx.built) return true;
    int cap = doc->xref_cap;
    if (cap <= 0 || cap >= (1 << 30) || doc->pages_root_obj_num <= 0) return false;

    int *stm_list = NULL;
    int n_stm = 0;
    if (doc->xref32) {
        int max_s = doc->xref32_n_stms;
        stm_list = (int *)malloc((size_t)(max_s > 0 ? max_s : 1) * sizeof(int));
        if (!stm_list) return false;
        for (int s = 1; s <= max_s; s++) {
            int snum = doc->xref32_stms[s];
            if (snum > 0 && snum < cap) stm_list[n_stm++] = snum;
        }
    } else {
        uint8_t *stm_seen = (uint8_t *)calloc((size_t)(cap + 7) / 8, 1);
        stm_list = (int *)malloc((size_t)(cap > 64 ? 4096 : cap) * sizeof(int));
        int stm_cap = cap > 64 ? 4096 : cap;

        if (!stm_seen || !stm_list) {
            free(stm_seen);
            free(stm_list);
            return false;
        }

        stm_seen[0] = 1; /* obj 0 is never a valid ObjStm; allows branchless filtering */
        for (int i = 1; i < cap; i++) {
            bp_xref_entry e = doc->xref[i];
            uint64_t raw_snum = BP_XREF_HIGH(e);
            uint32_t valid = (uint32_t)((BP_XREF_TYPE(e) == 2) & (raw_snum > 0) & (raw_snum < (uint64_t)cap));
            int snum = valid ? (int)raw_snum : 0;
            uint8_t bit = (uint8_t)(1u << (snum & 7));
            if (__builtin_expect(!(stm_seen[snum >> 3] & bit), 0)) {
                stm_seen[snum >> 3] |= bit;
                if (n_stm == stm_cap) {
                    stm_cap *= 2;
                    int *ns = (int *)realloc(stm_list, (size_t)stm_cap * sizeof(int));
                    if (!ns) break;
                    stm_list = ns;
                }
                stm_list[n_stm++] = snum;
            }
        }
        free(stm_seen);
    }

    int num_workers = doc->num_threads > 0 ? doc->num_threads : 4;
    if (num_workers > 64) num_workers = 64;
    if (n_stm < num_workers) {
        num_workers = n_stm > 0 ? n_stm : 1;
    }

    pt_scan_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.doc = doc;
    ctx.stm_list = stm_list;
    ctx.n_stm = n_stm;
    ctx.root_stm_num = -1;
    if (doc->pages_root_obj_num > 0 && doc->pages_root_obj_num < cap) {
        bp_xref_entry re = bp_xref_get(doc, doc->pages_root_obj_num);
        if (BP_XREF_TYPE(re) == 2) ctx.root_stm_num = (int)BP_XREF_HIGH(re);
    }
    atomic_init(&ctx.next_stm, 0);

    size_t leaf_bytes = (size_t)(cap + 7) / 8u;
    ctx.nodes = (uint64_t *)bp_vm_alloc((size_t)cap * sizeof(uint64_t));
    ctx.leaf_bits = (uint8_t *)bp_vm_alloc(leaf_bytes);
#ifdef MADV_HUGEPAGE
    if (ctx.nodes && (size_t)cap * sizeof(uint64_t) >= (2u << 20) &&
        (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes > 192u * 1024u * 1024u)) {
        madvise(ctx.nodes, (size_t)cap * sizeof(uint64_t), MADV_HUGEPAGE);
    }
#endif
    ctx.workers = (pt_worker_out *)calloc((size_t)num_workers, sizeof(pt_worker_out));
    ctx.num_workers = num_workers;

    if (!ctx.nodes || !ctx.leaf_bits || !ctx.workers) {
        free(stm_list);
        bp_vm_free(ctx.nodes, (size_t)cap * sizeof(uint64_t));
        bp_vm_free(ctx.leaf_bits, leaf_bytes);
        free(ctx.workers);
        return false;
    }

    if (n_stm > 0) {
        pthread_t threads[64];
        bool thread_ok[64] = {0};
        worker_arg wargs[64];
        for (int t = 0; t < num_workers; t++) {
            wargs[t].ctx = &ctx;
            wargs[t].tid = t;
        }
        for (int t = 1; t < num_workers; t++) {
            if (bp_pthread_create_small(&threads[t], pt_scan_worker, &wargs[t]) == 0) {
                thread_ok[t] = true;
            }
        }
        pt_scan_worker(&wargs[0]);
        for (int t = 1; t < num_workers; t++) {
            if (thread_ok[t]) pthread_join(threads[t], NULL);
        }
    }

    free(stm_list);

    /* Merge sparse attribute records from all workers and sort by obj_num */
    int total_mb = 0, total_rot = 0, total_res = 0;
    for (int t = 0; t < num_workers; t++) {
        total_mb += ctx.workers[t].mb_len;
        total_rot += ctx.workers[t].rot_len;
        total_res += ctx.workers[t].res_len;
    }

    mb_rec *all_mb = total_mb ? (mb_rec *)malloc((size_t)total_mb * sizeof(mb_rec)) : NULL;
    rot_rec *all_rot = total_rot ? (rot_rec *)malloc((size_t)total_rot * sizeof(rot_rec)) : NULL;
    res_rec *all_res = total_res ? (res_rec *)malloc((size_t)total_res * sizeof(res_rec)) : NULL;

    int mb_pos = 0, rot_pos = 0, res_pos = 0;
    for (int t = 0; t < num_workers; t++) {
        if (ctx.workers[t].mb_len && all_mb) {
            memcpy(all_mb + mb_pos, ctx.workers[t].mbs, (size_t)ctx.workers[t].mb_len * sizeof(mb_rec));
            mb_pos += ctx.workers[t].mb_len;
        }
        if (ctx.workers[t].rot_len && all_rot) {
            memcpy(all_rot + rot_pos, ctx.workers[t].rots, (size_t)ctx.workers[t].rot_len * sizeof(rot_rec));
            rot_pos += ctx.workers[t].rot_len;
        }
        if (ctx.workers[t].res_len && all_res) {
            memcpy(all_res + res_pos, ctx.workers[t].ress, (size_t)ctx.workers[t].res_len * sizeof(res_rec));
            res_pos += ctx.workers[t].res_len;
        }
        free(ctx.workers[t].mbs);
        free(ctx.workers[t].rots);
        free(ctx.workers[t].ress);
    }

    if (total_mb > 1) qsort(all_mb, (size_t)total_mb, sizeof(mb_rec), cmp_mb_rec);
    if (total_rot > 1) qsort(all_rot, (size_t)total_rot, sizeof(rot_rec), cmp_rot_rec);
    if (total_res > 1) qsort(all_res, (size_t)total_res, sizeof(res_rec), cmp_res_rec);

    /* Helman-JaJa parallel chain-segment precomputation for deep 2-kid page trees */
    uint64_t total_inl2 = 0;
    for (int t = 0; t < num_workers; t++) total_inl2 += ctx.workers[t].inl2_count;

    int32_t split_ht_key[PT_SPLIT_HT_SIZE];
    int16_t split_ht_val[PT_SPLIT_HT_SIZE];
    pt_chain_seg *chain_segs = NULL;
    int n_chain_segs = 0;

    if (total_inl2 >= 16384u && num_workers >= 2) {
        memset(split_ht_key, 0, sizeof(split_ht_key));
        for (int i = 0; i < PT_SPLIT_HT_SIZE; i++) split_ht_val[i] = -1;
        chain_segs = (pt_chain_seg *)calloc(PT_MAX_SPLITTERS, sizeof(pt_chain_seg));
        if (chain_segs) {
            for (int t = 0; t < num_workers && n_chain_segs < PT_MAX_SPLITTERS; t++) {
                uint32_t cnt = ctx.workers[t].inl2_count;
                if (cnt > PT_WORKER_SAMPLES) cnt = PT_WORKER_SAMPLES;
                for (uint32_t j = 0; j < cnt && n_chain_segs < PT_MAX_SPLITTERS; j++) {
                    int32_t cand = ctx.workers[t].inl2_samples[j];
                    if (cand <= 0 || cand >= cap) continue;
                    uint32_t h = ((uint32_t)cand * 2654435761u) & PT_SPLIT_HT_MASK;
                    while (split_ht_key[h] != 0 && split_ht_key[h] != cand) {
                        h = (h + 1u) & PT_SPLIT_HT_MASK;
                    }
                    if (split_ht_key[h] == 0) {
                        split_ht_key[h] = cand;
                        split_ht_val[h] = (int16_t)n_chain_segs;
                        chain_segs[n_chain_segs].start_node = cand;
                        n_chain_segs++;
                    }
                }
            }
            if (n_chain_segs >= 4) {
                pt_chain_ctx cctx;
                memset(&cctx, 0, sizeof(cctx));
                cctx.scan = &ctx;
                cctx.cap = cap;
                cctx.ht_key = split_ht_key;
                cctx.ht_val = split_ht_val;
                cctx.segs = chain_segs;
                cctx.n_segs = n_chain_segs;
                pthread_mutex_init(&cctx.mu, NULL);
                atomic_init(&cctx.next_seg, 0);

                pthread_t cthreads[64];
                bool cok[64] = {0};
                int round_start = 0;
                for (int round = 0; round < 64; round++) {
                    cctx.round_end = cctx.n_segs;
                    atomic_store_explicit(&cctx.next_seg, round_start, memory_order_relaxed);
                    for (int t = 1; t < num_workers && t < 64; t++) {
                        cok[t] = bp_pthread_create_small(&cthreads[t], pt_chain_worker, &cctx) == 0;
                    }
                    pt_chain_worker(&cctx);
                    for (int t = 1; t < num_workers && t < 64; t++) {
                        if (cok[t]) pthread_join(cthreads[t], NULL);
                    }
                    int added = 0;
                    for (int i = 0; i < cctx.n_pending; i++) {
                        int32_t cand = cctx.pending[i];
                        if (cctx.n_segs >= PT_MAX_SPLITTERS) break;
                        uint32_t h = ((uint32_t)cand * 2654435761u) & PT_SPLIT_HT_MASK;
                        while (split_ht_key[h] != 0 && split_ht_key[h] != cand) {
                            h = (h + 1u) & PT_SPLIT_HT_MASK;
                        }
                        if (split_ht_key[h] == 0) {
                            split_ht_key[h] = cand;
                            split_ht_val[h] = (int16_t)cctx.n_segs;
                            chain_segs[cctx.n_segs].start_node = cand;
                            cctx.n_segs++;
                            added++;
                        }
                    }
                    cctx.n_pending = 0;
                    if (added == 0) break;
                    round_start = cctx.round_end;
                }
                n_chain_segs = cctx.n_segs;
                pthread_mutex_destroy(&cctx.mu);
                free(cctx.pending);
            } else {
                free(chain_segs);
                chain_segs = NULL;
                n_chain_segs = 0;
            }
        }
    }

    /* Iterative DFS from pages_root_obj_num */
    int out_cap = doc->page_count > 0 ? doc->page_count : 64;
    int *page_objs = (int *)malloc((size_t)out_cap * sizeof(int));
    int out_count = 0;

    int stack_cap = 1024;
    dfs_frame *stack = (dfs_frame *)malloc((size_t)stack_cap * sizeof(dfs_frame));
    int sp = 0;

    double (*mb_stack)[4] = (double (*)[4])malloc(256 * sizeof(*mb_stack));
    int mb_sp = 0, mb_scap = 256;
    int *rot_stack = (int *)malloc(256 * sizeof(int));
    int rot_sp = 0, rot_scap = 256;
    res_stack_entry *res_stack = (res_stack_entry *)malloc(256 * sizeof(res_stack_entry));
    int res_sp = 0, res_scap = 256;

    bp_page_tree_index tidx;
    memset(&tidx, 0, sizeof(tidx));
    int tidx_mb_cap = 0, tidx_rot_cap = 0, tidx_res_cap = 0;

    int root_obj = doc->pages_root_obj_num;
    if (root_obj > 0 && root_obj < cap && page_objs && stack && mb_stack && rot_stack && res_stack) {
        if (pt_is_leaf(&ctx, root_obj)) {
            page_objs[out_count++] = root_obj;
        } else {
            od_node_info od;
            bool is_od = false;
            uint64_t rnr = ctx.nodes[root_obj];
            uint8_t rk = pt_node_kind(rnr);
            if (rk == 0) {
                is_od = resolve_unscanned_tree_node(doc, &ctx, root_obj, &od);
                rnr = ctx.nodes[root_obj];
                rk = pt_is_leaf(&ctx, root_obj) ? 2 : pt_node_kind(rnr);
            }
            if (rk == 2) {
                page_objs[out_count++] = root_obj;
            } else if (rk == 1) {
                uint8_t attr = pt_node_attr(rnr);
                uint8_t pflags = 0;
                if (attr & PT_ATTR_MB) {
                    const double *rptr = NULL;
                    if (is_od) {
                        rptr = od.has_mb ? od.mb : NULL;
                    } else if (all_mb) {
                        const mb_rec *mr = find_mb_rec(all_mb, total_mb, root_obj);
                        rptr = mr ? mr->rect : NULL;
                    }
                    if (rptr) {
                        memcpy(mb_stack[mb_sp++], rptr, 4 * sizeof(double));
                        pflags |= 1;
                        record_mb_override(&tidx, &tidx_mb_cap, 0, rptr);
                    }
                }
                if (attr & PT_ATTR_ROT) {
                    bool have = false;
                    int32_t rv = 0;
                    if (is_od) { have = od.has_rot; rv = od.rot; }
                    else if (all_rot) {
                        const rot_rec *rr = find_rot_rec(all_rot, total_rot, root_obj);
                        if (rr) { have = true; rv = rr->rot; }
                    }
                    if (have) {
                        rot_stack[rot_sp++] = rv;
                        pflags |= 2;
                        record_rot_override(&tidx, &tidx_rot_cap, 0, rv);
                    }
                }
                if (attr & PT_ATTR_RES) {
                    bool have = false;
                    int32_t ro = -1;
                    if (is_od) { have = od.has_res; ro = od.res_obj; }
                    else if (all_res) {
                        const res_rec *sr = find_res_rec(all_res, total_res, root_obj);
                        if (sr) { have = true; ro = sr->res_obj; }
                    }
                    if (have) {
                        res_stack[res_sp++] = (res_stack_entry){ro, root_obj};
                        pflags |= 4;
                        record_res_override(&tidx, &tidx_res_cap, 0, ro, root_obj);
                    }
                }
                stack[sp++] = (dfs_frame){root_obj, 0, pflags};
            }
        }
    }

    size_t visits = 0;
    while (sp > 0) {
        dfs_frame *f = &stack[sp - 1];
        int32_t node = f->node_obj;
        if (node < 0) {
            int sid = -(node + 1);
            int slen = chain_segs[sid].suf_len;
            if (slen > 0) {
                if (__builtin_expect(out_count + slen > out_cap, 0)) {
                    while (out_cap < out_count + slen) out_cap *= 2;
                    int *np = (int *)realloc(page_objs, (size_t)out_cap * sizeof(int));
                    if (!np) break;
                    page_objs = np;
                }
                memcpy(page_objs + out_count, chain_segs[sid].suf_pages, (size_t)slen * sizeof(int));
                out_count += slen;
            }
            sp--;
            continue;
        }
        uint64_t nr = ctx.nodes[node];
        int32_t klen = pt_node_klen(nr);

        if (f->kid_idx < klen) {
            if ((nr & PT_F_INLINE2) && f->kid_idx == 0) {
                if (chain_segs && f->pushed_flags == 0) {
                    int sid = pt_split_find(split_ht_key, split_ht_val, node);
                    if (sid >= 0 && !chain_segs[sid].used) {
                        int plen = chain_segs[sid].pre_len;
                        int slen = chain_segs[sid].suf_len;
                        int tot_steps = plen + slen;
                        if (tot_steps > 0 && visits + (size_t)tot_steps <= (size_t)cap) {
                            chain_segs[sid].used = true;
                            if (plen > 0) {
                                if (__builtin_expect(out_count + plen > out_cap, 0)) {
                                    while (out_cap < out_count + plen) out_cap *= 2;
                                    int *np = (int *)realloc(page_objs, (size_t)out_cap * sizeof(int));
                                    if (!np) break;
                                    page_objs = np;
                                }
                                memcpy(page_objs + out_count, chain_segs[sid].pre_pages, (size_t)plen * sizeof(int));
                                out_count += plen;
                            }
                            visits += (size_t)tot_steps;
                            if (slen == 0) {
                                f->node_obj = chain_segs[sid].tail_node;
                            } else {
                                int32_t tnode = chain_segs[sid].tail_node;
                                f->node_obj = -(sid + 1);
                                f->kid_idx = 0;
                                if (__builtin_expect(sp == stack_cap, 0)) {
                                    int new_scap = stack_cap * 2;
                                    dfs_frame *ns = (dfs_frame *)realloc(stack, (size_t)new_scap * sizeof(dfs_frame));
                                    if (!ns) break;
                                    stack = ns;
                                    stack_cap = new_scap;
                                }
                                stack[sp++] = (dfs_frame){tnode, 0, 0};
                            }
                            continue;
                        }
                    }
                }
                int32_t pk0 = (int32_t)(nr & 0x3FFFFFFFu);
                int32_t pk1 = (int32_t)((nr >> 30) & 0x3FFFFFFFu);
                if (pk0 > 0 && pk0 < cap && pk1 > 0 && pk1 < cap) {
                    if (f->pushed_flags == 0 && pt_is_leaf(&ctx, pk0) && !pt_is_leaf(&ctx, pk1)) {
                        uint64_t c1 = ctx.nodes[pk1];
                        if (__builtin_expect(pt_node_kind(c1) == 1 && pt_node_attr(c1) == 0, 1)) {
                            if (__builtin_expect(out_count == out_cap, 0)) {
                                out_cap *= 2;
                                int *np = (int *)realloc(page_objs, (size_t)out_cap * sizeof(int));
                                if (!np) break;
                                page_objs = np;
                            }
                            page_objs[out_count++] = pk0;
                            if (__builtin_expect(++visits > (size_t)cap, 0)) break;
                            f->node_obj = pk1;
                            continue;
                        }
                    }
                }
            }
            int32_t child = pt_node_kid(&ctx, nr, f->kid_idx);
            f->kid_idx++;
            bool last_kid = (f->kid_idx == klen);

            if (child <= 0 || child >= cap) {
                if (last_kid && f->pushed_flags == 0) sp--;
                continue;
            }
            if (pt_is_leaf(&ctx, child)) {
                if (__builtin_expect(out_count == out_cap, 0)) {
                    out_cap *= 2;
                    int *np = (int *)realloc(page_objs, (size_t)out_cap * sizeof(int));
                    if (!np) break;
                    page_objs = np;
                }
                page_objs[out_count++] = child;
                if (last_kid && f->pushed_flags == 0) sp--;
                continue;
            }
            od_node_info od;
            bool is_od = false;
            uint64_t cnr = ctx.nodes[child];
            uint8_t ck = pt_node_kind(cnr);
            if (__builtin_expect(ck == 0, 0)) {
                is_od = resolve_unscanned_tree_node(doc, &ctx, child, &od);
                cnr = ctx.nodes[child];
                ck = pt_is_leaf(&ctx, child) ? 2 : pt_node_kind(cnr);
            }

            if (ck == 2) {
                if (__builtin_expect(out_count == out_cap, 0)) {
                    out_cap *= 2;
                    int *np = (int *)realloc(page_objs, (size_t)out_cap * sizeof(int));
                    if (!np) break;
                    page_objs = np;
                }
                page_objs[out_count++] = child;
                if (last_kid && f->pushed_flags == 0) sp--;
            } else if (ck == 1) {
                if (__builtin_expect(++visits > (size_t)cap, 0)) break;

                uint8_t attr = pt_node_attr(cnr);
                uint8_t pflags = 0;
                if (__builtin_expect(attr != 0, 0)) {
                    if (attr & PT_ATTR_MB) {
                        const double *rptr = NULL;
                        if (is_od) {
                            rptr = od.has_mb ? od.mb : NULL;
                        } else if (all_mb) {
                            const mb_rec *mr = find_mb_rec(all_mb, total_mb, child);
                            if (mr) rptr = mr->rect;
                        }
                        if (rptr) {
                            if (mb_sp == mb_scap) {
                                mb_scap *= 2;
                                mb_stack = (double (*)[4])realloc(mb_stack, (size_t)mb_scap * sizeof(*mb_stack));
                            }
                            if (mb_stack) {
                                memcpy(mb_stack[mb_sp++], rptr, 4 * sizeof(double));
                                pflags |= 1;
                                record_mb_override(&tidx, &tidx_mb_cap, out_count, rptr);
                            }
                        }
                    }
                    if (attr & PT_ATTR_ROT) {
                        bool have = false;
                        int32_t rv = 0;
                        if (is_od) { have = od.has_rot; rv = od.rot; }
                        else if (all_rot) {
                            const rot_rec *rr = find_rot_rec(all_rot, total_rot, child);
                            if (rr) { have = true; rv = rr->rot; }
                        }
                        if (have) {
                            if (rot_sp == rot_scap) {
                                rot_scap *= 2;
                                rot_stack = (int *)realloc(rot_stack, (size_t)rot_scap * sizeof(int));
                            }
                            if (rot_stack) {
                                rot_stack[rot_sp++] = rv;
                                pflags |= 2;
                                record_rot_override(&tidx, &tidx_rot_cap, out_count, rv);
                            }
                        }
                    }
                    if (attr & PT_ATTR_RES) {
                        bool have = false;
                        int32_t ro = -1;
                        if (is_od) { have = od.has_res; ro = od.res_obj; }
                        else if (all_res) {
                            const res_rec *sr = find_res_rec(all_res, total_res, child);
                            if (sr) { have = true; ro = sr->res_obj; }
                        }
                        if (have) {
                            if (res_sp == res_scap) {
                                res_scap *= 2;
                                res_stack = (res_stack_entry *)realloc(res_stack, (size_t)res_scap * sizeof(res_stack_entry));
                            }
                            if (res_stack) {
                                res_stack[res_sp++] = (res_stack_entry){ro, child};
                                pflags |= 4;
                                record_res_override(&tidx, &tidx_res_cap, out_count, ro, child);
                            }
                        }
                    }
                }

                if (last_kid && f->pushed_flags == 0) {
                    /* Tail-call replace in-place: avoids stack growth & pop pass on deep chains */
                    f->node_obj = child;
                    f->kid_idx = 0;
                    f->pushed_flags = pflags;
                } else {
                    if (__builtin_expect(sp == stack_cap, 0)) {
                        int new_scap = stack_cap * 2;
                        dfs_frame *ns = (dfs_frame *)realloc(stack, (size_t)new_scap * sizeof(dfs_frame));
                        if (!ns) break;
                        stack = ns;
                        stack_cap = new_scap;
                    }
                    stack[sp++] = (dfs_frame){child, 0, pflags};
                }
            } else {
                if (last_kid && f->pushed_flags == 0) sp--;
            }
        } else {
            uint8_t pf = f->pushed_flags;
            if (pf) {
                if ((pf & 1) && mb_sp > 0) {
                    mb_sp--;
                    if (mb_sp > 0) {
                        record_mb_override(&tidx, &tidx_mb_cap, out_count, mb_stack[mb_sp - 1]);
                    }
                }
                if ((pf & 2) && rot_sp > 0) {
                    rot_sp--;
                    if (rot_sp > 0) {
                        record_rot_override(&tidx, &tidx_rot_cap, out_count, rot_stack[rot_sp - 1]);
                    }
                }
                if ((pf & 4) && res_sp > 0) {
                    res_sp--;
                    if (res_sp > 0) {
                        record_res_override(&tidx, &tidx_res_cap, out_count,
                                            res_stack[res_sp - 1].res_obj, res_stack[res_sp - 1].node_obj);
                    }
                }
            }
            sp--;
        }
    }

    if (chain_segs) {
        for (int i = 0; i < n_chain_segs; i++) {
            free(chain_segs[i].pre_pages);
            free(chain_segs[i].suf_pages);
        }
        free(chain_segs);
    }
    for (int t = 0; t < num_workers; t++) {
        bp_vm_free(ctx.workers[t].kids_pool, (size_t)ctx.workers[t].kids_cap * sizeof(int32_t));
    }
    free(ctx.workers);
    bp_vm_free(ctx.nodes, (size_t)cap * sizeof(uint64_t));
    bp_vm_free(ctx.leaf_bits, leaf_bytes);
    free(all_mb);
    free(all_rot);
    free(all_res);
    free(stack);
    free(mb_stack);
    free(rot_stack);
    free(res_stack);

    tidx.page_objs = page_objs;
    tidx.count = out_count;
    tidx.built = (out_count > 0);
    doc->tree_idx = tidx;
    return tidx.built;
}

/* ==================== Page Resolution ==================== */

static pthread_mutex_t g_tree_build_mu = PTHREAD_MUTEX_INITIALIZER;

/* Classification of a page-tree kid: 1 = leaf /Page; value >= 2 = /Pages
 * node whose /Count is value - 2; 0 = not classified yet. */
#define BP_PT_KID_LEAF 1u
#define BP_PT_KID_PAGES_BASE 2u

static uint32_t *pt_kid_cache_ensure(bp_doc *doc) {
    if (!doc) return NULL;
    uint32_t *c = __atomic_load_n(&doc->tree_kid_cache, __ATOMIC_ACQUIRE);
    if (c) return c;
    /* Large page trees benefit; tiny ones and extreme object numbers do not
     * justify a flat side table. Allocation failure just disables caching. */
    if (doc->page_count < 16 || doc->xref_cap <= 0 || doc->xref_cap > (1 << 23)) return NULL;
    size_t table_bytes = (size_t)doc->xref_cap * sizeof(uint32_t);
    if (doc->mem_budget_bytes > 0 && table_bytes > doc->mem_budget_bytes / 64u) return NULL;
    pthread_mutex_lock(&doc->cache_mu);
    c = doc->tree_kid_cache;
    if (!c) {
        c = (uint32_t *)calloc((size_t)doc->xref_cap, sizeof(uint32_t));
        if (c) __atomic_store_n(&doc->tree_kid_cache, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&doc->cache_mu);
    return c;
}

static inline uint32_t pt_kid_cache_get(const uint32_t *c, int kobj) {
    return __atomic_load_n(&c[kobj], __ATOMIC_RELAXED);
}

static inline void pt_kid_cache_set(uint32_t *c, int kobj, uint32_t v) {
    __atomic_store_n(&c[kobj], v, __ATOMIC_RELAXED);
}

static void bp_intersect_crop_box(bp_page_resolved *out) {
    if (!out || !out->has_crop_box) return;
    double mx0 = out->media_box[0], my0 = out->media_box[1];
    double mx1 = out->media_box[2], my1 = out->media_box[3];
    if (mx0 > mx1) { double t = mx0; mx0 = mx1; mx1 = t; }
    if (my0 > my1) { double t = my0; my0 = my1; my1 = t; }
    double cx0 = out->crop_box[0], cy0 = out->crop_box[1];
    double cx1 = out->crop_box[2], cy1 = out->crop_box[3];
    if (cx0 > cx1) { double t = cx0; cx0 = cx1; cx1 = t; }
    if (cy0 > cy1) { double t = cy0; cy0 = cy1; cy1 = t; }
    if (cx0 < mx0) cx0 = mx0;
    if (cy0 < my0) cy0 = my0;
    if (cx1 > mx1) cx1 = mx1;
    if (cy1 > my1) cy1 = my1;
    if (cx1 <= cx0 || cy1 <= cy0) {
        out->has_crop_box = false;
    } else {
        out->crop_box[0] = cx0; out->crop_box[1] = cy0;
        out->crop_box[2] = cx1; out->crop_box[3] = cy1;
    }
}

static int resolve_page_from_index(bp_doc *doc, bp_arena *arena, int page_idx, bp_page_resolved *out) {
    if (page_idx < 0 || page_idx >= doc->tree_idx.count) return -1;
    int page_obj = doc->tree_idx.page_objs[page_idx];
    bp_val *pdict = bp_load_obj(doc, arena, page_obj);
    if (!pdict || pdict->type != BP_VAL_DICT) return -1;

    out->page_obj_num = page_obj;
    out->page_dict = pdict;
    out->user_unit = bp_val_num(bp_dict_get_resolved(doc, arena, pdict, "UserUnit"), 1.0);

    /* MediaBox: page dict or inherited binary search */
    if (!bp_read_rect(doc, arena, bp_dict_get(pdict, "MediaBox"), out->media_box)) {
        int k = upper_bound_le(doc->tree_idx.mb_pages, doc->tree_idx.mb_count, page_idx);
        if (k >= 0) {
            memcpy(out->media_box, doc->tree_idx.mb_rects[k], 4 * sizeof(double));
        } else {
            out->media_box[0] = 0.0; out->media_box[1] = 0.0;
            out->media_box[2] = 612.0; out->media_box[3] = 792.0;
        }
    }

    /* CropBox (ISO 32000-1 14.11.2.1: clipped to MediaBox) */
    if (bp_read_rect(doc, arena, bp_dict_get(pdict, "CropBox"), out->crop_box)) {
        out->has_crop_box = true;
        bp_intersect_crop_box(out);
    } else {
        out->has_crop_box = false;
    }

    /* Rotate */
    bp_val *rv = bp_dict_get_resolved(doc, arena, pdict, "Rotate");
    int rot = 0;
    if (rv) {
        rot = (int)bp_val_int(rv, 0);
    } else {
        int k = upper_bound_le(doc->tree_idx.rot_pages, doc->tree_idx.rot_count, page_idx);
        if (k >= 0) rot = doc->tree_idx.rot_vals[k];
    }
    out->rotate = ((rot % 360) + 360) % 360;

    /* Resources */
    bp_val *res = bp_dict_get_resolved(doc, arena, pdict, "Resources");
    if (!res) {
        int k = upper_bound_le(doc->tree_idx.res_pages, doc->tree_idx.res_count, page_idx);
        if (k >= 0) {
            if (doc->tree_idx.res_objs[k] > 0) {
                res = bp_load_obj(doc, arena, doc->tree_idx.res_objs[k]);
            } else if (doc->tree_idx.res_node_objs[k] > 0) {
                bp_val *nd = bp_load_obj(doc, arena, doc->tree_idx.res_node_objs[k]);
                res = bp_dict_get_resolved(doc, arena, nd, "Resources");
            }
        }
    }
    out->resources = res;
    return 0;
}

int bp_resolve_page(bp_doc *doc, bp_arena *arena, int page_idx, bp_page_resolved *out) {
    if (!doc || !arena || !out || page_idx < 0 || page_idx >= doc->page_count) return -1;
    memset(out, 0, sizeof(*out));

    if (doc->tree_idx.built) {
        return resolve_page_from_index(doc, arena, page_idx, out);
    }

    double inh_mb[4] = {0.0, 0.0, 612.0, 792.0};
    bool has_inh_mb = false;
    int inh_rot = 0;
    bp_val *inh_res = NULL;
    uint32_t *kid_cache = pt_kid_cache_ensure(doc);

    int cur_obj = doc->pages_root_obj_num;
    int target = page_idx;
    int depth = 0;
    int64_t cur_kc = doc->page_count;

    while (cur_obj > 0) {
        if (depth > 16 || (depth >= 3 && doc->page_count > 4096 && cur_kc > (int64_t)doc->page_count - 128)) {
            /* Deep/degenerate page tree detected: build parallel index once */
            pthread_mutex_lock(&g_tree_build_mu);
            bool ok = bp_build_page_tree_index(doc);
            pthread_mutex_unlock(&g_tree_build_mu);
            if (!ok) return -1;
            return resolve_page_from_index(doc, arena, page_idx, out);
        }

        bp_val *node = bp_load_obj(doc, arena, cur_obj);
        if (!node || node->type != BP_VAL_DICT) return -1;

        double tmp_mb[4];
        if (bp_read_rect(doc, arena, bp_dict_get(node, "MediaBox"), tmp_mb)) {
            memcpy(inh_mb, tmp_mb, sizeof(inh_mb));
            has_inh_mb = true;
        }
        bp_val *rv = bp_dict_get_resolved(doc, arena, node, "Rotate");
        if (rv) inh_rot = (int)bp_val_int(rv, 0);
        bp_val *resv = bp_dict_get_resolved(doc, arena, node, "Resources");
        if (resv) inh_res = resv;

        bp_val *kids = bp_dict_get_resolved(doc, arena, node, "Kids");
        if (!kids || kids->type != BP_VAL_ARRAY) {
            /* Leaf /Page node */
            if (target != 0) return -1;
            out->page_obj_num = cur_obj;
            out->page_dict = node;
            out->resources = inh_res;
            if (has_inh_mb) {
                memcpy(out->media_box, inh_mb, sizeof(inh_mb));
            } else {
                out->media_box[0] = 0.0; out->media_box[1] = 0.0;
                out->media_box[2] = 612.0; out->media_box[3] = 792.0;
            }
            out->has_crop_box = bp_read_rect(doc, arena, bp_dict_get(node, "CropBox"), out->crop_box);
            bp_intersect_crop_box(out);
            out->user_unit = bp_val_num(bp_dict_get_resolved(doc, arena, node, "UserUnit"), 1.0);
            out->rotate = ((inh_rot % 360) + 360) % 360;
            return 0;
        }

        int next_obj = -1;
        int64_t next_kc = 0;
        for (int i = 0; i < kids->u.arr.len; i++) {
            bp_val *kref = kids->u.arr.items[i];
            if (!kref || kref->type != BP_VAL_REF) continue;
            int kobj = kref->u.ref.num;
            const bool cacheable = kid_cache && kobj > 0 && kobj < doc->xref_cap;
            uint32_t cv = cacheable ? pt_kid_cache_get(kid_cache, kobj) : 0u;
            if (cv == BP_PT_KID_LEAF) {
                if (target != 0) {
                    target -= 1;
                    continue;
                }
                /* This kid is the target page: reload its dict below exactly
                 * as an uncached lookup would. */
                cv = 0u;
            }
            if (cv >= BP_PT_KID_PAGES_BASE) {
                int64_t kc = (int64_t)(cv - BP_PT_KID_PAGES_BASE);
                if (target < kc) {
                    next_obj = kobj;
                    next_kc = kc;
                    break;
                }
                target -= (int)kc;
                continue;
            }
            bp_val *kdict = bp_load_obj(doc, arena, kobj);
            if (!kdict || kdict->type != BP_VAL_DICT) continue;

            bp_val *ktype = bp_dict_get(kdict, "Type");
            if (bp_val_is_name(ktype, "Pages") || bp_dict_get(kdict, "Kids") != NULL) {
                int64_t kc = bp_val_int(bp_dict_get_resolved(doc, arena, kdict, "Count"), 0);
                if (cacheable && kc >= 0 && kc <= (int64_t)(UINT32_MAX - BP_PT_KID_PAGES_BASE)) {
                    pt_kid_cache_set(kid_cache, kobj,
                                     (uint32_t)kc + BP_PT_KID_PAGES_BASE);
                }
                if (target < kc) {
                    next_obj = kobj;
                    next_kc = kc;
                    break;
                }
                target -= (int)kc;
            } else {
                if (cacheable) pt_kid_cache_set(kid_cache, kobj, BP_PT_KID_LEAF);
                if (target == 0) {
                    /* Found leaf /Page */
                    out->page_obj_num = kobj;
                    out->page_dict = kdict;

                    if (!bp_read_rect(doc, arena, bp_dict_get(kdict, "MediaBox"), out->media_box)) {
                        memcpy(out->media_box, inh_mb, sizeof(inh_mb));
                    }
                    out->has_crop_box = bp_read_rect(doc, arena, bp_dict_get(kdict, "CropBox"), out->crop_box);
                    bp_intersect_crop_box(out);
                    out->user_unit = bp_val_num(bp_dict_get_resolved(doc, arena, kdict, "UserUnit"), 1.0);
                    bp_val *prv = bp_dict_get_resolved(doc, arena, kdict, "Rotate");
                    int rot = prv ? (int)bp_val_int(prv, 0) : inh_rot;
                    out->rotate = ((rot % 360) + 360) % 360;
                    bp_val *pres = bp_dict_get_resolved(doc, arena, kdict, "Resources");
                    out->resources = pres ? pres : inh_res;
                    return 0;
                }
                target -= 1;
            }
        }
        if (next_obj < 0) return -1;
        cur_obj = next_obj;
        cur_kc = next_kc;
        depth++;
    }

    return -1;
}

int bp_page_info(bp_doc *doc, int page_idx, bp_page_box *out) {
    if (!doc || !out || page_idx < 0 || page_idx >= doc->page_count) return -1;
    bp_arena arena;
    bp_arena_init(&arena, 8192);
    bp_page_resolved pr;
    int rc = bp_resolve_page(doc, &arena, page_idx, &pr);
    if (rc == 0) {
        const double *box = pr.has_crop_box ? pr.crop_box : pr.media_box;
        out->x0 = box[0];
        out->y0 = box[1];
        out->x1 = box[2];
        out->y1 = box[3];
        out->user_unit = pr.user_unit;
        out->rotate = pr.rotate;
    }
    bp_arena_free(&arena);
    return rc;
}

/* ==================== PDF String -> UTF-8 Helper ==================== */

static void append_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp) {
    if (*len + 5 > *cap) {
        size_t nc = (*cap) ? (*cap) * 2 : 64;
        while (*len + 5 > nc) nc *= 2;
        char *nb = (char *)realloc(*buf, nc);
        if (!nb) return;
        *buf = nb;
        *cap = nc;
    }
    char *p = *buf + *len;
    if (cp < 0x80) {
        *p++ = (char)cp;
        *len += 1;
    } else if (cp < 0x800) {
        *p++ = (char)(0xC0 | (cp >> 6));
        *p++ = (char)(0x80 | (cp & 0x3F));
        *len += 2;
    } else if (cp < 0x10000) {
        *p++ = (char)(0xE0 | (cp >> 12));
        *p++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *p++ = (char)(0x80 | (cp & 0x3F));
        *len += 3;
    } else {
        *p++ = (char)(0xF0 | (cp >> 18));
        *p++ = (char)(0x80 | ((cp >> 12) & 0x3F));
        *p++ = (char)(0x80 | ((cp >> 6) & 0x3F));
        *p++ = (char)(0x80 | (cp & 0x3F));
        *len += 4;
    }
}

static char *pdf_string_to_utf8(const bp_val *v) {
    if (!v || v->type != BP_VAL_STR) return NULL;
    const uint8_t *s = (const uint8_t *)v->u.str.s;
    size_t slen = v->u.str.len;
    char *out = (char *)malloc(slen * 3 + 16);
    if (!out) return NULL;
    size_t olen = 0, ocap = slen * 3 + 16;

    if (slen >= 2 && s[0] == 0xFE && s[1] == 0xFF) {
        for (size_t i = 2; i + 1 < slen; i += 2) {
            uint32_t u = ((uint32_t)s[i] << 8) | s[i + 1];
            if (u >= 0xD800 && u <= 0xDBFF && i + 3 < slen) {
                uint32_t u2 = ((uint32_t)s[i + 2] << 8) | s[i + 3];
                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                    u = 0x10000 + (((u - 0xD800) << 10) | (u2 - 0xDC00));
                    i += 2;
                }
            }
            append_utf8(&out, &olen, &ocap, u);
        }
    } else if (slen >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) {
        size_t clen = slen - 3;
        memcpy(out, s + 3, clen);
        olen = clen;
    } else {
        static const uint16_t pdfdoc_80_9f[32] = {
            0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044,
            0x2039, 0x203A, 0x2212, 0x2030, 0x201E, 0x201C, 0x201D, 0x2018,
            0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141, 0x0152, 0x0160,
            0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E, 0xFFFD
        };
        for (size_t i = 0; i < slen; i++) {
            uint8_t c = s[i];
            uint32_t cp = (c >= 0x80 && c <= 0x9F) ? pdfdoc_80_9f[c - 0x80] : c;
            append_utf8(&out, &olen, &ocap, cp);
        }
    }
    out[olen] = '\0';
    return out;
}

/* ==================== Outlines & Annotations ==================== */

typedef struct outline_stack_item {
    int obj_num;
    int level;
} outline_stack_item;

static int find_page_idx_by_obj(bp_doc *doc, int page_obj_num) {
    if (page_obj_num <= 0) return -1;
    if (doc->tree_idx.built) {
        for (int i = 0; i < doc->tree_idx.count; i++) {
            if (doc->tree_idx.page_objs[i] == page_obj_num) return i;
        }
        return -1;
    }
    /* Walk up /Parent chain to compute page index quickly without full scan */
    bp_arena tmp;
    bp_arena_init(&tmp, 4096);
    int cur = page_obj_num;
    int idx = 0;
    for (int depth = 0; depth < 64; depth++) {
        bp_val *d = bp_load_obj(doc, &tmp, cur);
        if (!d || d->type != BP_VAL_DICT) { idx = -1; break; }
        bp_val *par_ref = bp_dict_get(d, "Parent");
        if (!par_ref || par_ref->type != BP_VAL_REF) break;
        int par_obj = par_ref->u.ref.num;
        bp_val *par = bp_load_obj(doc, &tmp, par_obj);
        bp_val *kids = bp_dict_get_resolved(doc, &tmp, par, "Kids");
        if (!kids || kids->type != BP_VAL_ARRAY) { idx = -1; break; }
        bool found = false;
        for (int i = 0; i < kids->u.arr.len; i++) {
            bp_val *kr = kids->u.arr.items[i];
            if (!kr || kr->type != BP_VAL_REF) continue;
            if (kr->u.ref.num == cur) { found = true; break; }
            bp_val *kd = bp_load_obj(doc, &tmp, kr->u.ref.num);
            if (kd && kd->type == BP_VAL_DICT && bp_dict_get(kd, "Kids") != NULL) {
                idx += (int)bp_val_int(bp_dict_get_resolved(doc, &tmp, kd, "Count"), 0);
            } else {
                idx += 1;
            }
        }
        if (!found) { idx = -1; break; }
        cur = par_obj;
    }
    bp_arena_free(&tmp);
    return idx;
}

int bp_get_outlines(bp_doc *doc, bp_outline_item **out_items, int *out_count, int max_items) {
    if (!doc || !out_items || !out_count) return -1;
    *out_items = NULL;
    *out_count = 0;
    if (doc->outlines_obj_num <= 0 || max_items <= 0) return 0;

    bp_arena tmp;
    bp_arena_init(&tmp, 16 * 1024);
    bp_val *root = bp_load_obj(doc, &tmp, doc->outlines_obj_num);
    if (!root || root->type != BP_VAL_DICT) {
        bp_arena_free(&tmp);
        return 0;
    }
    bp_val *first_ref = bp_dict_get(root, "First");
    if (!first_ref || first_ref->type != BP_VAL_REF) {
        bp_arena_free(&tmp);
        return 0;
    }

    int stack_cap = 256;
    outline_stack_item *stack = (outline_stack_item *)malloc((size_t)stack_cap * sizeof(outline_stack_item));
    int sp = 0;
    stack[sp++] = (outline_stack_item){first_ref->u.ref.num, 0};

    int res_cap = max_items < 256 ? max_items : 256;
    bp_outline_item *items = (bp_outline_item *)calloc((size_t)res_cap, sizeof(bp_outline_item));
    int count = 0;
    int ops = 0;

    while (sp > 0 && count < max_items && ops < max_items * 4 + 1024) {
        ops++;
        outline_stack_item cur = stack[--sp];
        if ((ops & 255) == 0) {
            bp_arena_free(&tmp);
            bp_arena_init(&tmp, 16 * 1024);
        }

        bp_val *item = bp_load_obj(doc, &tmp, cur.obj_num);
        if (!item || item->type != BP_VAL_DICT) continue;

        bp_val *title_v = bp_dict_get_resolved(doc, &tmp, item, "Title");
        char *title = pdf_string_to_utf8(title_v);
        if (!title) {
            title = (char *)malloc(1);
            if (title) title[0] = '\0';
        }

        int page_idx = -1;
        bp_val *dest = bp_dict_get_resolved(doc, &tmp, item, "Dest");
        if (!dest) {
            bp_val *act = bp_dict_get_resolved(doc, &tmp, item, "A");
            if (act && act->type == BP_VAL_DICT && bp_val_is_name(bp_dict_get(act, "S"), "GoTo")) {
                dest = bp_dict_get_resolved(doc, &tmp, act, "D");
            }
        }
        if (dest && dest->type == BP_VAL_ARRAY && dest->u.arr.len > 0 &&
            dest->u.arr.items[0] && dest->u.arr.items[0]->type == BP_VAL_REF) {
            page_idx = find_page_idx_by_obj(doc, dest->u.arr.items[0]->u.ref.num);
        }

        if (count == res_cap) {
            int nc = res_cap * 2;
            if (nc > max_items) nc = max_items;
            bp_outline_item *ni = (bp_outline_item *)realloc(items, (size_t)nc * sizeof(bp_outline_item));
            if (!ni) { free(title); break; }
            items = ni;
            res_cap = nc;
        }
        items[count].title = title;
        items[count].page_idx = page_idx;
        items[count].level = cur.level;
        count++;

        bp_val *next_ref = bp_dict_get(item, "Next");
        bp_val *child_ref = bp_dict_get(item, "First");
        if (next_ref && next_ref->type == BP_VAL_REF && next_ref->u.ref.num != cur.obj_num) {
            if (sp == stack_cap) {
                stack_cap *= 2;
                outline_stack_item *ns = (outline_stack_item *)realloc(stack, (size_t)stack_cap * sizeof(outline_stack_item));
                if (ns) stack = ns;
            }
            if (sp < stack_cap) stack[sp++] = (outline_stack_item){next_ref->u.ref.num, cur.level};
        }
        if (child_ref && child_ref->type == BP_VAL_REF && child_ref->u.ref.num != cur.obj_num) {
            if (sp == stack_cap) {
                stack_cap *= 2;
                outline_stack_item *ns = (outline_stack_item *)realloc(stack, (size_t)stack_cap * sizeof(outline_stack_item));
                if (ns) stack = ns;
            }
            if (sp < stack_cap) stack[sp++] = (outline_stack_item){child_ref->u.ref.num, cur.level + 1};
        }
    }

    free(stack);
    bp_arena_free(&tmp);
    *out_items = items;
    *out_count = count;
    return 0;
}

void bp_free_outlines(bp_outline_item *items, int count) {
    if (!items) return;
    for (int i = 0; i < count; i++) {
        free(items[i].title);
    }
    free(items);
}

static void normalize_annot_rect(const double box[4], int rotate, const double r[4],
                                 double *ox0, double *oy0, double *ox1, double *oy1) {
    double bw = box[2] - box[0];
    double bh = box[3] - box[1];
    if (fabs(bw) < 1e-9) bw = 1.0;
    if (fabs(bh) < 1e-9) bh = 1.0;

    double xs[2] = {(r[0] - box[0]) / bw, (r[2] - box[0]) / bw};
    double ys[2] = {(box[3] - r[1]) / bh, (box[3] - r[3]) / bh};
    double tx[2], ty[2];

    for (int i = 0; i < 2; i++) {
        switch (rotate) {
            case 90:
                tx[i] = 1.0 - ys[i];
                ty[i] = xs[i];
                break;
            case 180:
                tx[i] = 1.0 - xs[i];
                ty[i] = 1.0 - ys[i];
                break;
            case 270:
                tx[i] = ys[i];
                ty[i] = 1.0 - xs[i];
                break;
            default:
                tx[i] = xs[i];
                ty[i] = ys[i];
                break;
        }
    }
    *ox0 = bp_clampd(tx[0] < tx[1] ? tx[0] : tx[1], 0.0, 1.0);
    *ox1 = bp_clampd(tx[0] > tx[1] ? tx[0] : tx[1], 0.0, 1.0);
    *oy0 = bp_clampd(ty[0] < ty[1] ? ty[0] : ty[1], 0.0, 1.0);
    *oy1 = bp_clampd(ty[0] > ty[1] ? ty[0] : ty[1], 0.0, 1.0);
}

int bp_get_annotations(bp_doc *doc, int page_idx, bp_annot **out_annots, int *out_count) {
    if (!doc || !out_annots || !out_count || page_idx < 0 || page_idx >= doc->page_count) return -1;
    *out_annots = NULL;
    *out_count = 0;

    bp_arena arena;
    bp_arena_init(&arena, 16 * 1024);
    bp_page_resolved pr;
    if (bp_resolve_page(doc, &arena, page_idx, &pr) != 0) {
        bp_arena_free(&arena);
        return -1;
    }

    bp_val *annots_arr = bp_dict_get_resolved(doc, &arena, pr.page_dict, "Annots");
    if (!annots_arr || annots_arr->type != BP_VAL_ARRAY || annots_arr->u.arr.len <= 0) {
        bp_arena_free(&arena);
        return 0;
    }

    const double *box = pr.has_crop_box ? pr.crop_box : pr.media_box;
    int n = annots_arr->u.arr.len;
    bp_annot *res = (bp_annot *)calloc((size_t)n, sizeof(bp_annot));
    if (!res) {
        bp_arena_free(&arena);
        return -1;
    }

    int count = 0;
    for (int i = 0; i < n; i++) {
        bp_val *ad = bp_resolve(doc, &arena, annots_arr->u.arr.items[i]);
        if (!ad || ad->type != BP_VAL_DICT) continue;

        bp_val *sub = bp_dict_get_resolved(doc, &arena, ad, "Subtype");
        if (sub && sub->type == BP_VAL_NAME) {
            res[count].subtype = (char *)malloc(sub->u.str.len + 1);
            if (res[count].subtype) memcpy(res[count].subtype, sub->u.str.s, sub->u.str.len + 1);
        }
        res[count].author = pdf_string_to_utf8(bp_dict_get_resolved(doc, &arena, ad, "T"));
        res[count].contents = pdf_string_to_utf8(bp_dict_get_resolved(doc, &arena, ad, "Contents"));

        double rect[4] = {0, 0, 0, 0};
        if (bp_read_rect(doc, &arena, bp_dict_get(ad, "Rect"), rect)) {
            normalize_annot_rect(box, pr.rotate, rect,
                                 &res[count].x0, &res[count].y0,
                                 &res[count].x1, &res[count].y1);
        }

        res[count].color[0] = 1.0f;
        res[count].color[1] = 1.0f;
        res[count].color[2] = 0.0f;
        bp_val *col = bp_dict_get_resolved(doc, &arena, ad, "C");
        if (col && col->type == BP_VAL_ARRAY) {
            if (col->u.arr.len == 3) {
                for (int k = 0; k < 3; k++) {
                    res[count].color[k] = (float)bp_clampd(bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[k]), 0.0), 0.0, 1.0);
                }
            } else if (col->u.arr.len == 1) {
                float g = (float)bp_clampd(bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[0]), 0.0), 0.0, 1.0);
                res[count].color[0] = res[count].color[1] = res[count].color[2] = g;
            } else if (col->u.arr.len == 4) {
                double c = bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[0]), 0.0);
                double m = bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[1]), 0.0);
                double y = bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[2]), 0.0);
                double k = bp_val_num(bp_resolve(doc, &arena, col->u.arr.items[3]), 0.0);
                res[count].color[0] = (float)bp_clampd((1.0 - c) * (1.0 - k), 0.0, 1.0);
                res[count].color[1] = (float)bp_clampd((1.0 - m) * (1.0 - k), 0.0, 1.0);
                res[count].color[2] = (float)bp_clampd((1.0 - y) * (1.0 - k), 0.0, 1.0);
            }
        }
        count++;
    }

    bp_arena_free(&arena);
    *out_annots = res;
    *out_count = count;
    return 0;
}

void bp_free_annotations(bp_annot *annots, int count) {
    if (!annots) return;
    for (int i = 0; i < count; i++) {
        free(annots[i].subtype);
        free(annots[i].author);
        free(annots[i].contents);
    }
    free(annots);
}
