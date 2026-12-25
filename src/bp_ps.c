/* SPDX-License-Identifier: AGPL-3.0-only */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "bp_internal.h"
#include "bp_pool.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#if defined(__FMA__) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#endif
#if defined(__x86_64__) && (defined(__linux__) || defined(_WIN32)) && defined(__AVX2__)
#ifdef _WIN32
#define BP_SYSV_ABI __attribute__((sysv_abi))
#else
#include <sys/mman.h>
#define BP_SYSV_ABI
#endif
#include <cpuid.h>
#define BP_PS_HAVE_JIT 1
#define BP_PS_HAVE_JIT_X64 1
#define BP_PS_HAVE_JIT_A64 0
static bool bp_cpu_has_avx2(void) {
    unsigned int eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
    unsigned int xcr0_lo = 0, xcr0_hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
    if ((xcr0_lo & 6u) != 6u) return false;
    if (__get_cpuid_max(0, NULL) < 7) return false;
    __cpuid_count(7, 0, eax, ebx, ecx, edx);
    return (ebx & (1u << 5)) != 0;
}
#elif defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__)) && !defined(__ANDROID__)
#include <sys/mman.h>
#ifdef __APPLE__
#include <libkern/OSCacheControl.h>
#endif
#define BP_SYSV_ABI
#define BP_PS_HAVE_JIT 1
#define BP_PS_HAVE_JIT_X64 0
#define BP_PS_HAVE_JIT_A64 1
#else
#define BP_PS_HAVE_JIT 0
#define BP_PS_HAVE_JIT_X64 0
#define BP_PS_HAVE_JIT_A64 0
#endif

#if defined(__GNUC__) || defined(__clang__)
typedef double v4d __attribute__((vector_size(32)));
#endif

/* =========================================================================
 * Constants & Limits
 * ========================================================================= */

#define BP_PS_STACK_MAX    256
#define BP_PS_IR_REGS_MAX  512
#define BP_PS_SLOT_MAX     64
#define BP_PS_DEG_TO_RAD   (M_PI / 180.0)
#define BP_PS_RAD_TO_DEG   (180.0 / M_PI)

/* =========================================================================
 * Function Representation
 * ========================================================================= */

typedef enum bp_func_kind {
    BP_FUNC_IDENTITY = 0,
    BP_FUNC_TYPE0,
    BP_FUNC_TYPE2,
    BP_FUNC_TYPE3,
    BP_FUNC_TYPE4
} bp_func_kind;

/* Forward declaration for Type 4 bytecode */
typedef struct bp_ps_prog bp_ps_prog;

struct bp_ps_func {
    bp_func_kind kind;
    int n_in;
    int n_out;
    double *domain;     /* 2 * n_in */
    double *range;      /* 2 * n_out, or NULL if absent */
    union {
        struct {
            int *size;          /* n_in */
            size_t *stride;     /* n_in */
            int bits_per_sample;
            double *encode;     /* 2 * n_in */
            double *decode;     /* 2 * n_out */
            uint8_t *samples;
            size_t samples_len;
        } t0;
        struct {
            double *c0;         /* n_out */
            double *c1;         /* n_out */
            double exponent;
        } t2;
        struct {
            int k;
            bp_ps_func **funcs; /* k */
            double *bounds;     /* k - 1 */
            double *encode;     /* 2 * k */
        } t3;
        struct {
            bp_ps_prog *prog;
        } t4;
    } u;
};

/* =========================================================================
 * Type 4 PostScript AST
 * ========================================================================= */

typedef enum ps_op_id {
    PS_OP_ABS = 0,
    PS_OP_ADD,
    PS_OP_ATAN,
    PS_OP_CEILING,
    PS_OP_COS,
    PS_OP_CVI,
    PS_OP_CVR,
    PS_OP_DIV,
    PS_OP_EXP,
    PS_OP_FLOOR,
    PS_OP_IDIV,
    PS_OP_LN,
    PS_OP_LOG,
    PS_OP_MOD,
    PS_OP_MUL,
    PS_OP_NEG,
    PS_OP_ROUND,
    PS_OP_SIN,
    PS_OP_SQRT,
    PS_OP_SUB,
    PS_OP_TRUNCATE,
    PS_OP_AND,
    PS_OP_BITSHIFT,
    PS_OP_EQ,
    PS_OP_GE,
    PS_OP_GT,
    PS_OP_LE,
    PS_OP_LT,
    PS_OP_NE,
    PS_OP_NOT,
    PS_OP_OR,
    PS_OP_XOR,
    PS_OP_IF,
    PS_OP_IFELSE,
    PS_OP_COPY,
    PS_OP_DUP,
    PS_OP_EXCH,
    PS_OP_INDEX,
    PS_OP_POP,
    PS_OP_ROLL,
    PS_OP_COUNT
} ps_op_id;

typedef enum ps_ast_kind {
    PS_AST_NUM = 0,
    PS_AST_BOOL,
    PS_AST_OP,
    PS_AST_PROC
} ps_ast_kind;

#define PS_REP_PAIR_BIT 0x80000000u

typedef struct ps_ast_node ps_ast_node;
struct ps_ast_node {
    ps_ast_kind kind;
    uint32_t rep_extra; /* Extra identical consecutive { body } if repetitions folded at parse time (bit 31 = 2-block pair) */
    union {
        double num;
        int bval;
        ps_op_id op;
        struct {
            ps_ast_node *items;
            int len;
        } proc;
    } u;
};

typedef struct ps_ast_chunk {
    struct ps_ast_chunk *next;
    int used;
    int cap;
    ps_ast_node data[];
} ps_ast_chunk;

typedef struct ps_ast_arena {
    ps_ast_chunk *head;
} ps_ast_arena;

typedef struct ps_ast_scratch {
    ps_ast_node *items;
    int len;
    int cap;
} ps_ast_scratch;

static void ps_ast_arena_free(ps_ast_arena *a) {
    ps_ast_chunk *c = a->head;
    while (c) {
        ps_ast_chunk *next = c->next;
        free(c);
        c = next;
    }
    a->head = NULL;
}

static ps_ast_node *ps_ast_arena_alloc(ps_ast_arena *a, int count) {
    if (count <= 0) return NULL;
    ps_ast_chunk *c = a->head;
    if (!c || c->used + count > c->cap) {
        int cap = (count > 16384) ? count : 16384;
        ps_ast_chunk *nc = (ps_ast_chunk *)malloc(sizeof(ps_ast_chunk) + (size_t)cap * sizeof(ps_ast_node));
        if (!nc) return NULL;
        nc->next = c;
        nc->used = 0;
        nc->cap = cap;
        a->head = nc;
        c = nc;
    }
    ps_ast_node *p = &c->data[c->used];
    c->used += count;
    return p;
}

static inline bool ps_scr_push(ps_ast_scratch *s, ps_ast_node node) {
    if (s->len >= s->cap) {
        int ncap = s->cap ? s->cap * 2 : 1024;
        ps_ast_node *ni = (ps_ast_node *)realloc(s->items, (size_t)ncap * sizeof(ps_ast_node));
        if (!ni) return false;
        s->items = ni;
        s->cap = ncap;
    }
    s->items[s->len++] = node;
    return true;
}

/* Character classification table: 1 = ws, 2 = delim */
static const uint8_t ps_char_cls[256] = {
    [0]=1, ['\t']=1, ['\n']=1, ['\f']=1, ['\r']=1, [' ']=1,
    ['{']=2, ['}']=2, ['[']=2, [']']=2, ['(']=2, [')']=2,
    ['<']=2, ['>']=2, ['/']=2, ['%']=2
};

static inline bool ps_is_delim(uint8_t c) { return ps_char_cls[c] == 2; }

static inline bool ps_lookup_op(const char *tok, size_t len, ps_op_id *out_op, bool *out_is_bool, int *out_bval) {
    *out_is_bool = false;
    *out_bval = 0;
    switch (len) {
        case 2:
            switch (tok[0]) {
                case 'e': if (tok[1] == 'q') { *out_op = PS_OP_EQ; return true; } break;
                case 'g':
                    if (tok[1] == 'e') { *out_op = PS_OP_GE; return true; }
                    if (tok[1] == 't') { *out_op = PS_OP_GT; return true; }
                    break;
                case 'i': if (tok[1] == 'f') { *out_op = PS_OP_IF; return true; } break;
                case 'l':
                    if (tok[1] == 'e') { *out_op = PS_OP_LE; return true; }
                    if (tok[1] == 'n') { *out_op = PS_OP_LN; return true; }
                    if (tok[1] == 't') { *out_op = PS_OP_LT; return true; }
                    break;
                case 'n': if (tok[1] == 'e') { *out_op = PS_OP_NE; return true; } break;
                case 'o': if (tok[1] == 'r') { *out_op = PS_OP_OR; return true; } break;
            }
            return false;
        case 3:
            switch (tok[0]) {
                case 'a':
                    if (tok[1] == 'b' && tok[2] == 's') { *out_op = PS_OP_ABS; return true; }
                    if (tok[1] == 'd' && tok[2] == 'd') { *out_op = PS_OP_ADD; return true; }
                    if (tok[1] == 'n' && tok[2] == 'd') { *out_op = PS_OP_AND; return true; }
                    break;
                case 'c':
                    if (tok[1] == 'o' && tok[2] == 's') { *out_op = PS_OP_COS; return true; }
                    if (tok[1] == 'v' && tok[2] == 'i') { *out_op = PS_OP_CVI; return true; }
                    if (tok[1] == 'v' && tok[2] == 'r') { *out_op = PS_OP_CVR; return true; }
                    break;
                case 'd':
                    if (tok[1] == 'i' && tok[2] == 'v') { *out_op = PS_OP_DIV; return true; }
                    if (tok[1] == 'u' && tok[2] == 'p') { *out_op = PS_OP_DUP; return true; }
                    break;
                case 'e': if (tok[1] == 'x' && tok[2] == 'p') { *out_op = PS_OP_EXP; return true; } break;
                case 'l': if (tok[1] == 'o' && tok[2] == 'g') { *out_op = PS_OP_LOG; return true; } break;
                case 'm':
                    if (tok[1] == 'o' && tok[2] == 'd') { *out_op = PS_OP_MOD; return true; }
                    if (tok[1] == 'u' && tok[2] == 'l') { *out_op = PS_OP_MUL; return true; }
                    break;
                case 'n':
                    if (tok[1] == 'e' && tok[2] == 'g') { *out_op = PS_OP_NEG; return true; }
                    if (tok[1] == 'o' && tok[2] == 't') { *out_op = PS_OP_NOT; return true; }
                    break;
                case 'p': if (tok[1] == 'o' && tok[2] == 'p') { *out_op = PS_OP_POP; return true; } break;
                case 's':
                    if (tok[1] == 'i' && tok[2] == 'n') { *out_op = PS_OP_SIN; return true; }
                    if (tok[1] == 'u' && tok[2] == 'b') { *out_op = PS_OP_SUB; return true; }
                    break;
                case 'x': if (tok[1] == 'o' && tok[2] == 'r') { *out_op = PS_OP_XOR; return true; } break;
            }
            return false;
        case 4:
            if (memcmp(tok, "exch", 4) == 0) { *out_op = PS_OP_EXCH; return true; }
            if (memcmp(tok, "copy", 4) == 0) { *out_op = PS_OP_COPY; return true; }
            if (memcmp(tok, "roll", 4) == 0) { *out_op = PS_OP_ROLL; return true; }
            if (memcmp(tok, "atan", 4) == 0) { *out_op = PS_OP_ATAN; return true; }
            if (memcmp(tok, "idiv", 4) == 0) { *out_op = PS_OP_IDIV; return true; }
            if (memcmp(tok, "sqrt", 4) == 0) { *out_op = PS_OP_SQRT; return true; }
            if (memcmp(tok, "true", 4) == 0) { *out_is_bool = true; *out_bval = 1; return true; }
            return false;
        case 5:
            if (memcmp(tok, "index", 5) == 0) { *out_op = PS_OP_INDEX; return true; }
            if (memcmp(tok, "floor", 5) == 0) { *out_op = PS_OP_FLOOR; return true; }
            if (memcmp(tok, "round", 5) == 0) { *out_op = PS_OP_ROUND; return true; }
            if (memcmp(tok, "false", 5) == 0) { *out_is_bool = true; *out_bval = 0; return true; }
            return false;
        case 6:
            if (memcmp(tok, "ifelse", 6) == 0) { *out_op = PS_OP_IFELSE; return true; }
            return false;
        case 7:
            if (memcmp(tok, "ceiling", 7) == 0) { *out_op = PS_OP_CEILING; return true; }
            return false;
        case 8:
            if (memcmp(tok, "truncate", 8) == 0) { *out_op = PS_OP_TRUNCATE; return true; }
            if (memcmp(tok, "bitshift", 8) == 0) { *out_op = PS_OP_BITSHIFT; return true; }
            return false;
        default:
            return false;
    }
}

static bool ps_try_parse_number(const char *tok, size_t len, double *out) {
    if (len == 0 || len > 127) return false;
    uint8_t c0 = (uint8_t)tok[0];
    if (len == 1) {
        if (c0 >= '0' && c0 <= '9') { *out = (double)(c0 - '0'); return true; }
        return false;
    }
    if (len == 2) {
        uint8_t c1 = (uint8_t)tok[1];
        if (c0 >= '0' && c0 <= '9' && c1 >= '0' && c1 <= '9') {
            *out = (double)((c0 - '0') * 10 + (c1 - '0'));
            return true;
        }
        if (c0 == '-' && c1 >= '0' && c1 <= '9') {
            *out = -(double)(c1 - '0');
            return true;
        }
    }
    if (!((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.')) return false;

    const char *p = tok;
    const char *end_tok = tok + len;
    bool neg = false;
    if (*p == '-') { neg = true; p++; }
    else if (*p == '+') { p++; }
    uint64_t mant = 0;
    int idig = 0;
    while (p < end_tok && *p >= '0' && *p <= '9') {
        if (idig < 18) mant = mant * 10u + (uint64_t)(unsigned)(*p - '0');
        idig++;
        p++;
    }
    if (p == end_tok && idig > 0 && idig <= 15) {
        *out = neg ? -(double)mant : (double)mant;
        return true;
    }
    if (p < end_tok && *p == '#' && !neg && idig > 0 && tok[0] != '+') {
        if (mant < 2 || mant > 36 || p + 1 >= end_tok) return false;
        uint64_t base = mant;
        uint64_t val = 0;
        for (p++; p < end_tok; p++) {
            int d = -1;
            if (*p >= '0' && *p <= '9') d = *p - '0';
            else if (*p >= 'a' && *p <= 'z') d = 10 + (*p - 'a');
            else if (*p >= 'A' && *p <= 'Z') d = 10 + (*p - 'A');
            if (d < 0 || (uint64_t)d >= base) return false;
            val = val * base + (uint64_t)d;
        }
        *out = (double)val;
        return true;
    }
    bool has_digit = (idig > 0);
    int fdig = 0;
    if (p < end_tok && *p == '.') {
        p++;
        while (p < end_tok && *p >= '0' && *p <= '9') {
            has_digit = true;
            if (idig + fdig < 15) mant = mant * 10u + (uint64_t)(unsigned)(*p - '0');
            fdig++;
            p++;
        }
    }
    if (!has_digit) return false;
    if (p == end_tok && idig + fdig <= 15 && fdig <= 10) {
        static const double k_pow10[11] = {
            1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10
        };
        double v = (double)mant / k_pow10[fdig];
        *out = neg ? -v : v;
        return true;
    }
    if (p < end_tok && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end_tok && (*p == '+' || *p == '-')) p++;
        bool exp_digit = false;
        while (p < end_tok && *p >= '0' && *p <= '9') { exp_digit = true; p++; }
        if (!exp_digit) return false;
    }
    if (p != end_tok) return false;

    char buf[128];
    memcpy(buf, tok, len);
    buf[len] = '\0';
    char *end = NULL;
    *out = strtod(buf, &end);
    return end == buf + len;
}

static inline void ps_skip_ws_comments(const uint8_t *src, size_t len, size_t *pos) {
    size_t p = *pos;
    while (p < len) {
        uint8_t c = src[p];
        if (ps_char_cls[c] == 1) {
            p++;
        } else if (c == '%') {
            p++;
            while (p < len && src[p] != '\n' && src[p] != '\r') p++;
        } else {
            break;
        }
    }
    *pos = p;
}

typedef struct ps_proc_intern {
    uint64_t hash;
    size_t off;
    size_t len;
    ps_ast_node node;
} ps_proc_intern;

/* Word-at-a-time hash for the proc-body intern cache (any deterministic hash
 * works here; equality is always checked by memcmp). */
static inline uint64_t ps_fnv1a(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL ^ (uint64_t)n;
    size_t i = 0;
    while (i + 8 <= n) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h ^= w;
        h *= 1099511628211ULL;
        h ^= h >> 29;
        i += 8;
    }
    while (i < n) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
        i++;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h ? h : 1ULL;
}

/* Finds the '}' matching an already consumed '{'. Common case is a flat body
 * with no nested braces and no comments; memchr locates the '}' with wide
 * loads and two more calls prove the flat case before falling back. */
static bool ps_scan_matching_brace(const uint8_t *src, size_t len, size_t start, size_t *out_end) {
    if (start <= len) {
        const uint8_t *base = src + start;
        size_t rem = len - start;
        const uint8_t *q = (const uint8_t *)memchr(base, '}', rem);
        if (q) {
            size_t span = (size_t)(q - base);
            if (!memchr(base, '{', span) && !memchr(base, '%', span)) {
                *out_end = start + span;
                return true;
            }
        } else {
            return false;
        }
    }
    int depth = 1;
    size_t p = start;
    while (p < len) {
        uint8_t c = src[p++];
        if (c == '{') {
            depth++;
        } else if (c == '}') {
            if (--depth == 0) {
                *out_end = p - 1;
                return true;
            }
        } else if (c == '%') {
            while (p < len && src[p] != '\n' && src[p] != '\r') p++;
        }
    }
    return false;
}

static bool ps_parse_proc(const uint8_t *src, size_t len, size_t *pos, ps_ast_node *out_proc,
                          ps_ast_arena *arena, ps_ast_scratch *scr, int depth) {
    if (depth > 64) return false;
    memset(out_proc, 0, sizeof(*out_proc));
    out_proc->kind = PS_AST_PROC;
    int base = scr->len;
    size_t prev_if_end = 0;
    size_t prev2_if_end = 0;
    int procs_since_if = 0;
    int prev_procs_since_if = 0;
    bool prev_if_had_rep = false;
    ps_proc_intern intern_tab[256];
    if (depth == 0) memset(intern_tab, 0, sizeof(intern_tab));

    while (*pos < len) {
        size_t pos_cur = *pos;
        if (pos_cur < len && src[pos_cur] == ' ') {
            pos_cur++;
            while (pos_cur < len && src[pos_cur] == ' ') pos_cur++;
            *pos = pos_cur;
        }
        if (pos_cur >= len || ps_char_cls[src[pos_cur]] == 1 || src[pos_cur] == '%') {
            ps_skip_ws_comments(src, len, pos);
        }
        if (*pos >= len) {
            scr->len = base;
            return false;
        }
        uint8_t c = src[*pos];
        if (c == '}') {
            (*pos)++;
            int count = scr->len - base;
            if (count > 0) {
                if (depth == 0 && base == 0) {
                    /* Transfer scratch buffer directly as root proc items to avoid
                     * duplicating a large top-level AST into the arena. */
                    ps_ast_node *shrunk = (ps_ast_node *)realloc(scr->items, (size_t)count * sizeof(ps_ast_node));
                    out_proc->u.proc.items = shrunk ? shrunk : scr->items;
                    out_proc->u.proc.len = count;
                    scr->items = NULL;
                    scr->len = 0;
                    scr->cap = 0;
                    return true;
                }
                ps_ast_node *items = ps_ast_arena_alloc(arena, count);
                if (!items) { scr->len = base; return false; }
                memcpy(items, scr->items + base, (size_t)count * sizeof(ps_ast_node));
                out_proc->u.proc.items = items;
                out_proc->u.proc.len = count;
            }
            scr->len = base;
            return true;
        }
        if (c == '{') {
            (*pos)++;
            ps_ast_node sub;
            bool interned = false;
            size_t body_start = *pos;
            size_t body_end = 0;
            uint64_t bh = 0;
            if (depth == 0 && ps_scan_matching_brace(src, len, body_start, &body_end)) {
                size_t blen = body_end - body_start;
                if (blen <= 4096u) {
                    bh = ps_fnv1a(src + body_start, blen);
                    ps_proc_intern *e = &intern_tab[bh & 255u];
                    if (e->hash == bh && e->len == blen &&
                        memcmp(src + body_start, src + e->off, blen) == 0) {
                        sub = e->node;
                        *pos = body_end + 1u;
                        interned = true;
                    }
                }
            }
            if (!interned) {
                if (!ps_parse_proc(src, len, pos, &sub, arena, scr, depth + 1)) {
                    scr->len = base;
                    return false;
                }
                if (depth == 0 && bh != 0) {
                    ps_proc_intern *e = &intern_tab[bh & 255u];
                    e->hash = bh;
                    e->off = body_start;
                    e->len = body_end - body_start;
                    e->node = sub;
                }
            }
            if (!ps_scr_push(scr, sub)) {
                scr->len = base;
                return false;
            }
            procs_since_if++;
            continue;
        }
        if (ps_is_delim(c)) {
            (*pos)++;
            continue;
        }
        size_t start = *pos;
        size_t p = start + 1;
        while (p < len && ps_char_cls[src[p]] == 0) p++;
        *pos = p;
        size_t tlen = p - start;
        const char *tok = (const char *)(src + start);

        ps_ast_node item;
        item.rep_extra = 0;
        double num = 0.0;
        ps_op_id op;
        bool is_bool = false;
        int bval = 0;
        if (tlen == 1 && c >= '0' && c <= '9') {
            item.kind = PS_AST_NUM;
            item.u.num = (double)(c - '0');
        } else if (((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') &&
                   ps_try_parse_number(tok, tlen, &num)) {
            item.kind = PS_AST_NUM;
            item.u.num = num;
        } else if (ps_lookup_op(tok, tlen, &op, &is_bool, &bval)) {
            if (is_bool) {
                item.kind = PS_AST_BOOL;
                item.u.bval = bval;
            } else {
                item.kind = PS_AST_OP;
                item.u.op = op;
                if (depth == 0 && op == PS_OP_IF) {
                    uint32_t extra = 0;
                    if (prev_if_end > 0 && procs_since_if == 1 &&
                        scr->len > base && scr->items[scr->len - 1].kind == PS_AST_PROC) {
                        size_t blk_start = prev_if_end;
                        ps_skip_ws_comments(src, len, &blk_start);
                        size_t blk_end = *pos;
                        if (blk_end > blk_start) {
                            size_t blk_len = blk_end - blk_start;
                            while (extra < 0x7FFFFFFEu) {
                                size_t np = *pos;
                                ps_skip_ws_comments(src, len, &np);
                                if (np + blk_len <= len &&
                                    memcmp(src + np, src + blk_start, blk_len) == 0 &&
                                    (np + blk_len == len || ps_char_cls[src[np + blk_len]] != 0)) {
                                    extra++;
                                    *pos = np + blk_len;
                                } else {
                                    break;
                                }
                            }
                            item.rep_extra = extra;
                        }
                    }
                    if (extra == 0 && !prev_if_had_rep && prev2_if_end > 0 &&
                        procs_since_if == 1 && prev_procs_since_if == 1 &&
                        scr->len > base && scr->items[scr->len - 1].kind == PS_AST_PROC) {
                        size_t pair_start = prev2_if_end;
                        ps_skip_ws_comments(src, len, &pair_start);
                        size_t pair_end = *pos;
                        if (pair_end > pair_start) {
                            size_t pair_len = pair_end - pair_start;
                            size_t save_pos = *pos;
                            uint32_t pextra = 0;
                            while (pextra < 0x7FFFFFFEu) {
                                size_t np = *pos;
                                ps_skip_ws_comments(src, len, &np);
                                if (np + pair_len <= len &&
                                    memcmp(src + np, src + pair_start, pair_len) == 0 &&
                                    (np + pair_len == len || ps_char_cls[src[np + pair_len]] != 0)) {
                                    pextra++;
                                    *pos = np + pair_len;
                                } else {
                                    break;
                                }
                            }
                            if (pextra >= 4) {
                                item.rep_extra = PS_REP_PAIR_BIT | pextra;
                            } else {
                                *pos = save_pos;
                            }
                        }
                    }
                    prev2_if_end = prev_if_end;
                    prev_if_end = *pos;
                    prev_procs_since_if = procs_since_if;
                    procs_since_if = 0;
                    prev_if_had_rep = (item.rep_extra != 0);
                } else if (depth == 0 && op == PS_OP_IFELSE) {
                    prev_if_end = 0;
                    prev2_if_end = 0;
                    procs_since_if = 0;
                    prev_procs_since_if = 0;
                    prev_if_had_rep = false;
                }
            }
        } else {
            scr->len = base;
            return false;
        }
        if (!ps_scr_push(scr, item)) {
            scr->len = base;
            return false;
        }
    }

    scr->len = base;
    return false;
}

static bool ps_parse_program(const uint8_t *src, size_t len, ps_ast_node *root,
                             ps_ast_arena *arena, ps_ast_scratch *scr) {
    size_t pos = 0;
    ps_skip_ws_comments(src, len, &pos);
    if (pos >= len || src[pos] != '{') return false;
    pos++;
    return ps_parse_proc(src, len, &pos, root, arena, scr, 0);
}

/* =========================================================================
 * Canonical Symbolic Expression DAG (Hash-Consed)
 * ========================================================================= */

typedef enum dag_op {
    DAG_CONST = 0,
    DAG_SLOT,       /* a = slot index from entry top-of-stack (0 = top) */
    DAG_NEG,
    DAG_ABS,
    DAG_SQRT,
    DAG_SIN,
    DAG_COS,
    DAG_EXP,
    DAG_LN,
    DAG_LOG,
    DAG_FLOOR,
    DAG_CEIL,
    DAG_ROUND,
    DAG_TRUNC,
    DAG_CVI,
    DAG_ADD,        /* commutative */
    DAG_MUL,        /* commutative */
    DAG_DIV,
    DAG_IDIV,
    DAG_MOD,
    DAG_ATAN,
    DAG_EQ,         /* commutative, is_bool = 1 */
    DAG_LT,         /* is_bool = 1 */
    DAG_LNOT,       /* is_bool = 1 */
    DAG_LAND,       /* commutative, is_bool = 1 */
    DAG_LOR,        /* commutative, is_bool = 1 */
    DAG_LXOR,       /* commutative, is_bool = 1 */
    DAG_BNOT,
    DAG_BAND,       /* commutative */
    DAG_BOR,        /* commutative */
    DAG_BXOR,       /* commutative */
    DAG_BITSHIFT,
    DAG_SELECT      /* c ? a : b */
} dag_op;

typedef struct dag_node {
    dag_op op;
    bool is_bool;
    uint16_t max_slot;
    double cval;
    int a;
    int b;
    int c;
    uint64_t hash;
} dag_node;

typedef struct sym_dag {
    dag_node *nodes;
    int len;
    int cap;
    int *ht;        /* Open-addressing hash table: stores node_idx + 1 (0 = empty) */
    int ht_cap;     /* Power of 2 */
    int slot_ids[16];
    bool allow_neg_add_dist; /* safe when program has no exp/atan signed-zero observer */
} sym_dag;

static inline uint64_t hash_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t dag_compute_hash(const dag_node *n) {
    uint64_t h = ((uint64_t)n->op * 0x9e3779b97f4a7c15ULL) ^ (uint64_t)n->is_bool;
    if (n->op == DAG_CONST) {
        uint64_t bits = 0;
        double v = (n->cval == 0.0) ? 0.0 : n->cval;
        memcpy(&bits, &v, 8);
        h ^= bits * 0xbf58476d1ce4e5b9ULL;
    } else {
        h ^= (uint64_t)(uint32_t)n->a * 0x517cc1b727220a95ULL;
        h ^= (uint64_t)(uint32_t)n->b * 0x2545F4914F6CDD1DULL;
        h ^= (uint64_t)(uint32_t)n->c * 0x94d049bb133111ebULL;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    return h ^ (h >> 31);
}

static void dag_init(sym_dag *d) {
    memset(d, 0, sizeof(*d));
    for (int i = 0; i < 16; i++) d->slot_ids[i] = -1;
}

static void dag_free(sym_dag *d) {
    free(d->nodes);
    free(d->ht);
    memset(d, 0, sizeof(*d));
}

static bool dag_rehash(sym_dag *d, int new_cap) {
    int *nht = (int *)calloc((size_t)new_cap, sizeof(int));
    if (!nht) return false;
    int mask = new_cap - 1;
    for (int i = 0; i < d->len; i++) {
        uint64_t h = d->nodes[i].hash;
        int idx = (int)(h & (uint64_t)mask);
        while (nht[idx] != 0) {
            idx = (idx + 1) & mask;
        }
        nht[idx] = i + 1;
    }
    free(d->ht);
    d->ht = nht;
    d->ht_cap = new_cap;
    return true;
}

static int dag_intern(sym_dag *d, dag_node n) {
    if (n.op == DAG_CONST && n.cval == 0.0) n.cval = 0.0;
    n.hash = dag_compute_hash(&n);

    if (d->ht_cap == 0) {
        if (!dag_rehash(d, 256)) return -1;
    } else if ((d->len + 1) * 2 >= d->ht_cap) {
        if (!dag_rehash(d, d->ht_cap * 2)) return -1;
    }

    int mask = d->ht_cap - 1;
    int idx = (int)(n.hash & (uint64_t)mask);
    while (d->ht[idx] != 0) {
        int id = d->ht[idx] - 1;
        const dag_node *e = &d->nodes[id];
        if (e->hash == n.hash && e->op == n.op && e->is_bool == n.is_bool) {
            if (n.op == DAG_CONST) {
                uint64_t b1 = 0, b2 = 0;
                memcpy(&b1, &e->cval, 8);
                memcpy(&b2, &n.cval, 8);
                if (b1 == b2) return id;
            } else if (e->a == n.a && e->b == n.b && e->c == n.c) {
                return id;
            }
        }
        idx = (idx + 1) & mask;
    }

    if (d->len >= d->cap) {
        int ncap = d->cap ? d->cap * 2 : 128;
        dag_node *nn = (dag_node *)realloc(d->nodes, (size_t)ncap * sizeof(dag_node));
        if (!nn) return -1;
        d->nodes = nn;
        d->cap = ncap;
    }
    if (n.op == DAG_CONST) {
        n.max_slot = 0;
    } else if (n.op == DAG_SLOT) {
        n.max_slot = (uint16_t)(n.a + 1);
    } else {
        uint16_t ms = (n.a >= 0) ? d->nodes[n.a].max_slot : 0;
        if (n.op >= DAG_ADD && n.op <= DAG_SELECT && n.b >= 0 && d->nodes[n.b].max_slot > ms) {
            ms = d->nodes[n.b].max_slot;
        }
        if (n.op == DAG_SELECT && n.c >= 0 && d->nodes[n.c].max_slot > ms) {
            ms = d->nodes[n.c].max_slot;
        }
        n.max_slot = ms;
    }
    int id = d->len++;
    d->nodes[id] = n;
    d->ht[idx] = id + 1;
    return id;
}

static int dag_const(sym_dag *d, double v, bool is_bool) {
    dag_node n = {DAG_CONST, is_bool, 0, (v == 0.0) ? 0.0 : v, 0, 0, 0, 0};
    return dag_intern(d, n);
}

static inline int dag_slot(sym_dag *d, int slot) {
    if (slot >= 0 && slot < 16 && d->slot_ids[slot] >= 0) return d->slot_ids[slot];
    dag_node n = {DAG_SLOT, false, 0, 0.0, slot, 0, 0, 0};
    int id = dag_intern(d, n);
    if (id >= 0 && slot >= 0 && slot < 16) d->slot_ids[slot] = id;
    return id;
}

static double ps_round_val(double x) {
    return floor(x + 0.5);
}

static double ps_atan_deg(double num, double den) {
    double deg = atan2(num, den) * BP_PS_RAD_TO_DEG;
    if (deg < 0.0) deg += 360.0;
    if (deg >= 360.0) deg -= 360.0;
    return deg;
}

static double ps_bitshift_val(double a, double b) {
    uint32_t ua = (uint32_t)(int32_t)a;
    int sh = (int)b;
    uint32_t res = 0;
    if (sh >= 0) {
        if (sh < 32) res = ua << sh;
    } else {
        int rsh = -sh;
        if (rsh < 32) res = ua >> rsh;
    }
    return (double)(int32_t)res;
}

static int dag_make_unary(sym_dag *d, dag_op op, int a);
static int dag_make_binary(sym_dag *d, dag_op op, int a, int b);

static int dag_make_unary(sym_dag *d, dag_op op, int a) {
    if (a < 0) return -1;
    const dag_node *na = &d->nodes[a];
    if (na->op == DAG_CONST) {
        double v = na->cval;
        switch (op) {
            case DAG_NEG:   return dag_const(d, -v, false);
            case DAG_ABS:   return dag_const(d, fabs(v), false);
            case DAG_SQRT:  return dag_const(d, v >= 0.0 ? sqrt(v) : 0.0, false);
            case DAG_SIN:   return dag_const(d, sin(v * BP_PS_DEG_TO_RAD), false);
            case DAG_COS:   return dag_const(d, cos(v * BP_PS_DEG_TO_RAD), false);
            case DAG_LN:    return dag_const(d, v > 0.0 ? log(v) : 0.0, false);
            case DAG_LOG:   return dag_const(d, v > 0.0 ? log10(v) : 0.0, false);
            case DAG_FLOOR: return dag_const(d, floor(v), false);
            case DAG_CEIL:  return dag_const(d, ceil(v), false);
            case DAG_ROUND: return dag_const(d, ps_round_val(v), false);
            case DAG_TRUNC: return dag_const(d, trunc(v), false);
            case DAG_CVI:   return dag_const(d, (double)(int64_t)v, false);
            case DAG_LNOT:  return dag_const(d, (v == 0.0) ? 1.0 : 0.0, true);
            case DAG_BNOT:  return dag_const(d, (double)(~(int32_t)v), false);
            default: break;
        }
    }

    if (op == DAG_NEG) {
        if (na->op == DAG_NEG) return na->a;
        if (d->allow_neg_add_dist && na->op == DAG_ADD) {
            return dag_make_binary(d, DAG_ADD,
                dag_make_unary(d, DAG_NEG, na->a),
                dag_make_unary(d, DAG_NEG, na->b));
        }
        if (na->op == DAG_MUL && d->nodes[na->a].op == DAG_CONST) {
            return dag_make_binary(d, DAG_MUL, dag_const(d, -d->nodes[na->a].cval, false), na->b);
        }
        if (na->op == DAG_MUL && d->nodes[na->b].op == DAG_CONST) {
            return dag_make_binary(d, DAG_MUL, na->a, dag_const(d, -d->nodes[na->b].cval, false));
        }
    }
    if (op == DAG_ABS) {
        if (na->op == DAG_NEG) return dag_make_unary(d, DAG_ABS, na->a);
        if (na->op == DAG_ABS) return a;
        /* Canonicalize abs(u - v) == abs(v - u) so swapped differences share one node. */
        if (na->op == DAG_ADD) {
            const dag_node *la = &d->nodes[na->a], *lb = &d->nodes[na->b];
            if (la->op == DAG_NEG && lb->op != DAG_NEG && la->a < na->b) {
                return dag_make_unary(d, DAG_ABS, dag_make_binary(d, DAG_ADD, la->a, dag_make_unary(d, DAG_NEG, na->b)));
            }
            if (lb->op == DAG_NEG && la->op != DAG_NEG && lb->a < na->a) {
                return dag_make_unary(d, DAG_ABS, dag_make_binary(d, DAG_ADD, lb->a, dag_make_unary(d, DAG_NEG, na->a)));
            }
        }
    }
    if (op == DAG_LNOT) {
        if (na->op == DAG_LNOT) return na->a;
        /* De Morgan: not(or(not(X), not(Y))) -> and(X, Y) */
        if (na->op == DAG_LOR && d->nodes[na->a].op == DAG_LNOT && d->nodes[na->b].op == DAG_LNOT) {
            return dag_make_binary(d, DAG_LAND, d->nodes[na->a].a, d->nodes[na->b].a);
        }
        if (na->op == DAG_LAND && d->nodes[na->a].op == DAG_LNOT && d->nodes[na->b].op == DAG_LNOT) {
            return dag_make_binary(d, DAG_LOR, d->nodes[na->a].a, d->nodes[na->b].a);
        }
    }

    bool is_bool = (op == DAG_LNOT);
    dag_node n = {op, is_bool, 0, 0.0, a, 0, 0, 0};
    return dag_intern(d, n);
}

static bool is_exact_pow2(double v) {
    if (v <= 0.0 || !isfinite(v)) return false;
    int exp = 0;
    return frexp(v, &exp) == 0.5;
}

static bool dag_is_pow2_mul(const sym_dag *d, int id, int *const_id, int *other_id) {
    const dag_node *n = &d->nodes[id];
    if (n->op != DAG_MUL) return false;
    if (d->nodes[n->a].op == DAG_CONST && is_exact_pow2(d->nodes[n->a].cval)) {
        *const_id = n->a; *other_id = n->b; return true;
    }
    if (d->nodes[n->b].op == DAG_CONST && is_exact_pow2(d->nodes[n->b].cval)) {
        *const_id = n->b; *other_id = n->a; return true;
    }
    return false;
}

static int dag_make_binary(sym_dag *d, dag_op op, int a, int b) {
    if (a < 0 || b < 0) return -1;
    const dag_node *na = &d->nodes[a];
    const dag_node *nb = &d->nodes[b];

    if (na->op == DAG_CONST && nb->op == DAG_CONST) {
        double va = na->cval, vb = nb->cval;
        switch (op) {
            case DAG_ADD:      return dag_const(d, va + vb, false);
            case DAG_MUL:      return dag_const(d, va * vb, false);
            case DAG_DIV:      return dag_const(d, vb != 0.0 ? va / vb : 0.0, false);
            case DAG_IDIV:     return dag_const(d, (int64_t)vb != 0 ? (double)((int64_t)va / (int64_t)vb) : 0.0, false);
            case DAG_MOD:      return dag_const(d, (int64_t)vb != 0 ? (double)((int64_t)va % (int64_t)vb) : 0.0, false);
            case DAG_EXP:      return dag_const(d, pow(va, vb), false);
            case DAG_ATAN:     return dag_const(d, ps_atan_deg(va, vb), false);
            case DAG_EQ:       return dag_const(d, va == vb ? 1.0 : 0.0, true);
            case DAG_LT:       return dag_const(d, va < vb ? 1.0 : 0.0, true);
            case DAG_LAND:     return dag_const(d, (va != 0.0 && vb != 0.0) ? 1.0 : 0.0, true);
            case DAG_LOR:      return dag_const(d, (va != 0.0 || vb != 0.0) ? 1.0 : 0.0, true);
            case DAG_LXOR:     return dag_const(d, ((va != 0.0) != (vb != 0.0)) ? 1.0 : 0.0, true);
            case DAG_BAND:     return dag_const(d, (double)((int32_t)va & (int32_t)vb), false);
            case DAG_BOR:      return dag_const(d, (double)((int32_t)va | (int32_t)vb), false);
            case DAG_BXOR:     return dag_const(d, (double)((int32_t)va ^ (int32_t)vb), false);
            case DAG_BITSHIFT: return dag_const(d, ps_bitshift_val(va, vb), false);
            default: break;
        }
    }

    switch (op) {
        case DAG_ADD:
            if (na->op == DAG_CONST && na->cval == 0.0) return b;
            if (nb->op == DAG_CONST && nb->cval == 0.0) return a;
            if (a == b) return dag_make_binary(d, DAG_MUL, dag_const(d, 2.0, false), a);
            if (na->op == DAG_NEG && na->a == b) return dag_const(d, 0.0, false);
            if (nb->op == DAG_NEG && nb->a == a) return dag_const(d, 0.0, false);
            break;
        case DAG_MUL:
            if ((na->op == DAG_CONST && na->cval == 0.0) || (nb->op == DAG_CONST && nb->cval == 0.0)) {
                return dag_const(d, 0.0, false);
            }
            if (na->op == DAG_CONST && na->cval == 1.0) return b;
            if (nb->op == DAG_CONST && nb->cval == 1.0) return a;
            if (na->op == DAG_CONST && na->cval == -1.0) return dag_make_unary(d, DAG_NEG, b);
            if (nb->op == DAG_CONST && nb->cval == -1.0) return dag_make_unary(d, DAG_NEG, a);
            if (na->op == DAG_NEG && nb->op == DAG_NEG) {
                return dag_make_binary(d, DAG_MUL, na->a, nb->a);
            }
            if (na->op == DAG_NEG && nb->op == DAG_CONST) {
                return dag_make_binary(d, DAG_MUL, na->a, dag_const(d, -nb->cval, false));
            }
            if (nb->op == DAG_NEG && na->op == DAG_CONST) {
                return dag_make_binary(d, DAG_MUL, nb->a, dag_const(d, -na->cval, false));
            }
            /* Pull exact power-of-2 constants outward so (2*x)*y == 2*(x*y) */
            {
                int ca = -1, oa = -1, cb = -1, ob = -1;
                bool pa = dag_is_pow2_mul(d, a, &ca, &oa);
                bool pb = dag_is_pow2_mul(d, b, &cb, &ob);
                if (na->op == DAG_CONST && is_exact_pow2(na->cval) && pb) {
                    return dag_make_binary(d, DAG_MUL, dag_const(d, na->cval * d->nodes[cb].cval, false), ob);
                }
                if (nb->op == DAG_CONST && is_exact_pow2(nb->cval) && pa) {
                    return dag_make_binary(d, DAG_MUL, dag_const(d, nb->cval * d->nodes[ca].cval, false), oa);
                }
                if (pa && pb) {
                    return dag_make_binary(d, DAG_MUL, dag_const(d, d->nodes[ca].cval * d->nodes[cb].cval, false),
                                           dag_make_binary(d, DAG_MUL, oa, ob));
                }
                if (pa && nb->op != DAG_CONST) {
                    return dag_make_binary(d, DAG_MUL, ca, dag_make_binary(d, DAG_MUL, oa, b));
                }
                if (pb && na->op != DAG_CONST) {
                    return dag_make_binary(d, DAG_MUL, cb, dag_make_binary(d, DAG_MUL, a, ob));
                }
            }
            break;
        case DAG_DIV:
            if (nb->op == DAG_CONST) {
                double c = nb->cval;
                if (c == 1.0) return a;
                if (c == -1.0) return dag_make_unary(d, DAG_NEG, a);
                if (c == 2.0 || c == 4.0 || c == 8.0 || c == 16.0 || c == 0.5 || c == 0.25) {
                    return dag_make_binary(d, DAG_MUL, a, dag_const(d, 1.0 / c, false));
                }
            }
            break;
        case DAG_EQ:
            if (a == b) return dag_const(d, 1.0, true);
            break;
        case DAG_LT:
            if (a == b) return dag_const(d, 0.0, true);
            break;
        case DAG_LAND:
            if (na->op == DAG_CONST) return (na->cval != 0.0) ? b : dag_const(d, 0.0, true);
            if (nb->op == DAG_CONST) return (nb->cval != 0.0) ? a : dag_const(d, 0.0, true);
            if (a == b) return a;
            if ((na->op == DAG_LNOT && na->a == b) || (nb->op == DAG_LNOT && nb->a == a)) {
                return dag_const(d, 0.0, true);
            }
            break;
        case DAG_LOR:
            if (na->op == DAG_CONST) return (na->cval != 0.0) ? dag_const(d, 1.0, true) : b;
            if (nb->op == DAG_CONST) return (nb->cval != 0.0) ? dag_const(d, 1.0, true) : a;
            if (a == b) return a;
            if ((na->op == DAG_LNOT && na->a == b) || (nb->op == DAG_LNOT && nb->a == a)) {
                return dag_const(d, 1.0, true);
            }
            break;
        case DAG_LXOR:
            if (na->op == DAG_CONST) return (na->cval != 0.0) ? dag_make_unary(d, DAG_LNOT, b) : b;
            if (nb->op == DAG_CONST) return (nb->cval != 0.0) ? dag_make_unary(d, DAG_LNOT, a) : a;
            if (a == b) return dag_const(d, 0.0, true);
            break;
        default:
            break;
    }

    bool commutative = (op == DAG_ADD || op == DAG_MUL || op == DAG_EQ ||
                        op == DAG_LAND || op == DAG_LOR || op == DAG_LXOR ||
                        op == DAG_BAND || op == DAG_BOR || op == DAG_BXOR);
    if (commutative && a > b) {
        int tmp = a; a = b; b = tmp;
    }

    bool is_bool = (op == DAG_EQ || op == DAG_LT || op == DAG_LAND || op == DAG_LOR || op == DAG_LXOR);
    dag_node n = {op, is_bool, 0, 0.0, a, b, 0, 0};
    return dag_intern(d, n);
}

static int dag_make_select(sym_dag *d, int cond, int tval, int fval) {
    if (cond < 0 || tval < 0 || fval < 0) return -1;
    if (d->nodes[cond].op == DAG_CONST) {
        return (d->nodes[cond].cval != 0.0) ? tval : fval;
    }
    if (tval == fval) return tval;
    if (d->nodes[cond].op == DAG_LNOT) {
        cond = d->nodes[cond].a;
        int tmp = tval; tval = fval; fval = tmp;
    }
    bool is_bool = d->nodes[tval].is_bool && d->nodes[fval].is_bool;
    dag_node n = {DAG_SELECT, is_bool, 0, 0.0, cond, tval, fval, 0};
    return dag_intern(d, n);
}

/* =========================================================================
 * Symbolic Stack Execution
 * ========================================================================= */

typedef struct sym_state {
    sym_dag *dag;
    int stk[BP_PS_STACK_MAX];
    int sp;
    int base_depth;     /* Number of initial S[0..base_depth-1] slots materialized */
} sym_state;

static void sym_init(sym_state *st, sym_dag *dag, int initial_depth) {
    st->dag = dag;
    st->base_depth = initial_depth;
    st->sp = initial_depth;
    for (int i = 0; i < initial_depth; i++) {
        st->stk[i] = dag_slot(dag, initial_depth - 1 - i);
    }
}

static bool sym_ensure(sym_state *st, int need_sp) {
    if (need_sp <= st->sp) return true;
    int add = need_sp - st->sp;
    if (st->sp + add > BP_PS_STACK_MAX) return false;
    memmove(st->stk + add, st->stk, (size_t)st->sp * sizeof(int));
    for (int i = 0; i < add; i++) {
        st->stk[i] = dag_slot(st->dag, st->base_depth + add - 1 - i);
    }
    st->base_depth += add;
    st->sp += add;
    return true;
}

static bool sym_sync_base(sym_state *st, int target_base) {
    if (target_base <= st->base_depth) return true;
    int add = target_base - st->base_depth;
    if (st->sp + add > BP_PS_STACK_MAX) return false;
    memmove(st->stk + add, st->stk, (size_t)st->sp * sizeof(int));
    for (int i = 0; i < add; i++) {
        st->stk[i] = dag_slot(st->dag, st->base_depth + add - 1 - i);
    }
    st->base_depth = target_base;
    st->sp += add;
    return true;
}

static bool sym_exec_items(sym_state *st, const ps_ast_node *items, int len, int depth) {
    if (depth > 32) return false;
    for (int i = 0; i < len; i++) {
        const ps_ast_node *it = &items[i];
        if (it->kind == PS_AST_NUM) {
            if (st->sp >= BP_PS_STACK_MAX) return false;
            st->stk[st->sp++] = dag_const(st->dag, it->u.num, false);
            continue;
        }
        if (it->kind == PS_AST_BOOL) {
            if (st->sp >= BP_PS_STACK_MAX) return false;
            st->stk[st->sp++] = dag_const(st->dag, it->u.bval ? 1.0 : 0.0, true);
            continue;
        }
        if (it->kind == PS_AST_PROC) {
            if (i + 1 < len && items[i + 1].kind == PS_AST_OP && items[i + 1].u.op == PS_OP_IF) {
                if (!sym_ensure(st, 1)) return false;
                int cond = st->stk[--st->sp];
                sym_state saved = *st;
                if (!sym_exec_items(st, it->u.proc.items, it->u.proc.len, depth + 1)) return false;
                if (st->base_depth > saved.base_depth) {
                    if (!sym_sync_base(&saved, st->base_depth)) return false;
                }
                if (st->sp != saved.sp) return false;
                for (int k = 0; k < st->sp; k++) {
                    st->stk[k] = dag_make_select(st->dag, cond, st->stk[k], saved.stk[k]);
                    if (st->stk[k] < 0) return false;
                }
                i++; /* consume IF */
                continue;
            }
            if (i + 2 < len && items[i + 1].kind == PS_AST_PROC &&
                items[i + 2].kind == PS_AST_OP && items[i + 2].u.op == PS_OP_IFELSE) {
                if (!sym_ensure(st, 1)) return false;
                int cond = st->stk[--st->sp];
                sym_state t_st = *st;
                sym_state f_st = *st;
                if (!sym_exec_items(&t_st, it->u.proc.items, it->u.proc.len, depth + 1)) return false;
                if (!sym_exec_items(&f_st, items[i + 1].u.proc.items, items[i + 1].u.proc.len, depth + 1)) return false;
                int max_base = (t_st.base_depth > f_st.base_depth) ? t_st.base_depth : f_st.base_depth;
                if (!sym_sync_base(&t_st, max_base)) return false;
                if (!sym_sync_base(&f_st, max_base)) return false;
                if (t_st.sp != f_st.sp) return false;
                st->base_depth = max_base;
                st->sp = t_st.sp;
                for (int k = 0; k < st->sp; k++) {
                    st->stk[k] = dag_make_select(st->dag, cond, t_st.stk[k], f_st.stk[k]);
                    if (st->stk[k] < 0) return false;
                }
                i += 2; /* consume false_proc and IFELSE */
                continue;
            }
            return false;
        }

        ps_op_id op = it->u.op;
        switch (op) {
            case PS_OP_POP:
                if (!sym_ensure(st, 1)) return false;
                st->sp--;
                break;
            case PS_OP_DUP:
                if (!sym_ensure(st, 1) || st->sp >= BP_PS_STACK_MAX) return false;
                st->stk[st->sp] = st->stk[st->sp - 1];
                st->sp++;
                break;
            case PS_OP_EXCH: {
                if (!sym_ensure(st, 2)) return false;
                int tmp = st->stk[st->sp - 1];
                st->stk[st->sp - 1] = st->stk[st->sp - 2];
                st->stk[st->sp - 2] = tmp;
                break;
            }
            case PS_OP_INDEX: {
                if (!sym_ensure(st, 1)) return false;
                int n_id = st->stk[--st->sp];
                if (st->dag->nodes[n_id].op != DAG_CONST) return false;
                int n = (int)st->dag->nodes[n_id].cval;
                if (n < 0 || n >= BP_PS_STACK_MAX - 1) return false;
                if (!sym_ensure(st, n + 1) || st->sp >= BP_PS_STACK_MAX) return false;
                st->stk[st->sp] = st->stk[st->sp - 1 - n];
                st->sp++;
                break;
            }
            case PS_OP_COPY: {
                if (!sym_ensure(st, 1)) return false;
                int n_id = st->stk[--st->sp];
                if (st->dag->nodes[n_id].op != DAG_CONST) return false;
                int n = (int)st->dag->nodes[n_id].cval;
                if (n < 0 || n > BP_PS_STACK_MAX / 2) return false;
                if (!sym_ensure(st, n) || st->sp + n > BP_PS_STACK_MAX) return false;
                for (int k = 0; k < n; k++) {
                    st->stk[st->sp + k] = st->stk[st->sp - n + k];
                }
                st->sp += n;
                break;
            }
            case PS_OP_ROLL: {
                if (!sym_ensure(st, 2)) return false;
                int j_id = st->stk[--st->sp];
                int n_id = st->stk[--st->sp];
                if (st->dag->nodes[n_id].op != DAG_CONST || st->dag->nodes[j_id].op != DAG_CONST) return false;
                int n = (int)st->dag->nodes[n_id].cval;
                int j = (int)st->dag->nodes[j_id].cval;
                if (n < 0 || n > BP_PS_STACK_MAX) return false;
                if (n <= 1) break;
                if (!sym_ensure(st, n)) return false;
                int k = ((j % n) + n) % n;
                if (k == 0) break;
                int tmp[BP_PS_STACK_MAX];
                int start = st->sp - n;
                for (int p = 0; p < n; p++) {
                    tmp[(p + k) % n] = st->stk[start + p];
                }
                memcpy(st->stk + start, tmp, (size_t)n * sizeof(int));
                break;
            }
            /* Unary */
            case PS_OP_ABS:
            case PS_OP_CEILING:
            case PS_OP_COS:
            case PS_OP_CVI:
            case PS_OP_CVR:
            case PS_OP_FLOOR:
            case PS_OP_LN:
            case PS_OP_LOG:
            case PS_OP_NEG:
            case PS_OP_ROUND:
            case PS_OP_SIN:
            case PS_OP_SQRT:
            case PS_OP_TRUNCATE:
            case PS_OP_NOT: {
                if (!sym_ensure(st, 1)) return false;
                int a = st->stk[--st->sp];
                int res = -1;
                if (op == PS_OP_CVR) {
                    res = a;
                } else if (op == PS_OP_NOT) {
                    res = dag_make_unary(st->dag, st->dag->nodes[a].is_bool ? DAG_LNOT : DAG_BNOT, a);
                } else {
                    dag_op dop = DAG_ABS;
                    switch (op) {
                        case PS_OP_ABS:      dop = DAG_ABS; break;
                        case PS_OP_CEILING:  dop = DAG_CEIL; break;
                        case PS_OP_COS:      dop = DAG_COS; break;
                        case PS_OP_CVI:      dop = DAG_CVI; break;
                        case PS_OP_FLOOR:    dop = DAG_FLOOR; break;
                        case PS_OP_LN:       dop = DAG_LN; break;
                        case PS_OP_LOG:      dop = DAG_LOG; break;
                        case PS_OP_NEG:      dop = DAG_NEG; break;
                        case PS_OP_ROUND:    dop = DAG_ROUND; break;
                        case PS_OP_SIN:      dop = DAG_SIN; break;
                        case PS_OP_SQRT:     dop = DAG_SQRT; break;
                        case PS_OP_TRUNCATE: dop = DAG_TRUNC; break;
                        default: break;
                    }
                    res = dag_make_unary(st->dag, dop, a);
                }
                if (res < 0) return false;
                st->stk[st->sp++] = res;
                break;
            }
            /* Binary */
            case PS_OP_ADD:
            case PS_OP_SUB:
            case PS_OP_MUL:
            case PS_OP_DIV:
            case PS_OP_IDIV:
            case PS_OP_MOD:
            case PS_OP_EXP:
            case PS_OP_ATAN:
            case PS_OP_EQ:
            case PS_OP_NE:
            case PS_OP_LT:
            case PS_OP_LE:
            case PS_OP_GT:
            case PS_OP_GE:
            case PS_OP_AND:
            case PS_OP_OR:
            case PS_OP_XOR:
            case PS_OP_BITSHIFT: {
                if (!sym_ensure(st, 2)) return false;
                int b = st->stk[--st->sp];
                int a = st->stk[--st->sp];
                int res = -1;
                switch (op) {
                    case PS_OP_ADD:      res = dag_make_binary(st->dag, DAG_ADD, a, b); break;
                    case PS_OP_SUB:      res = dag_make_binary(st->dag, DAG_ADD, a, dag_make_unary(st->dag, DAG_NEG, b)); break;
                    case PS_OP_MUL:      res = dag_make_binary(st->dag, DAG_MUL, a, b); break;
                    case PS_OP_DIV:      res = dag_make_binary(st->dag, DAG_DIV, a, b); break;
                    case PS_OP_IDIV:     res = dag_make_binary(st->dag, DAG_IDIV, a, b); break;
                    case PS_OP_MOD:      res = dag_make_binary(st->dag, DAG_MOD, a, b); break;
                    case PS_OP_EXP:      res = dag_make_binary(st->dag, DAG_EXP, a, b); break;
                    case PS_OP_ATAN:     res = dag_make_binary(st->dag, DAG_ATAN, a, b); break;
                    case PS_OP_EQ:       res = dag_make_binary(st->dag, DAG_EQ, a, b); break;
                    case PS_OP_NE:       res = dag_make_unary(st->dag, DAG_LNOT, dag_make_binary(st->dag, DAG_EQ, a, b)); break;
                    case PS_OP_LT:       res = dag_make_binary(st->dag, DAG_LT, a, b); break;
                    case PS_OP_GT:       res = dag_make_binary(st->dag, DAG_LT, b, a); break;
                    case PS_OP_LE:       res = dag_make_unary(st->dag, DAG_LNOT, dag_make_binary(st->dag, DAG_LT, b, a)); break;
                    case PS_OP_GE:       res = dag_make_unary(st->dag, DAG_LNOT, dag_make_binary(st->dag, DAG_LT, a, b)); break;
                    case PS_OP_BITSHIFT: res = dag_make_binary(st->dag, DAG_BITSHIFT, a, b); break;
                    case PS_OP_AND:
                        res = dag_make_binary(st->dag, (st->dag->nodes[a].is_bool && st->dag->nodes[b].is_bool) ? DAG_LAND : DAG_BAND, a, b);
                        break;
                    case PS_OP_OR:
                        res = dag_make_binary(st->dag, (st->dag->nodes[a].is_bool && st->dag->nodes[b].is_bool) ? DAG_LOR : DAG_BOR, a, b);
                        break;
                    case PS_OP_XOR:
                        res = dag_make_binary(st->dag, (st->dag->nodes[a].is_bool && st->dag->nodes[b].is_bool) ? DAG_LXOR : DAG_BXOR, a, b);
                        break;
                    default: break;
                }
                if (res < 0) return false;
                st->stk[st->sp++] = res;
                break;
            }
            default:
                return false;
        }
    }
    return true;
}

typedef struct if_summary {
    int cond_expr;
    int K;
    int out_exprs[BP_PS_SLOT_MAX];
    int max_slot_read;
    uint64_t fingerprint;
} if_summary;

static bool try_summarize_if(sym_dag *dag,
                             const ps_ast_node *cond_items, int cond_len,
                             const ps_ast_node *body_items, int body_len,
                             if_summary *out) {
    if (cond_len <= 0) return false;
    /* 1. Symbolically execute cond_items */
    sym_state cst;
    sym_init(&cst, dag, 8);
    if (!sym_exec_items(&cst, cond_items, cond_len, 0)) return false;
    if (cst.sp != cst.base_depth + 1) return false;
    /* Verify underlying stack slots are completely unchanged */
    for (int i = 0; i < cst.base_depth; i++) {
        int expected = dag_slot(dag, cst.base_depth - 1 - i);
        if (cst.stk[i] != expected) return false;
    }
    int cond_expr = cst.stk[cst.sp - 1];

    /* 2. Symbolically execute body_items */
    sym_state bst;
    sym_init(&bst, dag, 8);
    if (!sym_exec_items(&bst, body_items, body_len, 0)) return false;
    if (bst.sp != bst.base_depth) return false;

    /* Find minimal modified top-of-stack depth K */
    int K = 0;
    for (int j = 0; j < bst.base_depth; j++) {
        int expected = dag_slot(dag, j);
        int actual = bst.stk[bst.sp - 1 - j];
        if (actual != expected) K = j + 1;
    }
    if (K > BP_PS_SLOT_MAX) return false;

    out->cond_expr = cond_expr;
    out->K = K;
    for (int j = 0; j < K; j++) {
        out->out_exprs[j] = bst.stk[bst.sp - 1 - j];
    }

    int max_slot = K;
    if ((int)dag->nodes[cond_expr].max_slot > max_slot) max_slot = dag->nodes[cond_expr].max_slot;
    for (int j = 0; j < K; j++) {
        if ((int)dag->nodes[out->out_exprs[j]].max_slot > max_slot) {
            max_slot = dag->nodes[out->out_exprs[j]].max_slot;
        }
    }
    if (max_slot > BP_PS_SLOT_MAX) return false;
    out->max_slot_read = max_slot;

    uint64_t fp = hash_mix64((uint64_t)K * 0x9e3779b97f4a7c15ULL ^ (uint64_t)(uint32_t)cond_expr);
    for (int j = 0; j < K; j++) {
        fp = hash_mix64(fp ^ (uint64_t)(uint32_t)out->out_exprs[j]);
    }
    out->fingerprint = fp;
    return true;
}

static bool summaries_equal(const if_summary *a, const if_summary *b) {
    if (a->fingerprint != b->fingerprint || a->K != b->K || a->cond_expr != b->cond_expr) return false;
    for (int j = 0; j < a->K; j++) {
        if (a->out_exprs[j] != b->out_exprs[j]) return false;
    }
    return true;
}

/* =========================================================================
 * Bytecode + 3-Address Register-IR
 * ========================================================================= */

typedef enum ir_op {
    IR_NEG = 0, IR_ABS, IR_SQRT, IR_SIN, IR_COS, IR_EXP, IR_LN, IR_LOG,
    IR_FLOOR, IR_CEIL, IR_ROUND, IR_TRUNC, IR_CVI,
    IR_ADD, IR_SUB, IR_MUL, IR_DIV, IR_IDIV, IR_MOD, IR_ATAN,
    IR_EQ, IR_LT, IR_LNOT, IR_LAND, IR_LOR, IR_LXOR,
    IR_BNOT, IR_BAND, IR_BOR, IR_BXOR, IR_BITSHIFT,
    IR_SELECT, IR_FMA
} ir_op;

typedef struct ir_insn {
    ir_op op;
    uint16_t dst;
    uint16_t a;
    uint16_t b;
    uint16_t c;
} ir_insn;

#if defined(__GNUC__) || defined(__clang__)
#if BP_PS_HAVE_JIT_X64
typedef void (BP_SYSV_ABI *bp_jit_repeat4_fn)(v4d *reg, v4d *out_slots, const void *ri);
#elif BP_PS_HAVE_JIT_A64
typedef void (*bp_jit_repeat2_fn)(double (*reg2)[2], double (*out2)[2], const void *ri);
#else
typedef void (*bp_jit_repeat4_fn)(v4d *reg, v4d *out_slots, const void *ri);
#endif
#endif

typedef struct repeat_if_info {
    uint64_t repeat_count;
    int R;              /* Total entry stack slots read/written */
    int K;              /* Modified top-of-stack slots */
    int n_consts;
    double *consts;
    ir_insn *insns;
    int n_cond_insns;
    int n_insns;
    int cond_reg;
    int out_regs[BP_PS_SLOT_MAX];
    bool out_is_bool[BP_PS_SLOT_MAX];
    int n_cnt;
    int cnt_slots[BP_PS_SLOT_MAX];
    double cnt_deltas[BP_PS_SLOT_MAX];
    int n_nc;
    int nc_slots[BP_PS_SLOT_MAX];
    int total_regs;
#if defined(__GNUC__) || defined(__clang__)
#if BP_PS_HAVE_JIT_A64
    bp_jit_repeat2_fn jit_fn;
#else
    bp_jit_repeat4_fn jit_fn;
#endif
#endif
    void *jit_mem;
    size_t jit_size;
    int esc_cache;      /* 0 = unknown, 1 = not escape shape, 2 = escape shape */
    int pair_qkind;     /* 0 = unknown, -1 = not quadratic pair, >0 = qkind */
} repeat_if_info;

typedef enum bc_op {
    BC_PUSH_NUM = 0,
    BC_PUSH_BOOL,
    BC_OP,
    BC_JZ,
    BC_JMP,
    BC_REPEAT_IF, BC_REPEAT_PAIR,
    BC_ADD_K,
    BC_SUB_K,
    BC_RSUB_K,
    BC_MUL_K,
    BC_DIV_K,
    BC_DUP_MUL,
    BC_INDEX_K,
    BC_COPY_K,
    BC_ROLL_K,
    BC_LT_K,
    BC_LE_K,
    BC_GT_K,
    BC_GE_K,
    BC_EQ_K,
    BC_NE_K,
    BC_JZ_LT_K,
    BC_JZ_LE_K,
    BC_JZ_GT_K,
    BC_JZ_GE_K,
    BC_OP_COUNT
} bc_op;

typedef struct bc_insn {
    uint8_t kind;
    uint8_t flat_op; /* Precomputed single-level dispatch opcode for VM */
    uint16_t _pad;
    int aux; /* jump target for fused compare-and-branch superinstructions */
    union {
        double num;
        int bval;
        ps_op_id op;
        int target;
        int repeat_idx;
    } u;
} bc_insn;

typedef struct bp_canon_p1 {
    uint32_t d, nseg;
    uint32_t A0, B0, E0, C0, D0, F0;
    uint32_t al, ga, la, mu;
    float *fsteps;
    size_t nfsteps;
} bp_canon_p1;

struct bp_ps_prog {
    bc_insn *code;
    int code_len;
    int code_cap;
    repeat_if_info *repeats;
    int repeats_len;
    int repeats_cap;
    int *bias, *coef, steps, divisor, resume;
    uint8_t *step_xor;          /* per-step flag: 1 = xor with a instead of add */
    int divisor2, phase2_start; /* optional second modulus phase (e.g. 3251 -> 4096) */
    float *bias_f;              /* pre-centered float32 bias for d <= 8100 */
    int steps_bmin, steps_bmax, has_linear, has_xor;
    bp_canon_p1 *canon_p1;      /* canonical quadratic chain for Phase 1 over odd prime Z/pZ */
    void *psf;                  /* cached fast-path plan (bp_ps_fast.h) */
    bool ep_affine;             /* true if code[resume..code_len) is affine in (a, b) */
    int ep_nout;
    double ep_a[4], ep_b[4], ep_c[4];
};

static void ps_canon_compile_p1(bp_ps_prog *prog);
static void ps_compile_affine_epilogue(bp_ps_prog *prog);

static void ps_prog_free(bp_ps_prog *p) {
    if (!p) return;
    free(p->bias);
    free(p->bias_f);
    free(p->coef);
    free(p->step_xor);
    if (p->canon_p1) { free(p->canon_p1->fsteps); free(p->canon_p1); }
    free(p->psf);
    free(p->code);
    for (int i = 0; i < p->repeats_len; i++) {
        free(p->repeats[i].consts);
        free(p->repeats[i].insns);
#if BP_PS_HAVE_JIT
        if (p->repeats[i].jit_mem) {
#ifdef _WIN32
            VirtualFree(p->repeats[i].jit_mem, 0, MEM_RELEASE);
#else
            munmap(p->repeats[i].jit_mem, p->repeats[i].jit_size);
#endif
        }
#endif
    }
    free(p->repeats);
    free(p);
}

static bool bc_emit(bp_ps_prog *p, bc_insn insn) {
    if (p->code_len >= p->code_cap) {
        int ncap = p->code_cap ? p->code_cap * 2 : 64;
        bc_insn *nc = (bc_insn *)realloc(p->code, (size_t)ncap * sizeof(bc_insn));
        if (!nc) return false;
        p->code = nc;
        p->code_cap = ncap;
    }
    p->code[p->code_len++] = insn;
    return true;
}

/* Recursive DAG -> 3-address IR emitter with memoization */
typedef struct ir_builder {
    const sym_dag *dag;
    int *node_reg;      /* -1 if uncompiled */
    int *use_cnt;       /* DAG node reference count */
    int R;
    double *consts;
    int n_consts;
    int consts_cap;
    ir_insn *insns;
    int n_insns;
    int insns_cap;
    int next_reg;
} ir_builder;

static int ir_add_const(ir_builder *b, double v) {
    for (int i = 0; i < b->n_consts; i++) {
        uint64_t b1 = 0, b2 = 0;
        memcpy(&b1, &b->consts[i], 8);
        memcpy(&b2, &v, 8);
        if (b1 == b2) return b->R + i;
    }
    if (b->n_consts >= b->consts_cap) {
        int ncap = b->consts_cap ? b->consts_cap * 2 : 16;
        double *nc = (double *)realloc(b->consts, (size_t)ncap * sizeof(double));
        if (!nc) return -1;
        b->consts = nc;
        b->consts_cap = ncap;
    }
    int idx = b->n_consts++;
    b->consts[idx] = v;
    return b->R + idx;
}

static bool ir_push_insn(ir_builder *b, ir_insn insn) {
    if (b->n_insns >= b->insns_cap) {
        int ncap = b->insns_cap ? b->insns_cap * 2 : 32;
        ir_insn *ni = (ir_insn *)realloc(b->insns, (size_t)ncap * sizeof(ir_insn));
        if (!ni) return false;
        b->insns = ni;
        b->insns_cap = ncap;
    }
    b->insns[b->n_insns++] = insn;
    return true;
}

/* Note: constant regs are allocated at R .. R + n_consts - 1, and temp regs start AFTER all constants!
 * To avoid shifting temp register indices when new constants are discovered, we first collect all
 * constants in a pre-pass, then set next_reg = R + n_consts! */
static bool ir_collect_consts(ir_builder *b, int node_id, uint8_t *vis) {
    if (node_id < 0 || vis[node_id]) return true;
    vis[node_id] = 1;
    const dag_node *n = &b->dag->nodes[node_id];
    if (n->op == DAG_CONST) {
        return ir_add_const(b, n->cval) >= 0;
    }
    if (n->op == DAG_SLOT) return true;
    if (!ir_collect_consts(b, n->a, vis)) return false;
    if (n->op >= DAG_ADD && n->op <= DAG_SELECT) {
        if (!ir_collect_consts(b, n->b, vis)) return false;
    }
    if (n->op == DAG_SELECT) {
        if (!ir_collect_consts(b, n->c, vis)) return false;
    }
    return true;
}

static void ir_count_uses(const sym_dag *d, int node_id, int *use_cnt, uint8_t *vis) {
    if (node_id < 0) return;
    use_cnt[node_id]++;
    if (vis[node_id]) return;
    vis[node_id] = 1;
    const dag_node *n = &d->nodes[node_id];
    if (n->op == DAG_CONST || n->op == DAG_SLOT) return;
    ir_count_uses(d, n->a, use_cnt, vis);
    if (n->op >= DAG_ADD && n->op <= DAG_SELECT) ir_count_uses(d, n->b, use_cnt, vis);
    if (n->op == DAG_SELECT) ir_count_uses(d, n->c, use_cnt, vis);
}

static int ir_emit_node(ir_builder *b, int node_id) {
    if (node_id < 0) return -1;
    if (b->node_reg[node_id] >= 0) return b->node_reg[node_id];

    const dag_node *n = &b->dag->nodes[node_id];
    if (n->op == DAG_CONST) {
        int r = ir_add_const(b, n->cval);
        b->node_reg[node_id] = r;
        return r;
    }
    if (n->op == DAG_SLOT) {
        b->node_reg[node_id] = n->a;
        return n->a;
    }

    /* Peepholes for ADD: SUB and FMA */
    if (n->op == DAG_ADD) {
        const dag_node *na = &b->dag->nodes[n->a];
        const dag_node *nb = &b->dag->nodes[n->b];
        if (nb->op == DAG_NEG && b->node_reg[n->b] < 0) {
            int ra = ir_emit_node(b, n->a);
            int rz = ir_emit_node(b, nb->a);
            if (ra < 0 || rz < 0 || b->next_reg >= BP_PS_IR_REGS_MAX) return -1;
            int dst = b->next_reg++;
            if (!ir_push_insn(b, (ir_insn){IR_SUB, (uint16_t)dst, (uint16_t)ra, (uint16_t)rz, 0})) return -1;
            b->node_reg[node_id] = dst;
            return dst;
        }
        if (na->op == DAG_NEG && b->node_reg[n->a] < 0) {
            int rb = ir_emit_node(b, n->b);
            int rz = ir_emit_node(b, na->a);
            if (rb < 0 || rz < 0 || b->next_reg >= BP_PS_IR_REGS_MAX) return -1;
            int dst = b->next_reg++;
            if (!ir_push_insn(b, (ir_insn){IR_SUB, (uint16_t)dst, (uint16_t)rb, (uint16_t)rz, 0})) return -1;
            b->node_reg[node_id] = dst;
            return dst;
        }
        if (nb->op == DAG_MUL && b->node_reg[n->b] < 0 && b->use_cnt && b->use_cnt[n->b] == 1) {
            int ra = ir_emit_node(b, n->a);
            int ry = ir_emit_node(b, nb->a);
            int rz = ir_emit_node(b, nb->b);
            if (ra < 0 || ry < 0 || rz < 0 || b->next_reg >= BP_PS_IR_REGS_MAX) return -1;
            int dst = b->next_reg++;
            if (!ir_push_insn(b, (ir_insn){IR_FMA, (uint16_t)dst, (uint16_t)ry, (uint16_t)rz, (uint16_t)ra})) return -1;
            b->node_reg[node_id] = dst;
            return dst;
        }
        if (na->op == DAG_MUL && b->node_reg[n->a] < 0 && b->use_cnt && b->use_cnt[n->a] == 1) {
            int rb = ir_emit_node(b, n->b);
            int ry = ir_emit_node(b, na->a);
            int rz = ir_emit_node(b, na->b);
            if (rb < 0 || ry < 0 || rz < 0 || b->next_reg >= BP_PS_IR_REGS_MAX) return -1;
            int dst = b->next_reg++;
            if (!ir_push_insn(b, (ir_insn){IR_FMA, (uint16_t)dst, (uint16_t)ry, (uint16_t)rz, (uint16_t)rb})) return -1;
            b->node_reg[node_id] = dst;
            return dst;
        }
    }

    int ra = ir_emit_node(b, n->a);
    if (ra < 0) return -1;
    int rb = 0, rc = 0;
    if (n->op >= DAG_ADD && n->op <= DAG_SELECT) {
        rb = ir_emit_node(b, n->b);
        if (rb < 0) return -1;
    }
    if (n->op == DAG_SELECT) {
        rc = ir_emit_node(b, n->c);
        if (rc < 0) return -1;
    }
    if (b->next_reg >= BP_PS_IR_REGS_MAX) return -1;

    ir_op iop = IR_ADD;
    switch (n->op) {
        case DAG_NEG:      iop = IR_NEG; break;
        case DAG_ABS:      iop = IR_ABS; break;
        case DAG_SQRT:     iop = IR_SQRT; break;
        case DAG_SIN:      iop = IR_SIN; break;
        case DAG_COS:      iop = IR_COS; break;
        case DAG_EXP:      iop = IR_EXP; break;
        case DAG_LN:       iop = IR_LN; break;
        case DAG_LOG:      iop = IR_LOG; break;
        case DAG_FLOOR:    iop = IR_FLOOR; break;
        case DAG_CEIL:     iop = IR_CEIL; break;
        case DAG_ROUND:    iop = IR_ROUND; break;
        case DAG_TRUNC:    iop = IR_TRUNC; break;
        case DAG_CVI:      iop = IR_CVI; break;
        case DAG_ADD:      iop = IR_ADD; break;
        case DAG_MUL:      iop = IR_MUL; break;
        case DAG_DIV:      iop = IR_DIV; break;
        case DAG_IDIV:     iop = IR_IDIV; break;
        case DAG_MOD:      iop = IR_MOD; break;
        case DAG_ATAN:     iop = IR_ATAN; break;
        case DAG_EQ:       iop = IR_EQ; break;
        case DAG_LT:       iop = IR_LT; break;
        case DAG_LNOT:     iop = IR_LNOT; break;
        case DAG_LAND:     iop = IR_LAND; break;
        case DAG_LOR:      iop = IR_LOR; break;
        case DAG_LXOR:     iop = IR_LXOR; break;
        case DAG_BNOT:     iop = IR_BNOT; break;
        case DAG_BAND:     iop = IR_BAND; break;
        case DAG_BOR:      iop = IR_BOR; break;
        case DAG_BXOR:     iop = IR_BXOR; break;
        case DAG_BITSHIFT: iop = IR_BITSHIFT; break;
        case DAG_SELECT:   iop = IR_SELECT; break;
        default: return -1;
    }

    int dst = b->next_reg++;
    if (!ir_push_insn(b, (ir_insn){iop, (uint16_t)dst, (uint16_t)ra, (uint16_t)rb, (uint16_t)rc})) return -1;
    b->node_reg[node_id] = dst;
    return dst;
}

static void mark_slots_used(const sym_dag *d, int node_id, int skip_slot, uint8_t *vis, bool *used) {
    if (node_id < 0 || vis[node_id]) return;
    vis[node_id] = 1;
    const dag_node *n = &d->nodes[node_id];
    if (n->op == DAG_CONST) return;
    if (n->op == DAG_SLOT) {
        if (n->a != skip_slot && n->a >= 0 && n->a < BP_PS_SLOT_MAX) {
            used[n->a] = true;
        }
        return;
    }
    mark_slots_used(d, n->a, skip_slot, vis, used);
    if (n->op >= DAG_ADD && n->op <= DAG_SELECT) {
        mark_slots_used(d, n->b, skip_slot, vis, used);
    }
    if (n->op == DAG_SELECT) {
        mark_slots_used(d, n->c, skip_slot, vis, used);
    }
}

#if BP_PS_HAVE_JIT_X64
static bool jit_compile_repeat4(repeat_if_info *ri);
#elif BP_PS_HAVE_JIT_A64
static bool jit_compile_repeat2_a64(repeat_if_info *ri);
#endif

static bool build_repeat_if_info(const sym_dag *dag, const if_summary *sum, uint64_t repeat_count, repeat_if_info *out, bool paired) {
    memset(out, 0, sizeof(*out));
    out->repeat_count = repeat_count;
    out->R = sum->max_slot_read;
    out->K = sum->K;

    /* Analyze linear counters among 0..K-1 */
    bool used_other[BP_PS_SLOT_MAX] = {0};
    uint8_t *vis = (uint8_t *)calloc((size_t)dag->len + 1, 1);
    if (!vis) return false;
    mark_slots_used(dag, sum->cond_expr, -1, vis, used_other);
    for (int j = 0; j < sum->K; j++) {
        memset(vis, 0, (size_t)dag->len + 1);
        mark_slots_used(dag, sum->out_exprs[j], j, vis, used_other);
    }

    for (int j = 0; j < sum->K; j++) {
        out->out_is_bool[j] = dag->nodes[sum->out_exprs[j]].is_bool;
        bool is_counter = false;
        double delta = 0.0;
        if (!used_other[j]) {
            const dag_node *on = &dag->nodes[sum->out_exprs[j]];
            if (on->op == DAG_SLOT && on->a == j) {
                is_counter = true;
                delta = 0.0;
            } else if (on->op == DAG_ADD) {
                const dag_node *na = &dag->nodes[on->a];
                const dag_node *nb = &dag->nodes[on->b];
                if (na->op == DAG_SLOT && na->a == j && nb->op == DAG_CONST) {
                    is_counter = true;
                    delta = nb->cval;
                } else if (nb->op == DAG_SLOT && nb->a == j && na->op == DAG_CONST) {
                    is_counter = true;
                    delta = na->cval;
                }
            }
        }
        if (is_counter) {
            out->cnt_slots[out->n_cnt] = j;
            out->cnt_deltas[out->n_cnt] = delta;
            out->n_cnt++;
        } else {
            out->nc_slots[out->n_nc++] = j;
        }
    }

    ir_builder b;
    memset(&b, 0, sizeof(b));
    b.dag = dag;
    b.R = out->R;
    b.node_reg = (int *)malloc((size_t)dag->len * sizeof(int));
    b.use_cnt = (int *)calloc((size_t)dag->len, sizeof(int));
    if (!b.node_reg || !b.use_cnt) {
        free(b.node_reg);
        free(b.use_cnt);
        free(vis);
        return false;
    }
    for (int i = 0; i < dag->len; i++) b.node_reg[i] = -1;

    memset(vis, 0, (size_t)dag->len + 1);
    ir_count_uses(dag, sum->cond_expr, b.use_cnt, vis);
    for (int j = 0; j < out->n_nc; j++) {
        ir_count_uses(dag, sum->out_exprs[out->nc_slots[j]], b.use_cnt, vis);
    }
    /* A paired loop replaces VM instructions, so preserve the rounding
     * boundary between multiply and add rather than emitting FMA. */
    if (paired) memset(b.use_cnt, 0, (size_t)dag->len * sizeof(int));

    memset(vis, 0, (size_t)dag->len + 1);
    bool ok = ir_collect_consts(&b, sum->cond_expr, vis);
    for (int j = 0; ok && j < out->n_nc; j++) {
        ok = ir_collect_consts(&b, sum->out_exprs[out->nc_slots[j]], vis);
    }
    free(vis);
    if (!ok) {
        free(b.node_reg);
        free(b.use_cnt);
        free(b.consts);
        return false;
    }

    b.next_reg = b.R + b.n_consts;
    if (b.next_reg >= BP_PS_IR_REGS_MAX) {
        free(b.node_reg);
        free(b.use_cnt);
        free(b.consts);
        return false;
    }

    int cond_reg = ir_emit_node(&b, sum->cond_expr);
    if (cond_reg < 0) {
        free(b.node_reg);
        free(b.use_cnt);
        free(b.consts);
        free(b.insns);
        return false;
    }
    int n_cond_insns = b.n_insns;

    for (int j = 0; j < sum->K; j++) {
        /* Skip emitting IR for pure linear counter slots since they update via cnt_deltas */
        bool is_cnt = false;
        for (int c = 0; c < out->n_cnt; c++) {
            if (out->cnt_slots[c] == j) { is_cnt = true; break; }
        }
        if (is_cnt) {
            out->out_regs[j] = j;
            continue;
        }
        int r = ir_emit_node(&b, sum->out_exprs[j]);
        if (r < 0) {
            free(b.node_reg);
            free(b.use_cnt);
            free(b.consts);
            free(b.insns);
            return false;
        }
        out->out_regs[j] = r;
    }

    free(b.node_reg);
    free(b.use_cnt);
    out->consts = b.consts;
    out->n_consts = b.n_consts;
    out->insns = b.insns;
    out->n_cond_insns = n_cond_insns;
    out->n_insns = b.n_insns;
    out->cond_reg = cond_reg;
    out->total_regs = b.next_reg;
    if (paired) return true;
#if BP_PS_HAVE_JIT_X64
    if (bp_cpu_has_avx2()) {
        jit_compile_repeat4(out);
    }
#elif BP_PS_HAVE_JIT_A64
    jit_compile_repeat2_a64(out);
#endif
    return true;
}

/* =========================================================================
 * Compiler: AST -> Optimized Bytecode (with Canonical Loop Rolling)
 * ========================================================================= */

static bool compile_proc_items(bp_ps_prog *prog, const ps_ast_node *items, int len, int depth);

static bool emit_straight_item(bp_ps_prog *prog, const ps_ast_node *it) {
    bc_insn bi;
    memset(&bi, 0, sizeof(bi));
    if (it->kind == PS_AST_NUM) {
        bi.kind = BC_PUSH_NUM;
        bi.u.num = it->u.num;
        return bc_emit(prog, bi);
    }
    if (it->kind == PS_AST_BOOL) {
        bi.kind = BC_PUSH_BOOL;
        bi.u.bval = it->u.bval;
        return bc_emit(prog, bi);
    }
    if (it->kind == PS_AST_OP) {
        bi.kind = BC_OP;
        bi.u.op = it->u.op;
        return bc_emit(prog, bi);
    }
    return false;
}

static bool emit_single_if(bp_ps_prog *prog, const ps_ast_node *proc, int depth) {
    int jz_idx = prog->code_len;
    bc_insn jz = {.kind = BC_JZ, .u = {.target = 0}};
    if (!bc_emit(prog, jz)) return false;
    if (!compile_proc_items(prog, proc->u.proc.items, proc->u.proc.len, depth + 1)) return false;
    prog->code[jz_idx].u.target = prog->code_len;
    return true;
}

static bool emit_ifelse(bp_ps_prog *prog, const ps_ast_node *tproc, const ps_ast_node *fproc, int depth) {
    int jz_idx = prog->code_len;
    bc_insn jz = {.kind = BC_JZ, .u = {.target = 0}};
    if (!bc_emit(prog, jz)) return false;
    if (!compile_proc_items(prog, tproc->u.proc.items, tproc->u.proc.len, depth + 1)) return false;
    int jmp_idx = prog->code_len;
    bc_insn jmp = {.kind = BC_JMP, .u = {.target = 0}};
    if (!bc_emit(prog, jmp)) return false;
    prog->code[jz_idx].u.target = prog->code_len;
    if (!compile_proc_items(prog, fproc->u.proc.items, fproc->u.proc.len, depth + 1)) return false;
    prog->code[jmp_idx].u.target = prog->code_len;
    return true;
}

/* Flatten empty-branch ifelse patterns only when present (zero alloc in the common case). */
static bool normalize_proc_items(const ps_ast_node *src, int src_len,
                                 const ps_ast_node **out_items, ps_ast_node **out_owned, int *out_len) {
    bool needs_norm = false;
    for (int i = 0; i + 2 < src_len; i++) {
        if (src[i].kind == PS_AST_PROC &&
            src[i + 1].kind == PS_AST_PROC &&
            src[i + 2].kind == PS_AST_OP &&
            src[i + 2].u.op == PS_OP_IFELSE &&
            (src[i].u.proc.len == 0 || src[i + 1].u.proc.len == 0)) {
            needs_norm = true;
            break;
        }
    }
    if (!needs_norm) {
        *out_items = src;
        *out_owned = NULL;
        *out_len = src_len;
        return true;
    }
    ps_ast_node *arr = (ps_ast_node *)malloc((size_t)(src_len > 0 ? src_len : 1) * sizeof(ps_ast_node));
    if (!arr) return false;
    int len = 0;
    for (int i = 0; i < src_len; i++) {
        if (i + 2 < src_len &&
            src[i].kind == PS_AST_PROC &&
            src[i + 1].kind == PS_AST_PROC &&
            src[i + 2].kind == PS_AST_OP &&
            src[i + 2].u.op == PS_OP_IFELSE) {
            if (src[i].u.proc.len == 0) {
                /* {} { body } ifelse -> not { body } if */
                arr[len++] = (ps_ast_node){PS_AST_OP, 0, {.op = PS_OP_NOT}};
                arr[len++] = src[i + 1];
                arr[len++] = (ps_ast_node){PS_AST_OP, 0, {.op = PS_OP_IF}};
                i += 2;
                continue;
            }
            if (src[i + 1].u.proc.len == 0) {
                /* { body } {} ifelse -> { body } if */
                arr[len++] = src[i];
                arr[len++] = (ps_ast_node){PS_AST_OP, 0, {.op = PS_OP_IF}};
                i += 2;
                continue;
            }
        }
        arr[len++] = src[i];
    }
    *out_items = arr;
    *out_owned = arr;
    *out_len = len;
    return true;
}

static bool is_straight_line_item(const ps_ast_node *it) {
    return it->kind == PS_AST_NUM || it->kind == PS_AST_BOOL ||
           (it->kind == PS_AST_OP && it->u.op != PS_OP_IF && it->u.op != PS_OP_IFELSE);
}

/* Estimate net stack delta of a straight-line slice (returns false if dynamic copy/roll) */
static bool estimate_straight_delta(const ps_ast_node *items, int len, int *out_delta) {
    int sp = 0;
    for (int i = 0; i < len; i++) {
        const ps_ast_node *it = &items[i];
        if (it->kind == PS_AST_NUM || it->kind == PS_AST_BOOL) {
            sp++;
            continue;
        }
        if (it->kind != PS_AST_OP) return false;
        switch (it->u.op) {
            case PS_OP_POP:
                sp--;
                break;
            case PS_OP_DUP:
                sp++;
                break;
            case PS_OP_EXCH:
                break;
            case PS_OP_INDEX:
                /* Pops n, pushes item -> net 0 */
                break;
            case PS_OP_COPY:
                if (i > 0 && items[i - 1].kind == PS_AST_NUM) {
                    /* Previous push (+1) was n, COPY pops n (-1) and pushes n */
                    sp += (int)items[i - 1].u.num - 1;
                } else {
                    return false;
                }
                break;
            case PS_OP_ROLL:
                /* Pops n and j -> net -2 */
                sp -= 2;
                break;
            case PS_OP_ABS: case PS_OP_CEILING: case PS_OP_COS: case PS_OP_CVI:
            case PS_OP_CVR: case PS_OP_FLOOR: case PS_OP_LN: case PS_OP_LOG:
            case PS_OP_NEG: case PS_OP_ROUND: case PS_OP_SIN: case PS_OP_SQRT:
            case PS_OP_TRUNCATE: case PS_OP_NOT:
                break;
            default:
                /* Binary */
                sp--;
                break;
        }
    }
    *out_delta = sp;
    return true;
}

static uint64_t ast_slice_hash(const ps_ast_node *items, int len) {
    uint64_t h = (uint64_t)(uint32_t)len * 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < len; i++) {
        uint64_t v = (uint64_t)items[i].kind;
        if (items[i].kind == PS_AST_NUM) {
            uint64_t nb = 0;
            memcpy(&nb, &items[i].u.num, 8);
            v ^= nb * 0xbf58476d1ce4e5b9ULL;
        } else if (items[i].kind == PS_AST_BOOL) {
            v ^= (uint64_t)items[i].u.bval * 0x94d049bb133111ebULL;
        } else if (items[i].kind == PS_AST_OP) {
            v ^= (uint64_t)items[i].u.op * 0x517cc1b727220a95ULL;
        } else {
            v ^= ast_slice_hash(items[i].u.proc.items, items[i].u.proc.len);
        }
        h = (h ^ v) * 0x9e3779b97f4a7c15ULL;
        h ^= h >> 27;
    }
    return h;
}

static bool ast_slice_eq(const ps_ast_node *a, int alen, const ps_ast_node *b, int blen) {
    if (alen != blen) return false;
    for (int i = 0; i < alen; i++) {
        if (a[i].kind != b[i].kind) return false;
        switch (a[i].kind) {
            case PS_AST_NUM: {
                uint64_t b1 = 0, b2 = 0;
                memcpy(&b1, &a[i].u.num, 8);
                memcpy(&b2, &b[i].u.num, 8);
                if (b1 != b2) return false;
                break;
            }
            case PS_AST_BOOL:
                if (a[i].u.bval != b[i].u.bval) return false;
                break;
            case PS_AST_OP:
                if (a[i].u.op != b[i].u.op) return false;
                break;
            case PS_AST_PROC:
                if (!ast_slice_eq(a[i].u.proc.items, a[i].u.proc.len,
                                  b[i].u.proc.items, b[i].u.proc.len)) return false;
                break;
        }
    }
    return true;
}

typedef struct if_match_memo {
    uint64_t hash;
    const ps_ast_node *cond_items;
    int cond_len;
    const ps_ast_node *body_items;
    int body_len;
} if_match_memo;
/* A repeated composition of two independent conditionals is not a run
 * of either conditional. Compare both symbolic transitions in one DAG. */
static bool roll_pair(bp_ps_prog *prog, const ps_ast_node *items, int len, int *cursor,
                      sym_dag *dag, const if_summary *second) {
    int end = *cursor;
    if_summary first;
    repeat_if_info pair[2] = {0};
    unsigned count = 0;
    bool built_pair = false;
    /* Long alternating runs repeat the same few blocks thousands of times;
     * remembering the summaries of the last few distinct source slices skips
     * re-running the symbolic DAG pass on every copy. */
    struct { uint64_t hash; const ps_ast_node *cond; int clen; const ps_ast_node *body; int blen; uint8_t eq_flags; if_summary sum; } scache[256];
    memset(scache, 0, sizeof(scache));
    /* Check eligibility before scanning a long alternating run. Otherwise
     * rejected pairs would rescan the entire suffix at each conditional. */
    while (end < len) {
        int pos = end;
        unsigned add_cnt = 1;
        for (int j = 0; j < 2; j++) {
            int p = pos;
            while (p < len && is_straight_line_item(&items[p])) p++;
            if (p + 1 >= len || items[p].kind != PS_AST_PROC || items[p+1].kind != PS_AST_OP ||
                items[p+1].u.op != PS_OP_IF) goto done;
            uint32_t re = items[p+1].rep_extra;
            if (j == 0) {
                if (re != 0) goto done;
            } else {
                if (re != 0) {
                    if (!(re & PS_REP_PAIR_BIT)) goto done;
                    add_cnt = 1u + (re & ~PS_REP_PAIR_BIT);
                }
            }
            const ps_ast_node *cnd = items + pos;
            int clen = p - pos;
            const ps_ast_node *bdy = items[p].u.proc.items;
            int blen = items[p].u.proc.len;
            uint64_t ch = ast_slice_hash(cnd, clen) ^ (((uint64_t)(uintptr_t)bdy >> 3) * 0xbf58476d1ce4e5b9ULL);
            if (ch == 0) ch = 1;
            int sq = (int)(ch & 255u);
            if (scache[sq].hash == ch && scache[sq].cond &&
                scache[sq].body == bdy && scache[sq].blen == blen &&
                ast_slice_eq(scache[sq].cond, scache[sq].clen, cnd, clen)) {
                if (!count && !j) {
                    first = scache[sq].sum;
                    scache[sq].eq_flags |= 1u;
                } else if (j == 0) {
                    if (!(scache[sq].eq_flags & 1u)) {
                        if (!summaries_equal(&scache[sq].sum, &first)) goto done;
                        scache[sq].eq_flags |= 1u;
                    }
                } else {
                    if (!(scache[sq].eq_flags & 2u)) {
                        if (!summaries_equal(&scache[sq].sum, second)) goto done;
                        scache[sq].eq_flags |= 2u;
                    }
                }
            } else {
                if_summary s;
                if (!try_summarize_if(dag, cnd, clen, bdy, blen, &s)) goto done;
                uint8_t eqf = 0u;
                if (!count && !j) {
                    first = s;
                    eqf = 1u;
                } else if (j == 0) {
                    if (!summaries_equal(&s, &first)) goto done;
                    eqf = 1u;
                } else {
                    if (!summaries_equal(&s, second)) goto done;
                    eqf = 2u;
                }
                scache[sq].hash = ch;
                scache[sq].cond = cnd;
                scache[sq].clen = clen;
                scache[sq].body = bdy;
                scache[sq].blen = blen;
                scache[sq].eq_flags = eqf;
                scache[sq].sum = s;
            }
            pos = p + 2;
        }
        end = pos;
        count += add_cnt;
        if (built_pair || count < 4) continue;
        built_pair = true;
        if (!build_repeat_if_info(dag, &first, count, pair, true) ||
            !build_repeat_if_info(dag, second, count, pair+1, true)) goto reject;
        /* Only accelerate numeric transitions with one independent unit counter.
         * The other guard must neither read nor write that counter. */
        if (pair[0].n_cnt != 1 || pair[0].cnt_deltas[0] != 1.0 ||
            pair[1].R > pair[0].cnt_slots[0] || pair[1].n_cnt) goto reject;
        for (int j = 0; j < 2; j++) {
            for (int k = 0; k < pair[j].K; k++) if (pair[j].out_is_bool[k]) goto reject;
            for (int k = 0; k < pair[j].n_insns; k++) {
                switch (pair[j].insns[k].op) {
                    case IR_ADD: case IR_SUB: case IR_MUL: case IR_NEG: case IR_LT:
                    case IR_SIN: case IR_COS: case IR_ABS: case IR_EQ: case IR_LNOT: break;
                    default: goto reject;
                }
            }
        }
    }
done:
    if (count < 4) goto reject;
    pair[0].repeat_count = pair[1].repeat_count = count;
    int idx = prog->repeats_len;
    if (idx + 2 > prog->repeats_cap) {
        int cap = idx * 2 + 8;
        repeat_if_info *r = realloc(prog->repeats, (size_t)cap * sizeof(*r));
        if (!r) goto reject;
        prog->repeats = r;
        prog->repeats_cap = cap;
    }
    if (!bc_emit(prog, (bc_insn){.kind = BC_REPEAT_PAIR, .u = {.repeat_idx = idx}})) goto reject;
    memcpy(prog->repeats + idx, pair, sizeof(pair));
    prog->repeats_len += 2;
    prog->repeats[idx].esc_cache = 0; prog->repeats[idx + 1].esc_cache = 0;
    *cursor = end;
    return true;
reject:
    for (int j = 0; j < 2; j++) { free(pair[j].insns); free(pair[j].consts); }
    return false;
}

static bool ast_has_signed_zero_observer(const ps_ast_node *items, int len) {
    for (int i = 0; i < len; i++) {
        if (items[i].kind == PS_AST_OP &&
            (items[i].u.op == PS_OP_EXP || items[i].u.op == PS_OP_ATAN)) {
            return true;
        }
        if (items[i].kind == PS_AST_PROC &&
            ast_has_signed_zero_observer(items[i].u.proc.items, items[i].u.proc.len)) {
            return true;
        }
    }
    return false;
}

static bool compile_proc_items(bp_ps_prog *prog, const ps_ast_node *raw_items, int raw_len, int depth) {
    if (depth > 64) return false;
    bool allow_neg_dist = !ast_has_signed_zero_observer(raw_items, raw_len);
    const ps_ast_node *items = NULL;
    ps_ast_node *owned_items = NULL;
    int len = 0;
    if (!normalize_proc_items(raw_items, raw_len, &items, &owned_items, &len)) return false;

    int cur = 0;
    while (cur < len) {
        /* Scan straight-line prefix until PROC or IF/IFELSE */
        int p0 = cur;
        while (p0 < len && is_straight_line_item(&items[p0])) p0++;

        if (p0 >= len) {
            for (int k = cur; k < len; k++) {
                if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
            }
            cur = len;
            break;
        }

        /* Check if p0 starts a { body } if */
        bool is_if0 = (p0 + 1 < len && items[p0].kind == PS_AST_PROC &&
                       items[p0 + 1].kind == PS_AST_OP && items[p0 + 1].u.op == PS_OP_IF);

        if (!is_if0) {
            /* Emit straight-line prefix, then handle ifelse or malformed proc */
            for (int k = cur; k < p0; k++) {
                if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
            }
            if (p0 + 2 < len && items[p0].kind == PS_AST_PROC &&
                items[p0 + 1].kind == PS_AST_PROC &&
                items[p0 + 2].kind == PS_AST_OP && items[p0 + 2].u.op == PS_OP_IFELSE) {
                if (!emit_ifelse(prog, &items[p0], &items[p0 + 1], depth)) { free(owned_items); return false; }
                cur = p0 + 3;
                continue;
            }
            free(owned_items);
            return false;
        }

        /* Look ahead for a second consecutive { body } if separated only by straight-line items */
        uint32_t rep0_extra = items[p0 + 1].rep_extra;
        int p1 = p0 + 2;
        while (p1 < len && is_straight_line_item(&items[p1])) p1++;
        bool is_if1 = (p1 + 1 < len && items[p1].kind == PS_AST_PROC &&
                       items[p1 + 1].kind == PS_AST_OP && items[p1 + 1].u.op == PS_OP_IF);

        if (!is_if1 && rep0_extra == 0) {
            for (int k = cur; k < p0; k++) {
                if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
            }
            if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
            cur = p0 + 2;
            continue;
        }

        /* Summarize either if_1 (normal 2-block lookahead) or if_0 directly (when parse-folded rep0_extra > 0) */
        sym_dag dag;
        dag_init(&dag);
        dag.allow_neg_add_dist = allow_neg_dist;
        if_summary sum1;
        int split_c = -1;
        uint64_t rep_count = 0;
        int end_pos = 0;

        if (rep0_extra > 0) {
            /* Parse-time folded block guarantees [cur .. p0-1] is exact condition of all 1+rep0_extra copies */
            if (try_summarize_if(&dag, items + cur, p0 - cur,
                                 items[p0].u.proc.items, items[p0].u.proc.len, &sum1)) {
                split_c = cur;
                rep_count = 1ULL + (uint64_t)rep0_extra;
                end_pos = p0 + 2;
            } else {
                dag_free(&dag);
                for (uint64_t rr = 0; rr <= (uint64_t)rep0_extra; rr++) {
                    for (int k = cur; k < p0; k++) {
                        if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                    }
                    if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
                }
                cur = p0 + 2;
                continue;
            }
        } else if (items[p1 + 1].rep_extra & PS_REP_PAIR_BIT) {
            uint32_t pextra = items[p1 + 1].rep_extra & ~PS_REP_PAIR_BIT;
            if (try_summarize_if(&dag, items + p0 + 2, p1 - (p0 + 2),
                                 items[p1].u.proc.items, items[p1].u.proc.len, &sum1) &&
                roll_pair(prog, items, len, &cur, &dag, &sum1)) {
                dag_free(&dag);
                continue;
            }
            dag_free(&dag);
            for (uint64_t rr = 0; rr <= (uint64_t)pextra; rr++) {
                for (int k = cur; k < p0; k++) {
                    if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                }
                if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
                for (int k = p0 + 2; k < p1; k++) {
                    if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                }
                if (!emit_single_if(prog, &items[p1], depth)) { free(owned_items); return false; }
            }
            cur = p1 + 2;
            continue;
        } else {
            if (!try_summarize_if(&dag, items + p0 + 2, p1 - (p0 + 2),
                                  items[p1].u.proc.items, items[p1].u.proc.len, &sum1)) {
                dag_free(&dag);
                for (int k = cur; k < p0; k++) {
                    if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                }
                if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
                cur = p0 + 2;
                continue;
            }

            /* Find a suffix of [cur .. p0-1] that matches sum1 */
            int search_min = (p0 - cur > 256) ? (p0 - 256) : cur;
            for (int c = p0 - 1; c >= search_min; c--) {
                int est_delta = 0;
                if (estimate_straight_delta(items + c, p0 - c, &est_delta) && est_delta != 1) {
                    continue;
                }
                if_summary sum0;
                if (try_summarize_if(&dag, items + c, p0 - c,
                                     items[p0].u.proc.items, items[p0].u.proc.len, &sum0) &&
                    summaries_equal(&sum0, &sum1)) {
                    split_c = c;
                    break;
                }
            }

            if (split_c < 0) {
                if (roll_pair(prog, items, len, &cur, &dag, &sum1)) {
                    dag_free(&dag);
                    continue;
                }
                /* if_0 doesn't match if_1; emit if_0 normally and advance to p0+2 so if_1 can match if_2! */
                dag_free(&dag);
                for (int k = cur; k < p0; k++) {
                    if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                }
                if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
                cur = p0 + 2;
                continue;
            }

            /* Both if_0 and if_1 matched! Emit setup [cur .. split_c - 1] */
            for (int k = cur; k < split_c; k++) {
                if (!emit_straight_item(prog, &items[k])) { dag_free(&dag); free(owned_items); return false; }
            }

            rep_count = 2ULL + (uint64_t)items[p1 + 1].rep_extra;
            end_pos = p1 + 2;
        }

        if_match_memo match_memo[64];
        memset(match_memo, 0, sizeof(match_memo));

        /* Roll all subsequent matching consecutive if blocks */
        int prev_end_pos = end_pos;
        bool last_single = false;
        while (end_pos < len) {
            int pm = end_pos;
            while (pm < len && is_straight_line_item(&items[pm])) pm++;
            if (!(pm + 1 < len && items[pm].kind == PS_AST_PROC &&
                  items[pm + 1].kind == PS_AST_OP && items[pm + 1].u.op == PS_OP_IF) ||
                (items[pm + 1].rep_extra & PS_REP_PAIR_BIT)) {
                break;
            }
            /* Do not steal the first half of a parse-folded pair (A B with PS_REP_PAIR_BIT). */
            if (items[pm + 1].rep_extra == 0) {
                int pn = pm + 2;
                while (pn < len && is_straight_line_item(&items[pn])) pn++;
                if (pn + 1 < len && items[pn].kind == PS_AST_PROC &&
                    items[pn + 1].kind == PS_AST_OP && items[pn + 1].u.op == PS_OP_IF &&
                    (items[pn + 1].rep_extra & PS_REP_PAIR_BIT)) {
                    break;
                }
            }
            const ps_ast_node *c_items = items + end_pos;
            int c_len = pm - end_pos;
            const ps_ast_node *b_items = items[pm].u.proc.items;
            int b_len = items[pm].u.proc.len;
            uint64_t mh = ast_slice_hash(c_items, c_len) ^ (ast_slice_hash(b_items, b_len) * 0xbf58476d1ce4e5b9ULL);
            if (mh == 0) mh = 1;
            if_match_memo *me = &match_memo[mh & 63u];
            if (me->hash == mh &&
                ast_slice_eq(me->cond_items, me->cond_len, c_items, c_len) &&
                ast_slice_eq(me->body_items, me->body_len, b_items, b_len)) {
                prev_end_pos = end_pos;
                last_single = (items[pm + 1].rep_extra == 0);
                rep_count += 1ULL + (uint64_t)items[pm + 1].rep_extra;
                end_pos = pm + 2;
                continue;
            }
            if_summary sum_m;
            if (!try_summarize_if(&dag, c_items, c_len, b_items, b_len, &sum_m) ||
                !summaries_equal(&sum_m, &sum1)) {
                /* If the block right after this mismatch equals sum1, the last
                 * absorbed block starts an A B A B... alternating pair: back off
                 * by 1 so try_fold_pair folds the whole pair run without an orphan B. */
                if (last_single && rep_count >= 2 && pm + 2 < len) {
                    int pn = pm + 2;
                    while (pn < len && is_straight_line_item(&items[pn])) pn++;
                    if (pn + 1 < len && items[pn].kind == PS_AST_PROC &&
                        items[pn + 1].kind == PS_AST_OP && items[pn + 1].u.op == PS_OP_IF) {
                        if_summary sum_n;
                        if (try_summarize_if(&dag, items + pm + 2, pn - (pm + 2),
                                             items[pn].u.proc.items, items[pn].u.proc.len, &sum_n) &&
                            summaries_equal(&sum_n, &sum1)) {
                            rep_count--;
                            end_pos = prev_end_pos;
                        }
                    }
                }
                break;
            }
            me->hash = mh;
            me->cond_items = c_items;
            me->cond_len = c_len;
            me->body_items = b_items;
            me->body_len = b_len;
            prev_end_pos = end_pos;
            last_single = (items[pm + 1].rep_extra == 0);
            rep_count += 1ULL + (uint64_t)items[pm + 1].rep_extra;
            end_pos = pm + 2;
        }

        repeat_if_info rinfo;
        if (build_repeat_if_info(&dag, &sum1, rep_count, &rinfo, false)) {
            if (prog->repeats_len >= prog->repeats_cap) {
                int ncap = prog->repeats_cap ? prog->repeats_cap * 2 : 8;
                repeat_if_info *nr = (repeat_if_info *)realloc(prog->repeats, (size_t)ncap * sizeof(repeat_if_info));
                if (!nr) {
                    free(rinfo.consts);
                    free(rinfo.insns);
                    dag_free(&dag);
                    free(owned_items);
                    return false;
                }
                prog->repeats = nr;
                prog->repeats_cap = ncap;
            }
            int ridx = prog->repeats_len++;
            prog->repeats[ridx] = rinfo;
            prog->repeats[ridx].esc_cache = 0;
            bc_insn rbc = {.kind = BC_REPEAT_IF, .u = {.repeat_idx = ridx}};
            if (!bc_emit(prog, rbc)) {
                dag_free(&dag);
                free(owned_items);
                return false;
            }
            dag_free(&dag);
            cur = end_pos;
        } else {
            /* Fallback: emit unrolled if register budget exceeded */
            dag_free(&dag);
            for (uint64_t rr = 0; rr <= (uint64_t)rep0_extra; rr++) {
                for (int k = split_c; k < p0; k++) {
                    if (!emit_straight_item(prog, &items[k])) { free(owned_items); return false; }
                }
                if (!emit_single_if(prog, &items[p0], depth)) { free(owned_items); return false; }
            }
            cur = p0 + 2;
        }
    }

    free(owned_items);
    return true;
}

/* Jump-target-preserving bytecode peephole & superinstruction optimizer.
 * Runs after ps_int_run_compile so integer recurrence detection sees raw ops.
 * Every fused instruction is bit-identical to its unfused sequence. */
static void bc_optimize(bp_ps_prog *p) {
    int n = p->code_len;
    if (n < 2) return;

    uint8_t *is_target = (uint8_t *)calloc((size_t)n + 1u, 1u);
    int *old_to_new = (int *)malloc(((size_t)n + 1u) * sizeof(int));
    if (!is_target || !old_to_new) {
        free(is_target);
        free(old_to_new);
        return;
    }

    for (int i = 0; i < n; i++) {
        bc_op k = p->code[i].kind;
        if (k == BC_JZ || k == BC_JMP) {
            int t = p->code[i].u.target;
            if (t >= 0 && t <= n) is_target[t] = 1;
        }
    }
    if (p->steps > 0 && p->resume >= 0 && p->resume <= n) {
        is_target[p->resume] = 1;
    }

    int out = 0;
    int i = 0;
    while (i < n) {
        old_to_new[i] = out;
        bc_insn c0 = p->code[i];

        /* 3-insn constant folding: PUSH_NUM a; PUSH_NUM b; ADD/SUB/MUL/DIV -> PUSH_NUM (a op b) */
        if (i + 2 < n && !is_target[i + 1] && !is_target[i + 2] &&
            c0.kind == BC_PUSH_NUM &&
            p->code[i + 1].kind == BC_PUSH_NUM &&
            p->code[i + 2].kind == BC_OP) {
            double a = c0.u.num, b = p->code[i + 1].u.num, res = 0.0;
            bool folded = false;
            switch (p->code[i + 2].u.op) {
                case PS_OP_ADD: res = a + b; folded = true; break;
                case PS_OP_SUB: res = a - b; folded = true; break;
                case PS_OP_MUL: res = a * b; folded = true; break;
                case PS_OP_DIV: if (b != 0.0) { res = a / b; folded = true; } break;
                default: break;
            }
            if (folded) {
                old_to_new[i + 1] = out;
                old_to_new[i + 2] = out;
                bc_insn fused = {.kind = BC_PUSH_NUM, .u = {.num = res}};
                p->code[out++] = fused;
                i += 3;
                continue;
            }
        }

        /* 3-insn fusion: PUSH_NUM k; EXCH; SUB -> BC_RSUB_K (k - top, e.g. `1 exch sub`) */
        if (i + 2 < n && !is_target[i + 1] && !is_target[i + 2] &&
            c0.kind == BC_PUSH_NUM &&
            p->code[i + 1].kind == BC_OP && p->code[i + 1].u.op == PS_OP_EXCH &&
            p->code[i + 2].kind == BC_OP && p->code[i + 2].u.op == PS_OP_SUB) {
            old_to_new[i + 1] = out;
            old_to_new[i + 2] = out;
            bc_insn fused = {.kind = BC_RSUB_K, .u = {.num = c0.u.num}};
            p->code[out++] = fused;
            i += 3;
            continue;
        }

        /* 3-insn fusion: PUSH_NUM n; PUSH_NUM j; ROLL -> BC_ROLL_K */
        if (i + 2 < n && !is_target[i + 1] && !is_target[i + 2] &&
            c0.kind == BC_PUSH_NUM &&
            p->code[i + 1].kind == BC_PUSH_NUM &&
            p->code[i + 2].kind == BC_OP && p->code[i + 2].u.op == PS_OP_ROLL) {
            double dn = c0.u.num, dj = p->code[i + 1].u.num;
            if (dn >= 1.0 && dn <= 64.0 && trunc(dn) == dn &&
                dj >= -1000000.0 && dj <= 1000000.0 && trunc(dj) == dj) {
                int rn = (int)dn;
                int rj = (int)dj;
                int shift = ((rj % rn) + rn) % rn;
                old_to_new[i + 1] = out;
                old_to_new[i + 2] = out;
                bc_insn fused;
                fused.kind = BC_ROLL_K;
                fused.aux = 0;
                fused.u.target = (rn << 8) | shift;
                p->code[out++] = fused;
                i += 3;
                continue;
            }
        }

        /* 3-insn fusion: PUSH_NUM k; (LT|LE|GT|GE); JZ target -> BC_JZ_*_K */
        if (i + 2 < n && !is_target[i + 1] && !is_target[i + 2] &&
            c0.kind == BC_PUSH_NUM &&
            p->code[i + 1].kind == BC_OP &&
            p->code[i + 2].kind == BC_JZ) {
            bc_op jop = BC_OP;
            switch (p->code[i + 1].u.op) {
                case PS_OP_LT: jop = BC_JZ_LT_K; break;
                case PS_OP_LE: jop = BC_JZ_LE_K; break;
                case PS_OP_GT: jop = BC_JZ_GT_K; break;
                case PS_OP_GE: jop = BC_JZ_GE_K; break;
                default: break;
            }
            if (jop != BC_OP) {
                old_to_new[i + 1] = out;
                old_to_new[i + 2] = out;
                bc_insn fused;
                fused.kind = jop;
                fused.aux = p->code[i + 2].u.target;
                fused.u.num = c0.u.num;
                p->code[out++] = fused;
                i += 3;
                continue;
            }
        }

        /* 2-insn fusions */
        if (i + 1 < n && !is_target[i + 1]) {
            bc_insn c1 = p->code[i + 1];
            if (c0.kind == BC_PUSH_NUM && c1.kind == BC_OP) {
                bc_insn fused = {0};
                bool matched = false;
                switch (c1.u.op) {
                    case PS_OP_ADD:
                        if (c0.u.num == 0.0) {
                            old_to_new[i + 1] = out; i += 2; continue;
                        }
                        fused.kind = BC_ADD_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_SUB:
                        if (c0.u.num == 0.0) {
                            old_to_new[i + 1] = out; i += 2; continue;
                        }
                        fused.kind = BC_SUB_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_MUL:
                        if (c0.u.num == 1.0) {
                            old_to_new[i + 1] = out; i += 2; continue;
                        }
                        fused.kind = BC_MUL_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_DIV:
                        if (c0.u.num == 1.0) {
                            old_to_new[i + 1] = out; i += 2; continue;
                        }
                        if (c0.u.num != 0.0) {
                            fused.kind = BC_DIV_K; fused.u.num = c0.u.num; matched = true;
                        }
                        break;
                    case PS_OP_NEG:
                        fused.kind = BC_PUSH_NUM; fused.u.num = -c0.u.num; matched = true; break;
                    case PS_OP_ABS:
                        fused.kind = BC_PUSH_NUM; fused.u.num = fabs(c0.u.num); matched = true; break;
                    case PS_OP_SQRT:
                        if (c0.u.num >= 0.0) {
                            fused.kind = BC_PUSH_NUM; fused.u.num = sqrt(c0.u.num); matched = true;
                        }
                        break;
                    case PS_OP_FLOOR:
                        fused.kind = BC_PUSH_NUM; fused.u.num = floor(c0.u.num); matched = true; break;
                    case PS_OP_CEILING:
                        fused.kind = BC_PUSH_NUM; fused.u.num = ceil(c0.u.num); matched = true; break;
                    case PS_OP_TRUNCATE:
                        fused.kind = BC_PUSH_NUM; fused.u.num = trunc(c0.u.num); matched = true; break;
                    case PS_OP_ROUND:
                        fused.kind = BC_PUSH_NUM; fused.u.num = ps_round_val(c0.u.num); matched = true; break;
                    case PS_OP_CVI:
                        fused.kind = BC_PUSH_NUM; fused.u.num = (double)(int64_t)c0.u.num; matched = true; break;
                    case PS_OP_LT:
                        fused.kind = BC_LT_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_LE:
                        fused.kind = BC_LE_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_GT:
                        fused.kind = BC_GT_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_GE:
                        fused.kind = BC_GE_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_EQ:
                        fused.kind = BC_EQ_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_NE:
                        fused.kind = BC_NE_K; fused.u.num = c0.u.num; matched = true; break;
                    case PS_OP_INDEX:
                        if (c0.u.num >= 0.0 && c0.u.num < (double)BP_PS_STACK_MAX &&
                            trunc(c0.u.num) == c0.u.num) {
                            fused.kind = BC_INDEX_K; fused.u.target = (int)c0.u.num; matched = true;
                        }
                        break;
                    case PS_OP_COPY:
                        if (c0.u.num >= 0.0 && c0.u.num < (double)BP_PS_STACK_MAX &&
                            trunc(c0.u.num) == c0.u.num) {
                            fused.kind = BC_COPY_K; fused.u.target = (int)c0.u.num; matched = true;
                        }
                        break;
                    default:
                        break;
                }
                if (matched) {
                    old_to_new[i + 1] = out;
                    p->code[out++] = fused;
                    i += 2;
                    continue;
                }
            } else if (c0.kind == BC_OP && c0.u.op == PS_OP_DUP &&
                       c1.kind == BC_OP && c1.u.op == PS_OP_MUL) {
                old_to_new[i + 1] = out;
                bc_insn fused = {.kind = BC_DUP_MUL};
                p->code[out++] = fused;
                i += 2;
                continue;
            } else if (c0.kind == BC_OP && c0.u.op == PS_OP_DUP &&
                       c1.kind == BC_OP && c1.u.op == PS_OP_ADD) {
                old_to_new[i + 1] = out;
                bc_insn fused = {.kind = BC_MUL_K, .u = {.num = 2.0}};
                p->code[out++] = fused;
                i += 2;
                continue;
            }
        }

        p->code[out++] = c0;
        i++;
    }
    old_to_new[n] = out;

    /* Pass 1: remap all jump targets from old indices to new indices. */
    for (int k = 0; k < out; k++) {
        bc_op op = p->code[k].kind;
        if (op == BC_JZ || op == BC_JMP) {
            int t = p->code[k].u.target;
            if (t >= 0 && t <= n) p->code[k].u.target = old_to_new[t];
        } else if (op >= BC_JZ_LT_K && op <= BC_JZ_GE_K) {
            int t = p->code[k].aux;
            if (t >= 0 && t <= n) p->code[k].aux = old_to_new[t];
        }
    }
    /* Pass 2: thread JMP->JMP chains using remapped indices. */
    for (int k = 0; k < out; k++) {
        bc_op op = p->code[k].kind;
        if (op == BC_JZ || op == BC_JMP) {
            int t = p->code[k].u.target;
            int hops = 0;
            while (t >= 0 && t < out && p->code[t].kind == BC_JMP && hops < 16) {
                int nt = p->code[t].u.target;
                if (nt == t) break;
                t = nt;
                hops++;
            }
            p->code[k].u.target = t;
        } else if (op >= BC_JZ_LT_K && op <= BC_JZ_GE_K) {
            int t = p->code[k].aux;
            int hops = 0;
            while (t >= 0 && t < out && p->code[t].kind == BC_JMP && hops < 16) {
                int nt = p->code[t].u.target;
                if (nt == t) break;
                t = nt;
                hops++;
            }
            p->code[k].aux = t;
        }
    }
    if (p->steps > 0 && p->resume >= 0 && p->resume <= n) {
        p->resume = old_to_new[p->resume];
    }
    p->code_len = out;
    if (out > 0 && p->code_cap > out + 1024) {
        bc_insn *shrunk = (bc_insn *)realloc(p->code, (size_t)out * sizeof(bc_insn));
        if (shrunk) { p->code = shrunk; p->code_cap = out; }
    }

    free(is_target);
    free(old_to_new);
}

/* Fast line-dedup + semantic run-folding parser for large Type 4 PostScript streams
 * with low unique-line cardinality (e.g. thousands of repeated/mutated { ... } if lines).
 * Parses and symbolically summarizes each unique line once, then folds consecutive
 * semantically equivalent single-if or pair-if lines using rep_extra / PS_REP_PAIR_BIT. */
static bool ps_try_parse_line_folded(const uint8_t *src, size_t len, ps_ast_node *root,
                                     ps_ast_arena *arena, ps_ast_scratch *scr) {
    enum { LF_MAX_UNIQ = 128, LF_HT_SIZE = 256 };
    size_t start = 0;
    ps_skip_ws_comments(src, len, &start);
    if (start >= len || src[start] != '{') return false;
    start++;

    size_t end = len;
    while (end > start && (src[end - 1] == ' ' || src[end - 1] == '\t' ||
                           src[end - 1] == '\r' || src[end - 1] == '\n' ||
                           src[end - 1] == '\f' || src[end - 1] == '\0')) {
        end--;
    }
    if (end <= start || src[end - 1] != '}') return false;
    end--;

    if (!memchr(src + start, '\n', end - start)) return false;

    typedef struct {
        uint64_t hash;
        size_t off, len;
        ps_ast_node proc;
        uint8_t kind; /* 0 = generic, 1 = single if, 2 = pair of ifs */
        int cls;
        if_summary s1, s2;
    } lf_uniq;

    lf_uniq *uniqs = (lf_uniq *)calloc(LF_MAX_UNIQ, sizeof(lf_uniq));
    if (!uniqs) return false;
    int16_t ht[LF_HT_SIZE];
    for (int i = 0; i < LF_HT_SIZE; i++) ht[i] = -1;
    int n_uniq = 0;

    size_t seq_cap = 4096u, seq_len = 0;
    uint8_t *seq = (uint8_t *)malloc(seq_cap);
    if (!seq) { free(uniqs); return false; }

    size_t p = start;
    bool ok = true;
    while (p < end) {
        const uint8_t *nl = (const uint8_t *)memchr(src + p, '\n', end - p);
        size_t l1 = nl ? (size_t)(nl - src) : end;
        size_t l0 = p;
        p = nl ? (l1 + 1u) : end;
        while (l0 < l1 && (src[l0] == ' ' || src[l0] == '\t' || src[l0] == '\r' || src[l0] == '\f')) l0++;
        while (l1 > l0 && (src[l1 - 1] == ' ' || src[l1 - 1] == '\t' || src[l1 - 1] == '\r' || src[l1 - 1] == '\f')) l1--;
        if (l0 == l1) continue;
        size_t llen = l1 - l0;
        if (llen > 4096u || memchr(src + l0, '%', llen)) { ok = false; break; }

        uint64_t h = ps_fnv1a(src + l0, llen);
        int slot = (int)(h & (LF_HT_SIZE - 1));
        int uid = -1;
        while (ht[slot] >= 0) {
            int idx = ht[slot];
            if (uniqs[idx].hash == h && uniqs[idx].len == llen &&
                memcmp(src + uniqs[idx].off, src + l0, llen) == 0) {
                uid = idx;
                break;
            }
            slot = (slot + 1) & (LF_HT_SIZE - 1);
        }
        if (uid < 0) {
            if (n_uniq >= LF_MAX_UNIQ) { ok = false; break; }
            uid = n_uniq++;
            uniqs[uid].hash = h;
            uniqs[uid].off = l0;
            uniqs[uid].len = llen;
            ht[slot] = (int16_t)uid;
        }
        if (seq_len >= seq_cap) {
            seq_cap *= 2u;
            uint8_t *ns = (uint8_t *)realloc(seq, seq_cap);
            if (!ns) { ok = false; break; }
            seq = ns;
        }
        seq[seq_len++] = (uint8_t)uid;
    }

    if (!ok || seq_len < 16u || n_uniq == 0) {
        free(seq);
        free(uniqs);
        return false;
    }

    /* Parse each unique line once into AST (bodies allocated in caller's arena). */
    uint8_t lbuf[4100];
    for (int u = 0; u < n_uniq; u++) {
        size_t llen = uniqs[u].len;
        memcpy(lbuf, src + uniqs[u].off, llen);
        lbuf[llen] = '}';
        size_t pos = 0;
        ps_ast_scratch uscr = {0};
        bool pok = ps_parse_proc(lbuf, llen + 1u, &pos, &uniqs[u].proc, arena, &uscr, 0);
        free(uscr.items);
        if (!pok || pos != llen + 1u) {
            ok = false;
            break;
        }
    }

    if (!ok) {
        for (int u = 0; u < n_uniq; u++) free(uniqs[u].proc.u.proc.items);
        free(seq);
        free(uniqs);
        ps_ast_arena_free(arena);
        memset(arena, 0, sizeof(*arena));
        return false;
    }

    /* Check signed-zero observer across all unique lines for sound DAG equivalence. */
    bool allow_neg_dist = true;
    for (int u = 0; u < n_uniq; u++) {
        if (ast_has_signed_zero_observer(uniqs[u].proc.u.proc.items, uniqs[u].proc.u.proc.len)) {
            allow_neg_dist = false;
            break;
        }
    }

    sym_dag dag;
    dag_init(&dag);
    dag.allow_neg_add_dist = allow_neg_dist;

    for (int u = 0; u < n_uniq; u++) {
        const ps_ast_node *it = uniqs[u].proc.u.proc.items;
        int n = uniqs[u].proc.u.proc.len;
        uniqs[u].kind = 0;
        uniqs[u].cls = -1;
        if (n < 2) continue;
        int p0 = 0;
        while (p0 < n && is_straight_line_item(&it[p0])) p0++;
        if (p0 + 1 < n && it[p0].kind == PS_AST_PROC &&
            it[p0 + 1].kind == PS_AST_OP && it[p0 + 1].u.op == PS_OP_IF &&
            it[p0 + 1].rep_extra == 0) {
            if (p0 + 2 == n) {
                if (try_summarize_if(&dag, it, p0, it[p0].u.proc.items, it[p0].u.proc.len, &uniqs[u].s1)) {
                    uniqs[u].kind = 1;
                }
            } else {
                int p1 = p0 + 2;
                while (p1 < n && is_straight_line_item(&it[p1])) p1++;
                if (p1 + 2 == n && it[p1].kind == PS_AST_PROC &&
                    it[p1 + 1].kind == PS_AST_OP && it[p1 + 1].u.op == PS_OP_IF &&
                    it[p1 + 1].rep_extra == 0) {
                    if (try_summarize_if(&dag, it, p0, it[p0].u.proc.items, it[p0].u.proc.len, &uniqs[u].s1) &&
                        try_summarize_if(&dag, it + p0 + 2, p1 - (p0 + 2), it[p1].u.proc.items, it[p1].u.proc.len, &uniqs[u].s2)) {
                        uniqs[u].kind = 2;
                    }
                }
            }
        }
    }

    /* Group unique lines with identical if_summary (or pair of summaries) into classes. */
    for (int u = 0; u < n_uniq; u++) {
        if (uniqs[u].kind == 0) continue;
        uniqs[u].cls = u;
        for (int v = 0; v < u; v++) {
            if (uniqs[v].kind != uniqs[u].kind) continue;
            if (summaries_equal(&uniqs[u].s1, &uniqs[v].s1) &&
                (uniqs[u].kind == 1 || summaries_equal(&uniqs[u].s2, &uniqs[v].s2))) {
                uniqs[u].cls = uniqs[v].cls;
                break;
            }
        }
    }
    dag_free(&dag);

    /* Emit folded AST into scr. Track whether the previous emitted item was a
     * PS_OP_IF; if not (e.g. straight-line setup like "0 0 0" precedes a folded
     * run), emit the first line of the run unfolded so compile_proc_items can
     * split the preceding setup tokens from the loop condition. */
    scr->len = 0;
    bool prev_ended_if = false;
    size_t i = 0;
    while (i < seq_len) {
        int u = seq[i];
        uint8_t k = uniqs[u].kind;
        if (k == 1 || k == 2) {
            int cls = uniqs[u].cls;
            size_t j = i + 1u;
            while (j < seq_len && uniqs[seq[j]].kind == k && uniqs[seq[j]].cls == cls &&
                   (j - i) < 0x7FFFFFFEu) {
                j++;
            }
            size_t run = j - i;
            if (!prev_ended_if && ((k == 1 && run >= 3u) || (k == 2 && run >= 5u))) {
                const ps_ast_node *it = uniqs[u].proc.u.proc.items;
                int n = uniqs[u].proc.u.proc.len;
                for (int t = 0; t < n; t++) {
                    if (!ps_scr_push(scr, it[t])) { ok = false; break; }
                }
                if (!ok) break;
                i++;
                run--;
                prev_ended_if = true;
            }
            if (prev_ended_if && ((k == 1 && run >= 2u) || (k == 2 && run >= 4u))) {
                const ps_ast_node *it = uniqs[u].proc.u.proc.items;
                int n = uniqs[u].proc.u.proc.len;
                for (int t = 0; t < n; t++) {
                    if (!ps_scr_push(scr, it[t])) { ok = false; break; }
                }
                if (!ok) break;
                scr->items[scr->len - 1].rep_extra =
                    (k == 1) ? (uint32_t)(run - 1u) : (PS_REP_PAIR_BIT | (uint32_t)(run - 1u));
                prev_ended_if = true;
                i = j;
                continue;
            }
        }
        const ps_ast_node *it = uniqs[u].proc.u.proc.items;
        int n = uniqs[u].proc.u.proc.len;
        for (int t = 0; t < n; t++) {
            if (!ps_scr_push(scr, it[t])) { ok = false; break; }
        }
        if (!ok) break;
        prev_ended_if = (k == 1 || k == 2);
        i++;
    }

    for (int u = 0; u < n_uniq; u++) free(uniqs[u].proc.u.proc.items);
    free(seq);
    free(uniqs);

    if (!ok) {
        scr->len = 0;
        ps_ast_arena_free(arena);
        memset(arena, 0, sizeof(*arena));
        return false;
    }

    memset(root, 0, sizeof(*root));
    root->kind = PS_AST_PROC;
    if (scr->len > 0) {
        ps_ast_node *shrunk = (ps_ast_node *)realloc(scr->items, (size_t)scr->len * sizeof(ps_ast_node));
        root->u.proc.items = shrunk ? shrunk : scr->items;
        root->u.proc.len = scr->len;
        scr->items = NULL;
        scr->len = 0;
        scr->cap = 0;
    }
    return true;
}

#include "bp_int_run.h"
static bp_ps_prog *ps_compile_bytes(const uint8_t *src, size_t len) {
    /* Fast direct byte-level parser for long integer-recurrence Type 4 streams
     * (e.g. enigma: 4.5 MB / 100k steps), skipping 1.2M AST nodes & bytecode. */
    if (len >= 4096u) {
        bp_ps_prog *fprog = (bp_ps_prog *)calloc(1, sizeof(bp_ps_prog));
        if (fprog) {
            size_t ep_off = 0;
            if (ps_int_run_parse_bytes(src, len, fprog, &ep_off)) {
                size_t ep_len = len - ep_off;
                uint8_t *ep_buf = (uint8_t *)malloc(ep_len + 2u);
                if (ep_buf) {
                    ep_buf[0] = '{';
                    memcpy(ep_buf + 1u, src + ep_off, ep_len);
                    ep_buf[ep_len + 1u] = '\0';
                    ps_ast_node eroot;
                    ps_ast_arena earena = {0};
                    ps_ast_scratch escr = {0};
                    bool ok = ps_parse_program(ep_buf, ep_len + 1u, &eroot, &earena, &escr);
                    free(escr.items);
                    free(ep_buf);
                    if (ok && compile_proc_items(fprog, eroot.u.proc.items, eroot.u.proc.len, 0)) {
                        free(eroot.u.proc.items);
                        ps_ast_arena_free(&earena);
#if defined(__aarch64__)
                        ps_canon_compile_p1(fprog);
#endif
                        bc_optimize(fprog);
                        ps_compile_affine_epilogue(fprog);
                        for (int i = 0; i < fprog->code_len; i++) {
                            bc_insn *bi = &fprog->code[i];
                            bi->flat_op = (bi->kind == BC_OP) ? (uint8_t)(BC_OP_COUNT + bi->u.op) : bi->kind;
                        }
                        return fprog;
                    }
                    if (ok) free(eroot.u.proc.items);
                    ps_ast_arena_free(&earena);
                }
            }
            ps_prog_free(fprog);
        }
    }

    ps_ast_node root;
    ps_ast_arena arena = {0};
    ps_ast_scratch scr = {0};
    bool parsed = (len >= 16384u && ps_try_parse_line_folded(src, len, &root, &arena, &scr));
    if (!parsed && !ps_parse_program(src, len, &root, &arena, &scr)) {
        free(scr.items);
        ps_ast_arena_free(&arena);
        return NULL;
    }
    free(scr.items);

    bp_ps_prog *prog = (bp_ps_prog *)calloc(1, sizeof(bp_ps_prog));
    if (!prog) {
        free(root.u.proc.items);
        ps_ast_arena_free(&arena);
        return NULL;
    }

    if (!compile_proc_items(prog, root.u.proc.items, root.u.proc.len, 0)) {
        free(root.u.proc.items);
        ps_ast_arena_free(&arena);
        ps_prog_free(prog);
        return NULL;
    }

    /* Release the AST before running passes that allocate scratch/tables,
     * avoiding peak RSS overlap on large Type 4 programs (e.g. enigma). */
    free(root.u.proc.items);
    ps_ast_arena_free(&arena);
    ps_int_run_compile(prog);
#if defined(__aarch64__)
    ps_canon_compile_p1(prog);
#endif
    bc_optimize(prog);
    ps_compile_affine_epilogue(prog);
    for (int i = 0; i < prog->code_len; i++) {
        bc_insn *bi = &prog->code[i];
        bi->flat_op = (bi->kind == BC_OP) ? (uint8_t)(BC_OP_COUNT + bi->u.op) : bi->kind;
    }
    return prog;
}

static bool ps_is_odd_prime(uint32_t p) {
    if (p < 3u || (p & 1u) == 0u) return false;
    for (uint32_t q = 3u; q * q <= p; q += 2u) {
        if (p % q == 0u) return false;
    }
    return true;
}

static uint32_t ps_mod_pow(uint32_t a, uint32_t e, uint32_t p) {
    uint64_t r = 1u, b = a % p;
    while (e > 0u) {
        if (e & 1u) r = (r * b) % p;
        b = (b * b) % p;
        e >>= 1;
    }
    return (uint32_t)r;
}

static inline float ps_center_f32(uint32_t v, uint32_t p) {
    uint32_t half = p >> 1;
    return (v > half) ? (float)((int32_t)v - (int32_t)p) : (float)v;
}

static void ps_compile_affine_epilogue(bp_ps_prog *p) {
    if (!p || p->steps <= 0 || p->resume < 0 || p->resume >= p->code_len) return;
    typedef struct { double a, b, c; } aff_t;
    aff_t st[BP_PS_STACK_MAX];
    int sp = 2;
    st[0] = (aff_t){ 1.0, 0.0, 0.0 };
    st[1] = (aff_t){ 0.0, 1.0, 0.0 };
    for (int i = p->resume; i < p->code_len; i++) {
        const bc_insn *in = &p->code[i];
        if (in->kind == BC_PUSH_NUM) {
            if (sp >= BP_PS_STACK_MAX) return;
            st[sp++] = (aff_t){ 0.0, 0.0, in->u.num };
        } else if (in->kind == BC_OP) {
            switch (in->u.op) {
                case PS_OP_ADD:
                    if (sp < 2) return;
                    st[sp - 2].a += st[sp - 1].a;
                    st[sp - 2].b += st[sp - 1].b;
                    st[sp - 2].c += st[sp - 1].c;
                    sp--;
                    break;
                case PS_OP_SUB:
                    if (sp < 2) return;
                    st[sp - 2].a -= st[sp - 1].a;
                    st[sp - 2].b -= st[sp - 1].b;
                    st[sp - 2].c -= st[sp - 1].c;
                    sp--;
                    break;
                case PS_OP_NEG:
                    if (sp < 1) return;
                    st[sp - 1].a = -st[sp - 1].a;
                    st[sp - 1].b = -st[sp - 1].b;
                    st[sp - 1].c = -st[sp - 1].c;
                    break;
                case PS_OP_MUL: {
                    if (sp < 2) return;
                    aff_t x = st[sp - 2], y = st[sp - 1];
                    if (y.a == 0.0 && y.b == 0.0) {
                        st[sp - 2] = (aff_t){ x.a * y.c, x.b * y.c, x.c * y.c };
                    } else if (x.a == 0.0 && x.b == 0.0) {
                        st[sp - 2] = (aff_t){ y.a * x.c, y.b * x.c, y.c * x.c };
                    } else return;
                    sp--;
                    break;
                }
                case PS_OP_DIV: {
                    if (sp < 2) return;
                    aff_t x = st[sp - 2], y = st[sp - 1];
                    if (y.a != 0.0 || y.b != 0.0 || y.c == 0.0) return;
                    st[sp - 2] = (aff_t){ x.a / y.c, x.b / y.c, x.c / y.c };
                    sp--;
                    break;
                }
                case PS_OP_DUP:
                    if (sp < 1 || sp >= BP_PS_STACK_MAX) return;
                    st[sp] = st[sp - 1];
                    sp++;
                    break;
                case PS_OP_POP:
                    if (sp < 1) return;
                    sp--;
                    break;
                case PS_OP_EXCH: {
                    if (sp < 2) return;
                    aff_t t = st[sp - 1]; st[sp - 1] = st[sp - 2]; st[sp - 2] = t;
                    break;
                }
                case PS_OP_INDEX: {
                    if (sp < 1) return;
                    aff_t idx = st[--sp];
                    if (idx.a != 0.0 || idx.b != 0.0) return;
                    int k = (int)idx.c;
                    if (k < 0 || k >= sp || sp >= BP_PS_STACK_MAX) return;
                    st[sp] = st[sp - 1 - k];
                    sp++;
                    break;
                }
                case PS_OP_ROLL: {
                    if (sp < 2) return;
                    aff_t jj = st[--sp], nn = st[--sp];
                    if (jj.a != 0.0 || jj.b != 0.0 || nn.a != 0.0 || nn.b != 0.0) return;
                    int n = (int)nn.c, j = (int)jj.c;
                    if (n < 0 || n > sp) return;
                    if (n > 1) {
                        j = ((j % n) + n) % n;
                        if (j > 0) {
                            aff_t tmp[BP_PS_STACK_MAX];
                            int base = sp - n;
                            for (int k = 0; k < n; k++) tmp[(k + j) % n] = st[base + k];
                            for (int k = 0; k < n; k++) st[base + k] = tmp[k];
                        }
                    }
                    break;
                }
                case PS_OP_COPY: {
                    if (sp < 1) return;
                    aff_t nn = st[--sp];
                    if (nn.a != 0.0 || nn.b != 0.0) return;
                    int n = (int)nn.c;
                    if (n < 0 || n > sp || sp + n > BP_PS_STACK_MAX) return;
                    for (int k = 0; k < n; k++) st[sp + k] = st[sp - n + k];
                    sp += n;
                    break;
                }
                default:
                    return;
            }
        } else {
            return;
        }
    }
    if (sp < 1 || sp > 4) return;
    p->ep_affine = true;
    p->ep_nout = sp;
    for (int k = 0; k < sp; k++) {
        p->ep_a[k] = st[k].a;
        p->ep_b[k] = st[k].b;
        p->ep_c[k] = st[k].c;
    }
}

static void ps_canon_compile_p1(bp_ps_prog *prog) {
    if (!prog || !prog->bias || !prog->coef || !prog->step_xor) return;
    int p2 = prog->phase2_start;
    if (p2 < 1000 || prog->divisor < 3 || prog->divisor > 4096) return;
    if (prog->steps_bmin < 0) return;
    uint32_t p = (uint32_t)prog->divisor;
    if (!ps_is_odd_prime(p)) return;
    double H = 0.5 * (double)p + 3.0;
    if (H * H + 0.5 * (double)p * H + 0.5 * (double)p >= 16777216.0) return;

    int n_quad = 0;
    for (int i = 0; i < p2; i++) {
        if (prog->step_xor[i]) return;
        if (prog->coef[i] < 0) n_quad++;
    }
    if (n_quad <= 0 || n_quad * 5 >= p2 * 4) return;

    typedef struct { uint8_t is_sw; uint32_t a_lin, d_coef, c_const; } c_round;
    c_round *rds = (c_round *)malloc((size_t)(n_quad * 2 + 2) * sizeof(c_round));
    if (!rds) return;
    int nr = 0;

    uint32_t M0[6] = { 1u, 0u, 0u, 0u, 1u, 0u };
    int i = 0;
    while (i < p2 && prog->coef[i] >= 0) {
        uint32_t c = (uint32_t)(prog->coef[i] % (int)p);
        uint32_t k = (uint32_t)(prog->bias[i] % (int)p);
        uint32_t nA = (uint32_t)((M0[0] + (uint64_t)c * M0[3]) % p);
        uint32_t nB = (uint32_t)((M0[1] + (uint64_t)c * M0[4]) % p);
        uint32_t nE = (uint32_t)((M0[2] + (uint64_t)c * M0[5] + k) % p);
        M0[0] = M0[3]; M0[1] = M0[4]; M0[2] = M0[5];
        M0[3] = nA;    M0[4] = nB;    M0[5] = nE;
        i++;
    }

    uint32_t al = 1u, ga = 1u, la = 0u, mu = 0u;
    while (i < p2) {
        uint32_t kq = (uint32_t)(prog->bias[i] % (int)p);
        i++;
        uint32_t M[6] = { 1u, 0u, 0u, 0u, 1u, 0u };
        while (i < p2 && prog->coef[i] >= 0) {
            uint32_t c = (uint32_t)(prog->coef[i] % (int)p);
            uint32_t k = (uint32_t)(prog->bias[i] % (int)p);
            uint32_t nA = (uint32_t)((M[0] + (uint64_t)c * M[3]) % p);
            uint32_t nB = (uint32_t)((M[1] + (uint64_t)c * M[4]) % p);
            uint32_t nE = (uint32_t)((M[2] + (uint64_t)c * M[5] + k) % p);
            M[0] = M[3]; M[1] = M[4]; M[2] = M[5];
            M[3] = nA;   M[4] = nB;   M[5] = nE;
            i++;
        }
        uint32_t A = M[0], B = M[1], E = M[2], C = M[3], D = M[4], F = M[5];
        if (D != 0u) {
            uint32_t S = (uint32_t)(((uint64_t)D * al % p) * al % p);
            uint32_t invS = ps_mod_pow(S, p - 2u, p);
            uint32_t invD = ps_mod_pow(D, p - 2u, p);
            uint32_t a_lin = (uint32_t)((((uint64_t)C * al + (uint64_t)D * la) % p) * invS % p);
            uint32_t d_coef = (uint32_t)(((uint64_t)D * ga % p) * invS % p);
            uint32_t c_const = (uint32_t)((((uint64_t)D * ((mu + kq) % p) + F) % p) * invS % p);
            rds[nr++] = (c_round){ 0u, a_lin, d_coef, c_const };
            uint32_t ad = (uint32_t)((uint64_t)A * D % p);
            uint32_t bc = (uint32_t)((uint64_t)B * C % p);
            uint32_t det = (ad >= bc) ? (ad - bc) : (ad + p - bc);
            uint32_t ga_n = (uint32_t)(((uint64_t)det * invD % p) * al % p);
            uint32_t la_n = (uint32_t)(((uint64_t)B * invD % p) * S % p);
            uint32_t bf_d = (uint32_t)(((uint64_t)B * invD % p) * F % p);
            uint32_t mu_n = (E >= bf_d) ? (E - bf_d) : (E + p - bf_d);
            al = S; ga = ga_n; la = la_n; mu = mu_n;
        } else {
            uint32_t S = (uint32_t)((uint64_t)al * al % p);
            uint32_t invS = ps_mod_pow(S, p - 2u, p);
            uint32_t a_lin = (uint32_t)((uint64_t)la * invS % p);
            uint32_t d_coef = (uint32_t)((uint64_t)ga * invS % p);
            uint32_t c_const = (uint32_t)((uint64_t)((mu + kq) % p) * invS % p);
            rds[nr++] = (c_round){ 0u, a_lin, d_coef, c_const };
            uint32_t cal = (uint32_t)((uint64_t)C * al % p);
            uint32_t c_swap = (uint32_t)((uint64_t)F * ps_mod_pow(cal, p - 2u, p) % p);
            rds[nr++] = (c_round){ 1u, 0u, 1u, c_swap };
            uint32_t al_n = cal;
            uint32_t ga_n = (uint32_t)((uint64_t)B * S % p);
            uint32_t la_n = (uint32_t)((uint64_t)A * al % p);
            uint32_t aal_cs = (uint32_t)((uint64_t)la_n * c_swap % p);
            uint32_t mu_n = (E >= aal_cs) ? (E - aal_cs) : (E + p - aal_cs);
            al = al_n; ga = ga_n; la = la_n; mu = mu_n;
        }
    }

    uint32_t *sh = (uint32_t *)calloc((size_t)(nr + 2), sizeof(uint32_t));
    if (!sh) { free(rds); return; }
    uint32_t inv2 = (p + 1u) >> 1;
    int n_swaps = 0;
    for (int r = 0; r < nr; r++) {
        if (rds[r].is_sw == 0u) sh[r + 1] = (uint32_t)((uint64_t)rds[r].a_lin * inv2 % p);
        else n_swaps++;
    }
    uint32_t n_seg = (uint32_t)(n_swaps + 1);
    size_t total_f2 = (size_t)n_seg + (size_t)(nr - n_swaps);
    float *fs = (float *)malloc(total_f2 * 2u * sizeof(float));
    bp_canon_p1 *cp = (bp_canon_p1 *)calloc(1, sizeof(bp_canon_p1));
    if (!fs || !cp) { free(fs); free(cp); free(sh); free(rds); return; }

    uint32_t seg = 0u, pos = n_seg;
    for (int r = 0; r < nr; r++) {
        if (rds[r].is_sw == 0u) {
            uint64_t pos_part = (uint64_t)rds[r].c_const + sh[r + 2];
            uint64_t neg_part = ((uint64_t)sh[r + 1] * sh[r + 1] + (uint64_t)rds[r].d_coef * sh[r]) % p;
            uint32_t k_new = (uint32_t)((pos_part + p - neg_part) % p);
            fs[pos * 2u + 0u] = ps_center_f32(k_new, p);
            fs[pos * 2u + 1u] = ps_center_f32(rds[r].d_coef, p);
            pos++;
        } else {
            uint32_t k_new = (uint32_t)(((uint64_t)rds[r].c_const + sh[r + 2] + p - sh[r]) % p);
            uint32_t seg_end = pos;
            memcpy(&fs[seg * 2u + 0u], &seg_end, sizeof(uint32_t));
            fs[seg * 2u + 1u] = ps_center_f32(k_new, p);
            seg++;
        }
    }
    uint32_t final_end = pos;
    memcpy(&fs[seg * 2u + 0u], &final_end, sizeof(uint32_t));
    fs[seg * 2u + 1u] = 0.0f;

    cp->d = p;
    cp->nseg = n_seg;
    cp->A0 = M0[0]; cp->B0 = M0[1]; cp->E0 = M0[2];
    cp->C0 = M0[3]; cp->D0 = M0[4]; cp->F0 = (M0[5] + sh[1]) % p;
    cp->al = al; cp->ga = ga; cp->la = la;
    uint32_t ga_s = (uint32_t)((uint64_t)ga * sh[nr] % p);
    cp->mu = (mu >= ga_s) ? (mu - ga_s) : (mu + p - ga_s);
    cp->fsteps = fs;
    cp->nfsteps = total_f2;
    prog->canon_p1 = cp;
    free(sh);
    free(rds);
}

/* =========================================================================
 * Type 4 Runtime: Bytecode VM + Register-IR + Early Exit + Brent Detection
 * ========================================================================= */

static inline void exec_ir_range(const ir_insn *insns, int start, int end, double *reg) {
    for (int i = start; i < end; i++) {
        const ir_insn *in = &insns[i];
        double a = reg[in->a];
        double b = reg[in->b];
        switch (in->op) {
            case IR_NEG:      reg[in->dst] = -a; break;
            case IR_ABS:      reg[in->dst] = fabs(a); break;
            case IR_SQRT:     reg[in->dst] = (a >= 0.0) ? sqrt(a) : 0.0; break;
            case IR_SIN:      reg[in->dst] = sin(a * BP_PS_DEG_TO_RAD); break;
            case IR_COS:      reg[in->dst] = cos(a * BP_PS_DEG_TO_RAD); break;
            case IR_EXP:      reg[in->dst] = pow(a, b); break;
            case IR_LN:       reg[in->dst] = (a > 0.0) ? log(a) : 0.0; break;
            case IR_LOG:      reg[in->dst] = (a > 0.0) ? log10(a) : 0.0; break;
            case IR_FLOOR:    reg[in->dst] = floor(a); break;
            case IR_CEIL:     reg[in->dst] = ceil(a); break;
            case IR_ROUND:    reg[in->dst] = ps_round_val(a); break;
            case IR_TRUNC:    reg[in->dst] = trunc(a); break;
            case IR_CVI:      reg[in->dst] = (double)(int64_t)a; break;
            case IR_ADD:      reg[in->dst] = a + b; break;
            case IR_SUB:      reg[in->dst] = a - b; break;
            case IR_MUL:      reg[in->dst] = a * b; break;
            case IR_DIV:      reg[in->dst] = (b != 0.0) ? (a / b) : 0.0; break;
            case IR_IDIV:     reg[in->dst] = ((int64_t)b != 0) ? (double)((int64_t)a / (int64_t)b) : 0.0; break;
            case IR_MOD:      reg[in->dst] = ((int64_t)b != 0) ? (double)((int64_t)a % (int64_t)b) : 0.0; break;
            case IR_ATAN:     reg[in->dst] = ps_atan_deg(a, b); break;
            case IR_EQ:       reg[in->dst] = (a == b) ? 1.0 : 0.0; break;
            case IR_LT:       reg[in->dst] = (a < b) ? 1.0 : 0.0; break;
            case IR_LNOT:     reg[in->dst] = (a == 0.0) ? 1.0 : 0.0; break;
            case IR_LAND:     reg[in->dst] = (a != 0.0 && b != 0.0) ? 1.0 : 0.0; break;
            case IR_LOR:      reg[in->dst] = (a != 0.0 || b != 0.0) ? 1.0 : 0.0; break;
            case IR_LXOR:     reg[in->dst] = ((a != 0.0) != (b != 0.0)) ? 1.0 : 0.0; break;
            case IR_BNOT:     reg[in->dst] = (double)(~(int32_t)a); break;
            case IR_BAND:     reg[in->dst] = (double)((int32_t)a & (int32_t)b); break;
            case IR_BOR:      reg[in->dst] = (double)((int32_t)a | (int32_t)b); break;
            case IR_BXOR:     reg[in->dst] = (double)((int32_t)a ^ (int32_t)b); break;
            case IR_BITSHIFT: reg[in->dst] = ps_bitshift_val(a, b); break;
            case IR_SELECT:   reg[in->dst] = (reg[in->a] != 0.0) ? reg[in->b] : reg[in->c]; break;
            case IR_FMA:      reg[in->dst] = a * b + reg[in->c]; break;
        }
    }
}
/* Match register dependencies symbolically, never coefficients or iteration counts.
 * Returns 0 = no match, or ((y_mode << 4) | (x_mode + 1)):
 *   x_mode: 0 = m2*(y*x), 1 = |m2*(y*x)|, 2 = m2*(|x|*y), 3 = m2*(x*|y|), 4 = m2*(|x|*|y|)
 *   y_mode: 0 = (y^2 - x^2), 1 = |y^2 - x^2|. */
static int pair_quadratic(const repeat_if_info *a) {
    const repeat_if_info *b = a + 1;
    if (a->R != 5 || a->n_consts != 2 ||
        a->n_cond_insns != 4 || a->cond_reg != 10 || a->n_insns < 9 || a->n_insns > 14 ||
        a->total_regs > 24 ||
        b->n_consts != 3 || b->n_insns != 6 || b->n_cond_insns != 6 ||
        b->cond_reg != 10 || b->out_regs[0] != 0 || b->out_regs[1] != 4) return 0;
    static const ir_insn cond4[] = {
        {IR_MUL,7,0,0,0}, {IR_MUL,8,1,1,0}, {IR_ADD,9,7,8,0}, {IR_LT,10,9,5,0}
    };
    static const ir_insn reset[] = {
        {IR_MUL,5,0,3,0}, {IR_SIN,6,5,0,0}, {IR_MUL,7,1,3,0},
        {IR_SIN,8,7,0,0}, {IR_MUL,9,6,8,0}, {IR_LT,10,2,9,0}
    };
    for (int i = 0; i < 4; i++) {
        const ir_insn *p = &cond4[i], *q = &a->insns[i];
        if (p->op != q->op || p->dst != q->dst) return 0;
        if (i == 2) {
            if (!((q->a == 7 && q->b == 8) || (q->a == 8 && q->b == 7))) return 0;
        } else if (p->a != q->a || p->b != q->b) return 0;
    }
    for (int i = 0; i < b->n_insns; i++) {
        const ir_insn *p = &reset[i], *q = &b->insns[i];
        if (p->op != q->op || p->dst != q->dst || p->a != q->a ||
            (p->op != IR_SIN && p->b != q->b)) return 0;
    }
    enum {
        T_NONE = 0, T_X, T_Y, T_CX, T_CY, T_M2, T_XX, T_YY,
        T_AX, T_AY, T_XY, T_AXY, T_XAY, T_AXAY,
        T_TERM0, T_TERM1, T_TERM2, T_TERM3, T_TERM4,
        T_XOUT0, T_XOUT1, T_XOUT2, T_XOUT3, T_XOUT4,
        T_DIFF, T_ADIFF, T_YOUT0, T_YOUT1
    };
    int tag[24] = {0};
    tag[0] = T_X; tag[1] = T_Y; tag[3] = T_CX; tag[4] = T_CY; tag[6] = T_M2;
    tag[7] = T_XX; tag[8] = T_YY;
    for (int i = 4; i < a->n_insns; i++) {
        const ir_insn *q = &a->insns[i];
        if (q->dst < 0 || q->dst >= 24) return 0;
        int ta = (q->a >= 0 && q->a < 24) ? tag[q->a] : T_NONE;
        int tb = (q->b >= 0 && q->b < 24) ? tag[q->b] : T_NONE;
        int out = T_NONE;
        if (q->op == IR_ABS) {
            if (ta == T_X) out = T_AX;
            else if (ta == T_Y) out = T_AY;
            else if (ta == T_TERM0) out = T_TERM1;
            else if (ta == T_XY) out = T_AXAY;
            else if (ta == T_DIFF) out = T_ADIFF;
        } else if (q->op == IR_MUL) {
            if ((ta == T_X && tb == T_Y) || (ta == T_Y && tb == T_X)) out = T_XY;
            else if ((ta == T_AX && tb == T_Y) || (ta == T_Y && tb == T_AX)) out = T_AXY;
            else if ((ta == T_X && tb == T_AY) || (ta == T_AY && tb == T_X)) out = T_XAY;
            else if ((ta == T_AX && tb == T_AY) || (ta == T_AY && tb == T_AX)) out = T_AXAY;
            else if ((ta == T_M2 && tb == T_XY) || (ta == T_XY && tb == T_M2)) out = T_TERM0;
            else if ((ta == T_M2 && tb == T_AXY) || (ta == T_AXY && tb == T_M2)) out = T_TERM2;
            else if ((ta == T_M2 && tb == T_XAY) || (ta == T_XAY && tb == T_M2)) out = T_TERM3;
            else if ((ta == T_M2 && tb == T_AXAY) || (ta == T_AXAY && tb == T_M2)) out = T_TERM4;
        } else if (q->op == IR_SUB) {
            if (ta == T_YY && tb == T_XX) out = T_DIFF;
            else if (ta == T_XX && tb == T_YY) out = T_DIFF; /* only valid if followed by ABS; checked below */
        } else if (q->op == IR_ADD) {
            if (ta == T_CX && tb >= T_TERM0 && tb <= T_TERM4) out = T_XOUT0 + (tb - T_TERM0);
            else if (tb == T_CX && ta >= T_TERM0 && ta <= T_TERM4) out = T_XOUT0 + (ta - T_TERM0);
            else if ((ta == T_CY && tb == T_DIFF) || (tb == T_CY && ta == T_DIFF)) out = T_YOUT0;
            else if ((ta == T_CY && tb == T_ADIFF) || (tb == T_CY && ta == T_ADIFF)) out = T_YOUT1;
        }
        if (out == T_NONE) return 0;
        /* Reject xx - yy unless wrapped in ABS */
        if (q->op == IR_SUB && ta == T_XX && tb == T_YY) {
            bool used_by_abs = false;
            for (int k = i + 1; k < a->n_insns; k++) {
                if (a->insns[k].op == IR_ABS && a->insns[k].a == q->dst) used_by_abs = true;
            }
            if (!used_by_abs) return 0;
        }
        tag[q->dst] = out;
    }
    int tx = (a->out_regs[0] >= 0 && a->out_regs[0] < 24) ? tag[a->out_regs[0]] : T_NONE;
    int ty = (a->out_regs[1] >= 0 && a->out_regs[1] < 24) ? tag[a->out_regs[1]] : T_NONE;
    if (tx < T_XOUT0 || tx > T_XOUT4) return 0;
    if (ty != T_YOUT0 && ty != T_YOUT1) return 0;
    int x_mode = tx - T_XOUT0;
    int y_mode = (ty == T_YOUT1) ? 1 : 0;
    return (y_mode << 4) | (x_mode + 1);
}

/* Bound the product near equal-sign extrema. For angular distances a,b
 * in radians (at most pi/2), cos(a)cos(b) <= exp(-(a*a+b*b)/2)
 * and >= 1-(a*a+b*b)/2. Keep a wide margin for range reduction and
 * use the original comparison throughout the undecided annulus. */
static inline double bp_exact_mul(double a, double b);

static inline bool pair_sine_gt_z(double x, double y, double sc, double threshold,
                                  double z_hi, double a_hi) {
    double u = bp_exact_mul(x, sc);
    if (threshold >= 0.5 && fabs(u) < 1e6) {
        double p = u - 360.0 * rint(u * (1.0 / 360.0));
        double a = fabs(p) - 90.0;
        if (fabs(a) > a_hi) return false;
        double v = bp_exact_mul(y, sc);
        if (fabs(v) < 1e6) {
            double q = v - 360.0 * rint(v * (1.0 / 360.0));
            if (p * q <= 0.0) return false;
            double b = fabs(q) - 90.0;
            double z = (a * a + b * b) * (0.5 * BP_PS_DEG_TO_RAD * BP_PS_DEG_TO_RAD);
            if (z > z_hi) return false;
            if (1.0 - z > threshold + 1e-8) return true;
        }
        return threshold < sin(u * BP_PS_DEG_TO_RAD) * sin(v * BP_PS_DEG_TO_RAD);
    }
    double v = bp_exact_mul(y, sc);
    return threshold < sin(u * BP_PS_DEG_TO_RAD) * sin(v * BP_PS_DEG_TO_RAD);
}

static inline bool pair_sine_gt(double u, double v, double threshold) {
    double z_hi = (threshold >= 0.8) ? 0.224 : ((threshold >= 0.5) ? (-log(threshold) + 1e-5) : 0.0);
    double a_hi = (z_hi > 0.0) ? (sqrt(2.0 * z_hi) / BP_PS_DEG_TO_RAD + 1e-4) : 180.0;
    return pair_sine_gt_z(u, v, 1.0, threshold, z_hi, a_hi);
}

/* Exact single-rounded multiply: prevent contraction into the following add
 * even when the translation unit is built with contraction enabled. */
static inline double bp_exact_mul(double a, double b) {
    double r = a * b;
#if defined(__aarch64__)
    __asm__("" : "+w"(r));
#elif defined(__x86_64__)
    __asm__("" : "+x"(r));
#else
    volatile double v = r;
    r = v;
#endif
    return r;
}
/* Keep one rounded step separate from the next one, even when the build
 * allows contraction and reassociation (GCC ignores the clang pragmas). */
static inline double bp_exact_step(double r) {
#if defined(__aarch64__)
    __asm__("" : "+w"(r));
#elif defined(__x86_64__) || defined(__i386__)
    __asm__("" : "+x"(r));
#else
    volatile double v = r;
    r = v;
#endif
    return r;
}
static inline double bp_exact_sub(double a, double b) {
    return bp_exact_step(a - b);
}
static inline __attribute__((unused)) int bp_bits_eq2(double ax, double ay, uint64_t bx, uint64_t by) {
    uint64_t ux, uy;
    memcpy(&ux, &ax, 8);
    memcpy(&uy, &ay, 8);
    return ux == bx && uy == by;
}
static inline uint64_t bp_dbits(double v) {
    uint64_t u;
    memcpy(&u, &v, 8);
    return u;
}

/* Fully specialised quadratic pair: fixed transition and sine guard.
 * Identical IEEE results to the generic register-IR path; replaces the
 * power-of-two Brent snapshots with an O(1) state-hash history so that a
 * cycle is recognised the first time a state repeats, skipping whole cycles
 * immediately instead of after the snapshot window doubles. */
static bool esc_newton_fixed_point_out(int x_mode, bool use_abs, double m2, double bound,
                                       double zx, double zy, double cx, double cy,
                                       double *out_ax, double *out_ay, double *out_R, double *out_l);

static int exec_pair_quad(const repeat_if_info *a, double *stack, uint8_t *types, int sp, int qkind);

#if defined(__aarch64__)
static inline float64x2_t bp_exact_f64x2(float64x2_t v) {
    __asm__("" : "+w"(v));
    return v;
}

/* 4-lane NEON vectorised quadratic pair evaluator (2x float64x2_t).
 * 100% bit-exact IEEE-754 results matching scalar exec_pair_quad. */
static void exec_pair_quad4(const repeat_if_info *a, v4d *stack4, uint8_t (*is_bool4)[4], int sp, int qkind) {
    const int x_mode = (qkind & 0xF) - 1;
    const bool use_abs = (qkind >> 4) != 0;
    const double rad = a[0].consts[0], m2 = a[0].consts[1];
    const double thr = a[1].consts[0], sc = a[1].consts[1], yset = a[1].consts[2];
    const double z_hi = (thr > 0.0 && thr < 1.0) ? (-log(thr) + 2e-4) : 0.0;
    const double a_hi = (z_hi > 0.0) ? (sqrt(2.0 * z_hi) / BP_PS_DEG_TO_RAD + 1e-4) : 180.0;
    const uint64_t total_left = a->repeat_count;

    double lx[4], ly[4], lcnt[4], lcx[4], lcy[4];
    int lwritten[4] = { 0, 0, 0, 0 };
    uint64_t lactive = 0;

    for (int l = 0; l < 4; l++) {
        lx[l] = stack4[sp - 1][l];
        ly[l] = stack4[sp - 2][l];
        lcnt[l] = stack4[sp - 3][l];
        lcx[l] = stack4[sp - 4][l];
        lcy[l] = stack4[sp - 5][l];
        /* Fast exit for already-escaped lanes */
        double sum = bp_exact_mul(ly[l], ly[l]) + bp_exact_mul(lx[l], lx[l]);
        if (!(sum < rad) && !pair_sine_gt_z(lx[l], ly[l], sc, thr, z_hi, a_hi)) {
            continue;
        }
        /* Fast exact period-1..4 cycle check (O(1)): if the orbit already converged
         * to an exact periodic cycle of length P <= 4 during a prior escape loop and
         * none of the P points escape or trigger the sine trap, retire immediately! */
        if (sum < rad && total_left >= 2) {
            double cx_p[4], cy_p[4];
            double px_c = lx[l], py_c = ly[l];
            bool trapped_ok = true;
            int found_p = 0;
            for (int p = 1; p <= 4 && (uint64_t)p <= total_left; p++) {
                double ax_fp = (x_mode == 2 || x_mode == 4) ? fabs(px_c) : px_c;
                double ay_fp = (x_mode == 3 || x_mode == 4) ? fabs(py_c) : py_c;
                double t_fp = bp_exact_mul(m2, bp_exact_mul(ay_fp, ax_fp));
                if (x_mode == 1) t_fp = fabs(t_fp);
                double d_fp = bp_exact_sub(bp_exact_mul(py_c, py_c), bp_exact_mul(px_c, px_c));
                if (use_abs) d_fp = fabs(d_fp);
                double nx_fp = bp_exact_step(lcx[l] + t_fp);
                double ny_fp = bp_exact_step(lcy[l] + d_fp);
                if (pair_sine_gt_z(nx_fp, ny_fp, sc, thr, z_hi, a_hi)) {
                    trapped_ok = false;
                    break;
                }
                cx_p[p - 1] = nx_fp;
                cy_p[p - 1] = ny_fp;
                if (nx_fp == lx[l] && ny_fp == ly[l]) {
                    found_p = p;
                    break;
                }
                if (!(bp_exact_mul(ny_fp, ny_fp) + bp_exact_mul(nx_fp, nx_fp) < rad)) {
                    trapped_ok = false;
                    break;
                }
                px_c = nx_fp;
                py_c = ny_fp;
            }
            if (trapped_ok && found_p > 0) {
                int idx = (int)((total_left - 1ULL) % (uint64_t)found_p);
                lx[l] = cx_p[idx];
                ly[l] = cy_p[idx];
                lcnt[l] += (double)total_left;
                lwritten[l] = 3;
                continue;
            }
        }
        /* Contraction certificate */
        if (total_left >= 64 && thr > 0.0 && fabs(sc) <= 1e7) {
            double ax, ay, R, l_lip;
            if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx[l], ly[l], lcx[l], lcy[l], &ax, &ay, &R, &l_lip)) {
                double rx = fmod(ax * sc, 360.0), ry = fmod(ay * sc, 360.0);
                double sa = fabs(sin(rx * BP_PS_DEG_TO_RAD));
                double sb = fabs(sin(ry * BP_PS_DEG_TO_RAD));
                double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                    lx[l] = ax; ly[l] = ay; lcnt[l] += (double)total_left;
                    lwritten[l] = 3;
                    continue;
                }
            }
        }
        lactive |= (1ULL << l);
    }

    if (lactive == 0) goto write_back;

    /* If only 1 lane is active or threshold < 0.5, run scalar directly */
    if ((lactive & (lactive - 1)) == 0 || thr < 0.5) {
        for (int l = 0; l < 4; l++) {
            if (!(lactive & (1ULL << l))) continue;
            double v[5] = { lcy[l], lcx[l], lcnt[l], ly[l], lx[l] };
            int w = exec_pair_quad(a, v, NULL, 5, qkind);
            if (w > lwritten[l]) lwritten[l] = w;
            lx[l] = v[4]; ly[l] = v[3]; lcnt[l] = v[2];
        }
        goto write_back;
    }

    {
        float64x2_t x0 = vld1q_f64(lx),     x1 = vld1q_f64(lx + 2);
        float64x2_t y0 = vld1q_f64(ly),     y1 = vld1q_f64(ly + 2);
        float64x2_t cnt0 = vld1q_f64(lcnt), cnt1 = vld1q_f64(lcnt + 2);
        const float64x2_t cx0 = vld1q_f64(lcx), cx1 = vld1q_f64(lcx + 2);
        const float64x2_t cy0 = vld1q_f64(lcy), cy1 = vld1q_f64(lcy + 2);
        const float64x2_t v_rad = vdupq_n_f64(rad);
        const float64x2_t v_m2  = vdupq_n_f64(m2);
        const float64x2_t v_one = vdupq_n_f64(1.0);
        const float64x2_t v_zero = vdupq_n_f64(0.0);
        const float64x2_t v_sc360 = vdupq_n_f64(sc * (1.0 / 360.0));
        const float64x2_t v_q25 = vdupq_n_f64(0.25);
        const float64x2_t v_1e6_norm = vdupq_n_f64(1e6 / 360.0);
        const float64x2_t v_zhi_norm = vdupq_n_f64(z_hi / (2.0 * 3.14159265358979323846 * 3.14159265358979323846) + 1e-6);

        uint64_t act_arr[4] = {
            (lactive & 1u) ? ~0ULL : 0ULL,
            (lactive & 2u) ? ~0ULL : 0ULL,
            (lactive & 4u) ? ~0ULL : 0ULL,
            (lactive & 8u) ? ~0ULL : 0ULL
        };
        uint64x2_t act0 = vld1q_u64(act_arr);
        uint64x2_t act1 = vld1q_u64(act_arr + 2);
        uint64x2_t any_m0 = vdupq_n_u64(0), any_m1 = vdupq_n_u64(0);

        /* Brent cycle detection state per lane (all in NEON registers) */
        float64x2_t sx0 = x0, sx1 = x1, sy0 = y0, sy1 = y1;
        uint64x2_t adv0 = vdupq_n_u64(0), adv1 = vdupq_n_u64(0);
        uint64_t b_power = 1, b_period = 0;

        uint64_t left = total_left;
        while (left > 0 && lactive != 0) {
            if ((lactive & (lactive - 1)) == 0) {
                uint64_t am[4];
                vst1q_u64(am, any_m0); vst1q_u64(am + 2, any_m1);
                for (int l = 0; l < 4; l++) if (am[l]) lwritten[l] = 3;
                vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
                vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
                vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
                int l = __builtin_ctzll(lactive);
                repeat_if_info tmp_a[2] = { a[0], a[1] };
                tmp_a[0].repeat_count = left;
                double v[5] = { lcy[l], lcx[l], lcnt[l], ly[l], lx[l] };
                int w = exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                if (w > lwritten[l]) lwritten[l] = w;
                lx[l] = v[4]; ly[l] = v[3]; lcnt[l] = v[2];
                goto write_back;
            }
            left--;
            float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0));
            float64x2_t yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
            float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1));
            float64x2_t yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
            uint64x2_t m0 = vandq_u64(vcltq_f64(vaddq_f64(yy0, xx0), v_rad), act0);
            uint64x2_t m1 = vandq_u64(vcltq_f64(vaddq_f64(yy1, xx1), v_rad), act1);

            float64x2_t t0, t1;
            if (x_mode == 1) {
                t0 = vabsq_f64(bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y0, x0)))));
                t1 = vabsq_f64(bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y1, x1)))));
            } else if (x_mode == 0) {
                t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y0, x0))));
                t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y1, x1))));
            } else if (x_mode == 2) {
                t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y0, vabsq_f64(x0)))));
                t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y1, vabsq_f64(x1)))));
            } else if (x_mode == 3) {
                t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y0), x0))));
                t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y1), x1))));
            } else {
                t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y0), vabsq_f64(x0)))));
                t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y1), vabsq_f64(x1)))));
            }
            float64x2_t d0 = bp_exact_f64x2(vsubq_f64(yy0, xx0));
            float64x2_t d1 = bp_exact_f64x2(vsubq_f64(yy1, xx1));
            if (use_abs) { d0 = vabsq_f64(d0); d1 = vabsq_f64(d1); }

            x0 = vbslq_f64(m0, vaddq_f64(cx0, t0), x0);
            y0 = vbslq_f64(m0, vaddq_f64(cy0, d0), y0);
            cnt0 = vaddq_f64(cnt0, vbslq_f64(m0, v_one, v_zero));
            x1 = vbslq_f64(m1, vaddq_f64(cx1, t1), x1);
            y1 = vbslq_f64(m1, vaddq_f64(cy1, d1), y1);
            cnt1 = vaddq_f64(cnt1, vbslq_f64(m1, v_one, v_zero));
            any_m0 = vorrq_u64(any_m0, m0);
            any_m1 = vorrq_u64(any_m1, m1);

            /* Full 2D NEON fast-reject for pair_sine_gt_z in 1-periodic turns (10 fewer FP64 ops/iter) */
            float64x2_t u0 = vmulq_f64(x0, v_sc360);
            float64x2_t u1 = vmulq_f64(x1, v_sc360);
            float64x2_t v0 = vmulq_f64(y0, v_sc360);
            float64x2_t v1 = vmulq_f64(y1, v_sc360);
            float64x2_t p0 = vsubq_f64(u0, vrndnq_f64(u0));
            float64x2_t p1 = vsubq_f64(u1, vrndnq_f64(u1));
            float64x2_t q0 = vsubq_f64(v0, vrndnq_f64(v0));
            float64x2_t q1 = vsubq_f64(v1, vrndnq_f64(v1));
            float64x2_t a0 = vsubq_f64(vabsq_f64(p0), v_q25);
            float64x2_t a1 = vsubq_f64(vabsq_f64(p1), v_q25);
            float64x2_t b0 = vsubq_f64(vabsq_f64(q0), v_q25);
            float64x2_t b1 = vsubq_f64(vabsq_f64(q1), v_q25);
            float64x2_t z0 = vfmaq_f64(vmulq_f64(a0, a0), b0, b0);
            float64x2_t z1 = vfmaq_f64(vmulq_f64(a1, a1), b1, b1);
            uint64x2_t in0 = vandq_u64(vcgtq_f64(vmulq_f64(p0, q0), v_zero), vcleq_f64(z0, v_zhi_norm));
            uint64x2_t in1 = vandq_u64(vcgtq_f64(vmulq_f64(p1, q1), v_zero), vcleq_f64(z1, v_zhi_norm));
            uint64x2_t big0 = vorrq_u64(vcgeq_f64(vabsq_f64(u0), v_1e6_norm), vcgeq_f64(vabsq_f64(v0), v_1e6_norm));
            uint64x2_t big1 = vorrq_u64(vcgeq_f64(vabsq_f64(u1), v_1e6_norm), vcgeq_f64(vabsq_f64(v1), v_1e6_norm));
            uint64x2_t c0 = vandq_u64(vorrq_u64(in0, big0), act0);
            uint64x2_t c1 = vandq_u64(vorrq_u64(in1, big1), act1);

            /* Brent update + single combined rare-event check */
            b_period++;
            adv0 = vsubq_u64(adv0, m0); /* m0 is ~0ULL (-1) when moved */
            adv1 = vsubq_u64(adv1, m1);
            uint64x2_t stopped0 = vbicq_u64(act0, m0);
            uint64x2_t stopped1 = vbicq_u64(act1, m1);
            uint64x2_t eq0 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x0), vreinterpretq_u64_f64(sx0)),
                                                 vceqq_u64(vreinterpretq_u64_f64(y0), vreinterpretq_u64_f64(sy0))), act0);
            uint64x2_t eq1 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x1), vreinterpretq_u64_f64(sx1)),
                                                 vceqq_u64(vreinterpretq_u64_f64(y1), vreinterpretq_u64_f64(sy1))), act1);

            uint64x2_t rare = vorrq_u64(vorrq_u64(c0, c1),
                                        vorrq_u64(vorrq_u64(stopped0, stopped1), vorrq_u64(eq0, eq1)));
            if (__builtin_expect(vmaxvq_u32(vreinterpretq_u32_u64(rare)) != 0, 0)) {
                uint64x2_t trig0 = vdupq_n_u64(0), trig1 = vdupq_n_u64(0);
                if (vmaxvq_u32(vreinterpretq_u32_u64(vorrq_u64(c0, c1))) != 0) {
                    double tx[4], ty[4];
                    vst1q_f64(tx, x0); vst1q_f64(tx + 2, x1);
                    vst1q_f64(ty, y0); vst1q_f64(ty + 2, y1);
                    uint64_t cm[4];
                    vst1q_u64(cm, c0); vst1q_u64(cm + 2, c1);
                    uint64_t tr[4] = { 0, 0, 0, 0 };
                    bool any_tr = false;
                    for (int l = 0; l < 4; l++) {
                        if (cm[l] && pair_sine_gt_z(tx[l], ty[l], sc, thr, z_hi, a_hi)) {
                            ty[l] = yset;
                            tr[l] = ~0ULL;
                            if (lwritten[l] < 2) lwritten[l] = 2;
                            any_tr = true;
                        }
                    }
                    if (any_tr) {
                        y0 = vld1q_f64(ty); y1 = vld1q_f64(ty + 2);
                        trig0 = vld1q_u64(tr); trig1 = vld1q_u64(tr + 2);
                    }
                }
                uint64x2_t st0 = vbicq_u64(stopped0, trig0);
                uint64x2_t st1 = vbicq_u64(stopped1, trig1);
                if (vmaxvq_u32(vreinterpretq_u32_u64(vorrq_u64(st0, st1))) != 0) {
                    uint64_t st[4];
                    vst1q_u64(st, st0); vst1q_u64(st + 2, st1);
                    for (int l = 0; l < 4; l++) {
                        if (st[l]) { lactive &= ~(1ULL << l); act_arr[l] = 0; }
                    }
                    act0 = vld1q_u64(act_arr);
                    act1 = vld1q_u64(act_arr + 2);
                }
                eq0 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x0), vreinterpretq_u64_f64(sx0)),
                                          vceqq_u64(vreinterpretq_u64_f64(y0), vreinterpretq_u64_f64(sy0))), act0);
                eq1 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x1), vreinterpretq_u64_f64(sx1)),
                                          vceqq_u64(vreinterpretq_u64_f64(y1), vreinterpretq_u64_f64(sy1))), act1);
                if (left >= b_period && vmaxvq_u32(vreinterpretq_u32_u64(vorrq_u64(eq0, eq1))) != 0) {
                    uint64_t eqm[4], badv[4];
                    vst1q_u64(eqm, eq0); vst1q_u64(eqm + 2, eq1);
                    vst1q_u64(badv, adv0); vst1q_u64(badv + 2, adv1);
                    vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
                    vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
                    vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
                    for (int l = 0; l < 4; l++) {
                        if (eqm[l] && (!badv[l] || (fabs(lcnt[l]) < 0x1p52 && trunc(lcnt[l]) == lcnt[l]))) {
                            if (badv[l]) lcnt[l] += (double)((left / b_period) * badv[l]);
                            uint64_t rem = left % b_period;
                            if (rem > 0) {
                                repeat_if_info tmp_a[2] = { a[0], a[1] };
                                tmp_a[0].repeat_count = rem;
                                double v[5] = { lcy[l], lcx[l], lcnt[l], ly[l], lx[l] };
                                int w = exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                                if (w > lwritten[l]) lwritten[l] = w;
                                lx[l] = v[4]; ly[l] = v[3]; lcnt[l] = v[2];
                            }
                            lactive &= ~(1ULL << l);
                            act_arr[l] = 0;
                        }
                    }
                    act0 = vld1q_u64(act_arr);
                    act1 = vld1q_u64(act_arr + 2);
                    x0 = vld1q_f64(lx); x1 = vld1q_f64(lx + 2);
                    y0 = vld1q_f64(ly); y1 = vld1q_f64(ly + 2);
                    cnt0 = vld1q_f64(lcnt); cnt1 = vld1q_f64(lcnt + 2);
                }
            }
            if (__builtin_expect(b_period == b_power, 0)) {
                sx0 = x0; sx1 = x1; sy0 = y0; sy1 = y1;
                b_power *= 2;
                b_period = 0;
                adv0 = vdupq_n_u64(0);
                adv1 = vdupq_n_u64(0);
                if ((b_power == 256 || b_power == 1024) && left >= 128 && thr > 0.0 && fabs(sc) <= 1e7) {
                    vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
                    vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
                    vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
                    bool any_ret = false;
                    for (int l = 0; l < 4; l++) {
                        if (!(lactive & (1ULL << l))) continue;
                        double ax, ay, R, l_lip;
                        if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx[l], ly[l], lcx[l], lcy[l],
                                                       &ax, &ay, &R, &l_lip)) {
                            double rx = fmod(ax * sc, 360.0), ry = fmod(ay * sc, 360.0);
                            double sa = fabs(sin(rx * BP_PS_DEG_TO_RAD));
                            double sb = fabs(sin(ry * BP_PS_DEG_TO_RAD));
                            double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                            if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                                lx[l] = ax; ly[l] = ay; lcnt[l] += (double)left;
                                lwritten[l] = 3;
                                lactive &= ~(1ULL << l);
                                act_arr[l] = 0;
                                any_ret = true;
                            }
                        }
                    }
                    if (any_ret) {
                        act0 = vld1q_u64(act_arr);
                        act1 = vld1q_u64(act_arr + 2);
                        x0 = vld1q_f64(lx); x1 = vld1q_f64(lx + 2);
                        y0 = vld1q_f64(ly); y1 = vld1q_f64(ly + 2);
                        cnt0 = vld1q_f64(lcnt); cnt1 = vld1q_f64(lcnt + 2);
                    }
                }
            }
        }
        uint64_t am[4];
        vst1q_u64(am, any_m0); vst1q_u64(am + 2, any_m1);
        for (int l = 0; l < 4; l++) if (am[l]) lwritten[l] = 3;
        vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
        vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
        vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
    }

write_back:
    for (int l = 0; l < 4; l++) {
        if (lwritten[l] >= 1) { stack4[sp - 1][l] = lx[l]; is_bool4[sp - 1][l] = 0; }
        if (lwritten[l] >= 2) { stack4[sp - 2][l] = ly[l]; is_bool4[sp - 2][l] = 0; }
        if (lwritten[l] >= 3) { stack4[sp - 3][l] = lcnt[l]; is_bool4[sp - 3][l] = 0; }
    }
}
/* Row-level lane-refilling 4-lane NEON evaluator for BC_REPEAT_PAIR.
 * Eliminates 4-pixel lockstep divergence (E[max(T1..T4)] = 2.08x) and scalar
 * tail fallbacks by refilling any finished lane from the row queue immediately. */
static void exec_pair_quad_row(const repeat_if_info *a, int qkind, int n_px,
                               double *rx, double *ry, double *rcnt,
                               const double *rcx, const double *rcy) {
    if (n_px <= 0) return;
    const int x_mode = (qkind & 0xF) - 1;
    const bool use_abs = (qkind >> 4) != 0;
    const double rad = a[0].consts[0], m2 = a[0].consts[1];
    const double thr = a[1].consts[0], sc = a[1].consts[1], yset = a[1].consts[2];
    const double z_hi = (thr > 0.0 && thr < 1.0) ? (-log(thr) + 2e-4) : 0.0;
    const double a_hi = (z_hi > 0.0) ? (sqrt(2.0 * z_hi) / BP_PS_DEG_TO_RAD + 1e-4) : 180.0;
    const bool has_thr_safe = (thr > 1e-5 && thr < 1.0 && fabs(sc) <= 1e7);
    const double thr_safe = has_thr_safe ? (thr - 1e-5) : 0.0;
    const double z_safe = has_thr_safe ? (-log(thr_safe) + 2e-4) : 0.0;
    const double a_safe = has_thr_safe ? (sqrt(2.0 * z_safe) / BP_PS_DEG_TO_RAD + 1e-4) : 180.0;
    const uint64_t total_left = a->repeat_count;

    const float64x2_t v_rad = vdupq_n_f64(rad);
    const float64x2_t v_m2  = vdupq_n_f64(m2);
    const float64x2_t v_one = vdupq_n_f64(1.0);
    const float64x2_t v_zero = vdupq_n_f64(0.0);
    const float64x2_t v_sc360 = vdupq_n_f64(sc * (1.0 / 360.0));
    const float64x2_t v_q25 = vdupq_n_f64(0.25);
    const float64x2_t v_1e6_norm = vdupq_n_f64(1e6 / 360.0);
    const float64x2_t v_zhi_norm = vdupq_n_f64(z_hi / (2.0 * 3.14159265358979323846 * 3.14159265358979323846) + 1e-6);

    int q_stack[256];
    int *queue = (n_px <= 256) ? q_stack : (int *)malloc((size_t)n_px * sizeof(int));
    if (!queue) return;
    int q_len = 0;

    /* Phase 0: O(1) per-pixel pre-filter (escaped, exact period 1..4, Newton cert).
     * 4-lane NEON fast path retires quads that are all escaped or at a 1e-13 fixed point
     * with sine safely below thr_safe, skipping scalar pair_sine_gt_z on >90% of pixels. */
    int i_p0 = 0;
    if (x_mode == 1 && !use_abs && has_thr_safe && total_left >= 2 && thr >= 0.5) {
        const float64x2_t v_eps13 = vdupq_n_f64(1e-13);
        const float64x2_t v_tleft = vdupq_n_f64((double)total_left);
        const float64x2_t v_zsafe_norm = vdupq_n_f64(z_safe / (2.0 * 3.14159265358979323846 * 3.14159265358979323846) + 1e-6);
        for (; i_p0 + 4 <= n_px; i_p0 += 4) {
            float64x2_t px0 = vld1q_f64(rx + i_p0),     px1 = vld1q_f64(rx + i_p0 + 2);
            float64x2_t py0 = vld1q_f64(ry + i_p0),     py1 = vld1q_f64(ry + i_p0 + 2);
            float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(px0, px0));
            float64x2_t yy0 = bp_exact_f64x2(vmulq_f64(py0, py0));
            float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(px1, px1));
            float64x2_t yy1 = bp_exact_f64x2(vmulq_f64(py1, py1));
            uint64x2_t inr0 = vcltq_f64(vaddq_f64(yy0, xx0), v_rad);
            uint64x2_t inr1 = vcltq_f64(vaddq_f64(yy1, xx1), v_rad);

            float64x2_t pcx0 = vld1q_f64(rcx + i_p0), pcx1 = vld1q_f64(rcx + i_p0 + 2);
            float64x2_t pcy0 = vld1q_f64(rcy + i_p0), pcy1 = vld1q_f64(rcy + i_p0 + 2);
            float64x2_t t0 = vabsq_f64(bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(py0, px0)))));
            float64x2_t t1 = vabsq_f64(bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(py1, px1)))));
            float64x2_t nx0 = bp_exact_f64x2(vaddq_f64(pcx0, t0));
            float64x2_t nx1 = bp_exact_f64x2(vaddq_f64(pcx1, t1));
            float64x2_t ny0 = bp_exact_f64x2(vaddq_f64(pcy0, bp_exact_f64x2(vsubq_f64(yy0, xx0))));
            float64x2_t ny1 = bp_exact_f64x2(vaddq_f64(pcy1, bp_exact_f64x2(vsubq_f64(yy1, xx1))));

            uint64x2_t fp0 = vandq_u64(inr0, vandq_u64(vcltq_f64(vabsq_f64(vsubq_f64(nx0, px0)), v_eps13),
                                                       vcltq_f64(vabsq_f64(vsubq_f64(ny0, py0)), v_eps13)));
            uint64x2_t fp1 = vandq_u64(inr1, vandq_u64(vcltq_f64(vabsq_f64(vsubq_f64(nx1, px1)), v_eps13),
                                                       vcltq_f64(vabsq_f64(vsubq_f64(ny1, py1)), v_eps13)));
            uint64x2_t cand0 = vornq_u64(fp0, inr0);
            uint64x2_t cand1 = vornq_u64(fp1, inr1);
            if (vminvq_u32(vreinterpretq_u32_u64(vandq_u64(cand0, cand1))) != 0u) {
                float64x2_t tx0 = vbslq_f64(fp0, nx0, px0), tx1 = vbslq_f64(fp1, nx1, px1);
                float64x2_t ty0 = vbslq_f64(fp0, ny0, py0), ty1 = vbslq_f64(fp1, ny1, py1);
                float64x2_t u0 = vmulq_f64(tx0, v_sc360), u1 = vmulq_f64(tx1, v_sc360);
                float64x2_t v0 = vmulq_f64(ty0, v_sc360), v1 = vmulq_f64(ty1, v_sc360);
                float64x2_t p0 = vsubq_f64(u0, vrndnq_f64(u0)), p1 = vsubq_f64(u1, vrndnq_f64(u1));
                float64x2_t q0 = vsubq_f64(v0, vrndnq_f64(v0)), q1 = vsubq_f64(v1, vrndnq_f64(v1));
                float64x2_t a0 = vsubq_f64(vabsq_f64(p0), v_q25), a1 = vsubq_f64(vabsq_f64(p1), v_q25);
                float64x2_t b0 = vsubq_f64(vabsq_f64(q0), v_q25), b1 = vsubq_f64(vabsq_f64(q1), v_q25);
                float64x2_t z0 = vfmaq_f64(vmulq_f64(a0, a0), b0, b0);
                float64x2_t z1 = vfmaq_f64(vmulq_f64(a1, a1), b1, b1);
                uint64x2_t rej0 = vandq_u64(
                    vandq_u64(vcltq_f64(vabsq_f64(u0), v_1e6_norm), vcltq_f64(vabsq_f64(v0), v_1e6_norm)),
                    vorrq_u64(vcleq_f64(vmulq_f64(p0, q0), v_zero), vcgtq_f64(z0, v_zsafe_norm)));
                uint64x2_t rej1 = vandq_u64(
                    vandq_u64(vcltq_f64(vabsq_f64(u1), v_1e6_norm), vcltq_f64(vabsq_f64(v1), v_1e6_norm)),
                    vorrq_u64(vcleq_f64(vmulq_f64(p1, q1), v_zero), vcgtq_f64(z1, v_zsafe_norm)));
                if (vminvq_u32(vreinterpretq_u32_u64(vandq_u64(rej0, rej1))) != 0u) {
                    if (vmaxvq_u32(vreinterpretq_u32_u64(vorrq_u64(fp0, fp1))) != 0u) {
                        vst1q_f64(rx + i_p0, tx0);     vst1q_f64(rx + i_p0 + 2, tx1);
                        vst1q_f64(ry + i_p0, ty0);     vst1q_f64(ry + i_p0 + 2, ty1);
                        float64x2_t c0 = vld1q_f64(rcnt + i_p0), c1 = vld1q_f64(rcnt + i_p0 + 2);
                        vst1q_f64(rcnt + i_p0, vaddq_f64(c0, vbslq_f64(fp0, v_tleft, v_zero)));
                        vst1q_f64(rcnt + i_p0 + 2, vaddq_f64(c1, vbslq_f64(fp1, v_tleft, v_zero)));
                    }
                    continue;
                }
            }
            /* Fallback: run exact scalar Phase 0 on these 4 pixels */
            for (int k_p0 = 0; k_p0 < 4; k_p0++) {
                int i = i_p0 + k_p0;
                double lx = rx[i], ly = ry[i], lcx = rcx[i], lcy = rcy[i];
                double sum = bp_exact_mul(ly, ly) + bp_exact_mul(lx, lx);
                if (!(sum < rad)) {
                    if (ly == yset || !pair_sine_gt_z(lx, ly, sc, thr, z_hi, a_hi)) continue;
                    ry[i] = yset;
                    if (!(bp_exact_mul(yset, yset) + bp_exact_mul(lx, lx) < rad)) continue;
                    ly = yset;
                    sum = bp_exact_mul(ly, ly) + bp_exact_mul(lx, lx);
                }
                bool near_fp = false;
                if (sum < rad && total_left >= 2) {
                    double cx_p[4], cy_p[4];
                    double px_c = lx, py_c = ly;
                    int found_p = 0;
                    for (int p = 1; p <= 4 && (uint64_t)p <= total_left; p++) {
                        double t_fp = fabs(bp_exact_mul(m2, bp_exact_mul(py_c, px_c)));
                        double d_fp = bp_exact_sub(bp_exact_mul(py_c, py_c), bp_exact_mul(px_c, px_c));
                        double nx_fp = bp_exact_step(lcx + t_fp);
                        double ny_fp = bp_exact_step(lcy + d_fp);
                        cx_p[p - 1] = nx_fp; cy_p[p - 1] = ny_fp;
                        if (nx_fp == lx && ny_fp == ly) { found_p = p; break; }
                        if (p == 1) {
                            double dx1 = fabs(nx_fp - lx), dy1 = fabs(ny_fp - ly);
                            if (dx1 < 0.05 && dy1 < 0.05) {
                                near_fp = true;
                                if (dx1 < 1e-13 && dy1 < 1e-13) {
                                    if (!pair_sine_gt_z(nx_fp, ny_fp, sc, thr_safe, z_safe, a_safe)) {
                                        rx[i] = nx_fp; ry[i] = ny_fp; rcnt[i] += (double)total_left;
                                        found_p = -1;
                                        break;
                                    }
                                }
                            }
                        }
                        if (!(bp_exact_mul(ny_fp, ny_fp) + bp_exact_mul(nx_fp, nx_fp) < rad)) break;
                        px_c = nx_fp; py_c = ny_fp;
                    }
                    if (found_p < 0) continue;
                    if (found_p > 0) {
                        bool trapped_ok = true;
                        for (int p = 0; p < found_p; p++) {
                            if (pair_sine_gt_z(cx_p[p], cy_p[p], sc, thr, z_hi, a_hi)) {
                                trapped_ok = false; break;
                            }
                        }
                        if (trapped_ok) {
                            int idx = (int)((total_left - 1ULL) % (uint64_t)found_p);
                            rx[i] = cx_p[idx]; ry[i] = cy_p[idx]; rcnt[i] += (double)total_left;
                            continue;
                        }
                    }
                }
                if (near_fp && total_left >= 64 && thr > 0.0 && fabs(sc) <= 1e7) {
                    double ax, ay, R, l_lip;
                    if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx, ly, lcx, lcy, &ax, &ay, &R, &l_lip)) {
                        double rx_a = fmod(ax * sc, 360.0), ry_a = fmod(ay * sc, 360.0);
                        double sa = fabs(sin(rx_a * BP_PS_DEG_TO_RAD));
                        double sb = fabs(sin(ry_a * BP_PS_DEG_TO_RAD));
                        double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                        if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                            rx[i] = ax; ry[i] = ay; rcnt[i] += (double)total_left;
                            continue;
                        }
                    }
                }
                queue[q_len++] = i;
            }
        }
    }
    for (int i = i_p0; i < n_px; i++) {
        double lx = rx[i], ly = ry[i], lcx = rcx[i], lcy = rcy[i];
        double sum = bp_exact_mul(ly, ly) + bp_exact_mul(lx, lx);
        if (!(sum < rad)) {
            if (ly == yset || !pair_sine_gt_z(lx, ly, sc, thr, z_hi, a_hi)) {
                continue;
            }
            /* One trigger sets y = yset; if still escaped, done in O(1)! */
            ry[i] = yset;
            if (!(bp_exact_mul(yset, yset) + bp_exact_mul(lx, lx) < rad)) {
                continue;
            }
            ly = yset;
            sum = bp_exact_mul(ly, ly) + bp_exact_mul(lx, lx);
        }
        bool near_fp = false;
        if (sum < rad && total_left >= 2) {
            double cx_p[4], cy_p[4];
            double px_c = lx, py_c = ly;
            int found_p = 0;
            for (int p = 1; p <= 4 && (uint64_t)p <= total_left; p++) {
                double ax_fp = (x_mode == 2 || x_mode == 4) ? fabs(px_c) : px_c;
                double ay_fp = (x_mode == 3 || x_mode == 4) ? fabs(py_c) : py_c;
                double t_fp = bp_exact_mul(m2, bp_exact_mul(ay_fp, ax_fp));
                if (x_mode == 1) t_fp = fabs(t_fp);
                double d_fp = bp_exact_sub(bp_exact_mul(py_c, py_c), bp_exact_mul(px_c, px_c));
                if (use_abs) d_fp = fabs(d_fp);
                double nx_fp = bp_exact_step(lcx + t_fp);
                double ny_fp = bp_exact_step(lcy + d_fp);
                cx_p[p - 1] = nx_fp; cy_p[p - 1] = ny_fp;
                if (nx_fp == lx && ny_fp == ly) { found_p = p; break; }
                if (p == 1) {
                    double dx1 = fabs(nx_fp - lx), dy1 = fabs(ny_fp - ly);
                    if (dx1 < 0.05 && dy1 < 0.05) {
                        near_fp = true;
                        if (has_thr_safe && dx1 < 1e-13 && dy1 < 1e-13) {
                            /* Already at fixed point to 1e-13 (e.g. from prologue Newton);
                             * retire in O(1) if sine product is safely below thr without re-solving Newton. */
                            if (!pair_sine_gt_z(nx_fp, ny_fp, sc, thr_safe, z_safe, a_safe)) {
                                rx[i] = nx_fp; ry[i] = ny_fp; rcnt[i] += (double)total_left;
                                found_p = -1;
                                break;
                            }
                        }
                    }
                }
                if (!(bp_exact_mul(ny_fp, ny_fp) + bp_exact_mul(nx_fp, nx_fp) < rad)) break;
                px_c = nx_fp; py_c = ny_fp;
            }
            if (found_p < 0) continue;
            if (found_p > 0) {
                bool trapped_ok = true;
                for (int p = 0; p < found_p; p++) {
                    if (pair_sine_gt_z(cx_p[p], cy_p[p], sc, thr, z_hi, a_hi)) {
                        trapped_ok = false; break;
                    }
                }
                if (trapped_ok) {
                    int idx = (int)((total_left - 1ULL) % (uint64_t)found_p);
                    rx[i] = cx_p[idx]; ry[i] = cy_p[idx]; rcnt[i] += (double)total_left;
                    continue;
                }
            }
        }
        if (near_fp && total_left >= 64 && thr > 0.0 && fabs(sc) <= 1e7) {
            double ax, ay, R, l_lip;
            if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx, ly, lcx, lcy, &ax, &ay, &R, &l_lip)) {
                double rx_a = fmod(ax * sc, 360.0), ry_a = fmod(ay * sc, 360.0);
                double sa = fabs(sin(rx_a * BP_PS_DEG_TO_RAD));
                double sb = fabs(sin(ry_a * BP_PS_DEG_TO_RAD));
                double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                    rx[i] = ax; ry[i] = ay; rcnt[i] += (double)total_left;
                    continue;
                }
            }
        }
        queue[q_len++] = i;
    }

    if (q_len == 0) {
        if (queue != q_stack) free(queue);
        return;
    }

    const bool use_f32_sine = (thr >= 0.5 && rad > 0.0 && rad <= 1e4 && sqrt(rad) * fabs(sc) < 5e5);
    const float32x4_t vf_sc360 = vdupq_n_f32((float)(sc * (1.0 / 360.0)));
    const float32x4_t vf_q25   = vdupq_n_f32(0.25f);
    const float32x4_t vf_zero  = vdupq_n_f32(0.0f);
    const float32x4_t vf_zhi   = vdupq_n_f32((float)(z_hi / (2.0 * 3.14159265358979323846 * 3.14159265358979323846) + 1e-3));

    /* 8-lane NEON fast path (4x float64x2_t recurrence + 2x float32x4_t sine reject + 2x uint32x4_t counters).
     * Saturates all 4 Apple Silicon FP/NEON pipes across the ~13-cycle recurrence latency. */
    if (x_mode == 1 && !use_abs && use_f32_sine && total_left <= 0x10000000ULL && q_len >= 8) {
        int q_head8 = 0;
        int pid8[8];
        double lx8[8], ly8[8], lcnt8[8], lcx8[8], lcy8[8], lsx8[8], lsy8[8];
        uint32_t lleft8[8], lbpow8[8], lbrem8[8], ladv_off8[8], lskip8[8], act8[8];
        uint32_t lactive8 = 0;
        for (int l = 0; l < 8; l++) {
            int id = queue[q_head8++];
            pid8[l] = id;
            lx8[l] = lsx8[l] = rx[id];
            ly8[l] = lsy8[l] = ry[id];
            lcnt8[l] = rcnt[id];
            lcx8[l] = rcx[id];
            lcy8[l] = rcy[id];
            lleft8[l] = (uint32_t)total_left;
            lbpow8[l] = 8u; lbrem8[l] = 8u; ladv_off8[l] = 0u; lskip8[l] = 0u;
            act8[l] = ~0u;
            lactive8 |= (1u << l);
        }

        float64x2_t x0 = vld1q_f64(lx8 + 0), x1 = vld1q_f64(lx8 + 2), x2 = vld1q_f64(lx8 + 4), x3 = vld1q_f64(lx8 + 6);
        float64x2_t y0 = vld1q_f64(ly8 + 0), y1 = vld1q_f64(ly8 + 2), y2 = vld1q_f64(ly8 + 4), y3 = vld1q_f64(ly8 + 6);
        float64x2_t cx0 = vld1q_f64(lcx8 + 0), cx1 = vld1q_f64(lcx8 + 2), cx2 = vld1q_f64(lcx8 + 4), cx3 = vld1q_f64(lcx8 + 6);
        float64x2_t cy0 = vld1q_f64(lcy8 + 0), cy1 = vld1q_f64(lcy8 + 2), cy2 = vld1q_f64(lcy8 + 4), cy3 = vld1q_f64(lcy8 + 6);
        float64x2_t sx0 = x0, sx1 = x1, sx2 = x2, sx3 = x3;
        float64x2_t sy0 = y0, sy1 = y1, sy2 = y2, sy3 = y3;
        uint32x4_t left01 = vld1q_u32(lleft8), left23 = vld1q_u32(lleft8 + 4);
        uint32x4_t brem01 = vld1q_u32(lbrem8), brem23 = vld1q_u32(lbrem8 + 4);
        uint32x4_t act01  = vld1q_u32(act8),   act23  = vld1q_u32(act8 + 4);

        while (lactive8 != 0u) {
            if (q_head8 >= q_len && (lactive8 & (lactive8 - 1u)) == 0u) {
                vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
                vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
                vst1q_u32(lleft8, left01); vst1q_u32(lleft8 + 4, left23);
                int l = __builtin_ctz(lactive8);
                int id = pid8[l];
                uint32_t cadd = ((uint32_t)total_left - lleft8[l]) - lskip8[l];
                double lc = lcnt8[l] + (double)cadd;
                if (lleft8[l] > 0u) {
                    repeat_if_info tmp_a[2] = { a[0], a[1] };
                    tmp_a[0].repeat_count = (uint64_t)lleft8[l];
                    double v[5] = { lcy8[l], lcx8[l], lc, ly8[l], lx8[l] };
                    (void)exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                    rx[id] = v[4]; ry[id] = v[3]; rcnt[id] = v[2];
                } else {
                    rx[id] = lx8[l]; ry[id] = ly8[l]; rcnt[id] = lc;
                }
                break;
            }

            /* 4 parallel float64x2_t steps (8 lanes) */
            float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0)), yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
            float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1)), yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
            float64x2_t xx2 = bp_exact_f64x2(vmulq_f64(x2, x2)), yy2 = bp_exact_f64x2(vmulq_f64(y2, y2));
            float64x2_t xx3 = bp_exact_f64x2(vmulq_f64(x3, x3)), yy3 = bp_exact_f64x2(vmulq_f64(y3, y3));
            uint64x2_t r0 = vcltq_f64(vaddq_f64(yy0, xx0), v_rad);
            uint64x2_t r1 = vcltq_f64(vaddq_f64(yy1, xx1), v_rad);
            uint64x2_t r2 = vcltq_f64(vaddq_f64(yy2, xx2), v_rad);
            uint64x2_t r3 = vcltq_f64(vaddq_f64(yy3, xx3), v_rad);
            uint32x4_t r01 = vuzp1q_u32(vreinterpretq_u32_u64(r0), vreinterpretq_u32_u64(r1));
            uint32x4_t r23 = vuzp1q_u32(vreinterpretq_u32_u64(r2), vreinterpretq_u32_u64(r3));

            float64x2_t t0 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y0, x0)));
            float64x2_t t1 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y1, x1)));
            float64x2_t t2 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y2, x2)));
            float64x2_t t3 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y3, x3)));

            x0 = vbslq_f64(r0, vaddq_f64(cx0, t0), x0); y0 = vbslq_f64(r0, vaddq_f64(cy0, vsubq_f64(yy0, xx0)), y0);
            x1 = vbslq_f64(r1, vaddq_f64(cx1, t1), x1); y1 = vbslq_f64(r1, vaddq_f64(cy1, vsubq_f64(yy1, xx1)), y1);
            x2 = vbslq_f64(r2, vaddq_f64(cx2, t2), x2); y2 = vbslq_f64(r2, vaddq_f64(cy2, vsubq_f64(yy2, xx2)), y2);
            x3 = vbslq_f64(r3, vaddq_f64(cx3, t3), x3); y3 = vbslq_f64(r3, vaddq_f64(cy3, vsubq_f64(yy3, xx3)), y3);

            /* 2x float32x4_t sine fast-reject (all 8 lanes) */
            float32x4_t fx01 = vcombine_f32(vcvt_f32_f64(x0), vcvt_f32_f64(x1));
            float32x4_t fy01 = vcombine_f32(vcvt_f32_f64(y0), vcvt_f32_f64(y1));
            float32x4_t fx23 = vcombine_f32(vcvt_f32_f64(x2), vcvt_f32_f64(x3));
            float32x4_t fy23 = vcombine_f32(vcvt_f32_f64(y2), vcvt_f32_f64(y3));
            float32x4_t fu01 = vmulq_f32(fx01, vf_sc360), fv01 = vmulq_f32(fy01, vf_sc360);
            float32x4_t fu23 = vmulq_f32(fx23, vf_sc360), fv23 = vmulq_f32(fy23, vf_sc360);
            float32x4_t fp01 = vsubq_f32(fu01, vrndnq_f32(fu01)), fq01 = vsubq_f32(fv01, vrndnq_f32(fv01));
            float32x4_t fp23 = vsubq_f32(fu23, vrndnq_f32(fu23)), fq23 = vsubq_f32(fv23, vrndnq_f32(fv23));
            float32x4_t fa01 = vsubq_f32(vabsq_f32(fp01), vf_q25), fb01 = vsubq_f32(vabsq_f32(fq01), vf_q25);
            float32x4_t fa23 = vsubq_f32(vabsq_f32(fp23), vf_q25), fb23 = vsubq_f32(vabsq_f32(fq23), vf_q25);
            uint32x4_t c01_raw = vandq_u32(vcgtq_f32(vmulq_f32(fp01, fq01), vf_zero),
                                           vcleq_f32(vfmaq_f32(vmulq_f32(fa01, fa01), fb01, fb01), vf_zhi));
            uint32x4_t c23_raw = vandq_u32(vcgtq_f32(vmulq_f32(fp23, fq23), vf_zero),
                                           vcleq_f32(vfmaq_f32(vmulq_f32(fa23, fa23), fb23, fb23), vf_zhi));

            /* Compact uint32x4_t counters for all 8 lanes (act is ~0u == -1 when active) */
            left01 = vaddq_u32(left01, act01);
            left23 = vaddq_u32(left23, act23);
            brem01 = vaddq_u32(brem01, act01);
            brem23 = vaddq_u32(brem23, act23);

            uint64x2_t e0 = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x0), vreinterpretq_u64_f64(sx0)),
                                      vceqq_u64(vreinterpretq_u64_f64(y0), vreinterpretq_u64_f64(sy0)));
            uint64x2_t e1 = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x1), vreinterpretq_u64_f64(sx1)),
                                      vceqq_u64(vreinterpretq_u64_f64(y1), vreinterpretq_u64_f64(sy1)));
            uint64x2_t e2 = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x2), vreinterpretq_u64_f64(sx2)),
                                      vceqq_u64(vreinterpretq_u64_f64(y2), vreinterpretq_u64_f64(sy2)));
            uint64x2_t e3 = vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x3), vreinterpretq_u64_f64(sx3)),
                                      vceqq_u64(vreinterpretq_u64_f64(y3), vreinterpretq_u64_f64(sy3)));
            uint32x4_t eq01_raw = vuzp1q_u32(vreinterpretq_u32_u64(e0), vreinterpretq_u32_u64(e1));
            uint32x4_t eq23_raw = vuzp1q_u32(vreinterpretq_u32_u64(e2), vreinterpretq_u32_u64(e3));
            uint32x4_t done01_raw = vceqzq_u32(left01);
            uint32x4_t done23_raw = vceqzq_u32(left23);
            uint32x4_t snap01 = vandq_u32(vceqzq_u32(brem01), act01);
            uint32x4_t snap23 = vandq_u32(vceqzq_u32(brem23), act23);

            uint32x4_t rare01 = vandq_u32(act01, vornq_u32(vorrq_u32(c01_raw, vorrq_u32(eq01_raw, done01_raw)), r01));
            uint32x4_t rare23 = vandq_u32(act23, vornq_u32(vorrq_u32(c23_raw, vorrq_u32(eq23_raw, done23_raw)), r23));
            uint32x4_t rare = vorrq_u32(rare01, rare23);

            if (__builtin_expect(vmaxvq_u32(rare) != 0u, 0)) {
            do_rare:;
                uint32_t cm[8], sm[8], eqm[8], dm[8], snm[8];
                vst1q_u32(cm, vandq_u32(c01_raw, act01));       vst1q_u32(cm + 4, vandq_u32(c23_raw, act23));
                vst1q_u32(sm, vbicq_u32(act01, r01));           vst1q_u32(sm + 4, vbicq_u32(act23, r23));
                vst1q_u32(eqm, vandq_u32(eq01_raw, act01));     vst1q_u32(eqm + 4, vandq_u32(eq23_raw, act23));
                vst1q_u32(dm, vandq_u32(done01_raw, act01));    vst1q_u32(dm + 4, vandq_u32(done23_raw, act23));
                vst1q_u32(snm, snap01);                         vst1q_u32(snm + 4, snap23);
                vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
                vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
                vst1q_f64(lsx8 + 0, sx0); vst1q_f64(lsx8 + 2, sx1); vst1q_f64(lsx8 + 4, sx2); vst1q_f64(lsx8 + 6, sx3);
                vst1q_f64(lsy8 + 0, sy0); vst1q_f64(lsy8 + 2, sy1); vst1q_f64(lsy8 + 4, sy2); vst1q_f64(lsy8 + 6, sy3);
                vst1q_u32(lleft8, left01); vst1q_u32(lleft8 + 4, left23);
                vst1q_u32(lbrem8, brem01); vst1q_u32(lbrem8 + 4, brem23);

                for (int l = 0; l < 8; l++) {
                    if (!act8[l]) continue;
                    if (sm[l]) lskip8[l]++;
                    uint32_t cadd = ((uint32_t)total_left - lleft8[l]) - lskip8[l];
                    bool tr = false;
                    if (cm[l] && pair_sine_gt_z(lx8[l], ly8[l], sc, thr, z_hi, a_hi)) {
                        ly8[l] = yset;
                        tr = true;
                    }
                    bool finished = false;
                    if (dm[l]) {
                        finished = true;
                    } else if (sm[l] && !tr) {
                        finished = true;
                    } else if (tr) {
                        if (!(bp_exact_mul(ly8[l], ly8[l]) + bp_exact_mul(lx8[l], lx8[l]) < rad)) {
                            finished = true;
                        }
                    }
                    if (!finished && !tr && eqm[l]) {
                        uint32_t bper = lbpow8[l] - lbrem8[l];
                        if (bper > 0u && lleft8[l] >= bper) {
                            uint32_t ladv = cadd - ladv_off8[l];
                            double lc = lcnt8[l] + (double)cadd;
                            if (!ladv || (fabs(lc) < 0x1p52 && trunc(lc) == lc)) {
                                lcnt8[l] = lc; cadd = 0u; ladv_off8[l] = 0u;
                                if (ladv) lcnt8[l] += (double)((uint64_t)(lleft8[l] / bper) * (uint64_t)ladv);
                                uint32_t rem = lleft8[l] % bper;
                                if (rem > 0u) {
                                    repeat_if_info tmp_a[2] = { a[0], a[1] };
                                    tmp_a[0].repeat_count = (uint64_t)rem;
                                    double v[5] = { lcy8[l], lcx8[l], lcnt8[l], ly8[l], lx8[l] };
                                    (void)exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                                    lx8[l] = v[4]; ly8[l] = v[3]; lcnt8[l] = v[2];
                                }
                                finished = true;
                            }
                        }
                    }
                    if (!finished && snm[l]) {
                        lsx8[l] = lx8[l]; lsy8[l] = ly8[l];
                        lbpow8[l] <<= 1;
                        lbrem8[l] = lbpow8[l];
                        ladv_off8[l] = cadd;
                        if ((lbpow8[l] == 64u || lbpow8[l] == 256u || lbpow8[l] == 1024u) && lleft8[l] >= 128u &&
                            thr > 0.0 && fabs(sc) <= 1e7) {
                            double ax, ay, R, l_lip;
                            if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx8[l], ly8[l], lcx8[l], lcy8[l],
                                                           &ax, &ay, &R, &l_lip)) {
                                double rx_a = fmod(ax * sc, 360.0), ry_a = fmod(ay * sc, 360.0);
                                double sa = fabs(sin(rx_a * BP_PS_DEG_TO_RAD));
                                double sb = fabs(sin(ry_a * BP_PS_DEG_TO_RAD));
                                double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                                if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                                    lx8[l] = ax; ly8[l] = ay;
                                    lcnt8[l] += (double)cadd + (double)lleft8[l];
                                    cadd = 0u;
                                    finished = true;
                                }
                            }
                        }
                    }
                    if (finished) {
                        int id = pid8[l];
                        rx[id] = lx8[l]; ry[id] = ly8[l]; rcnt[id] = lcnt8[l] + (double)cadd;
                        if (q_head8 < q_len) {
                            int nid = queue[q_head8++];
                            pid8[l] = nid;
                            lx8[l] = lsx8[l] = rx[nid];
                            ly8[l] = lsy8[l] = ry[nid];
                            lcnt8[l] = rcnt[nid];
                            lcx8[l] = rcx[nid];
                            lcy8[l] = rcy[nid];
                            lleft8[l] = (uint32_t)total_left;
                            lbpow8[l] = 8u; lbrem8[l] = 8u; ladv_off8[l] = 0u; lskip8[l] = 0u;
                            act8[l] = ~0u;
                        } else {
                            pid8[l] = -1;
                            act8[l] = 0u;
                            lactive8 &= ~(1u << l);
                            lx8[l] = 1e10; ly8[l] = 1e10;
                            lleft8[l] = 0u; lbrem8[l] = 8u; ladv_off8[l] = 0u; lskip8[l] = 0u;
                        }
                    }
                }
                x0 = vld1q_f64(lx8 + 0); x1 = vld1q_f64(lx8 + 2); x2 = vld1q_f64(lx8 + 4); x3 = vld1q_f64(lx8 + 6);
                y0 = vld1q_f64(ly8 + 0); y1 = vld1q_f64(ly8 + 2); y2 = vld1q_f64(ly8 + 4); y3 = vld1q_f64(ly8 + 6);
                cx0 = vld1q_f64(lcx8 + 0); cx1 = vld1q_f64(lcx8 + 2); cx2 = vld1q_f64(lcx8 + 4); cx3 = vld1q_f64(lcx8 + 6);
                cy0 = vld1q_f64(lcy8 + 0); cy1 = vld1q_f64(lcy8 + 2); cy2 = vld1q_f64(lcy8 + 4); cy3 = vld1q_f64(lcy8 + 6);
                sx0 = vld1q_f64(lsx8 + 0); sx1 = vld1q_f64(lsx8 + 2); sx2 = vld1q_f64(lsx8 + 4); sx3 = vld1q_f64(lsx8 + 6);
                sy0 = vld1q_f64(lsy8 + 0); sy1 = vld1q_f64(lsy8 + 2); sy2 = vld1q_f64(lsy8 + 4); sy3 = vld1q_f64(lsy8 + 6);
                left01 = vld1q_u32(lleft8); left23 = vld1q_u32(lleft8 + 4);
                brem01 = vld1q_u32(lbrem8); brem23 = vld1q_u32(lbrem8 + 4);
                act01  = vld1q_u32(act8);   act23  = vld1q_u32(act8 + 4);
            } else if (__builtin_expect(vmaxvq_u32(vorrq_u32(snap01, snap23)) != 0u, 0)) {
                uint32_t snm[8], lm[8];
                vst1q_u32(snm, snap01); vst1q_u32(snm + 4, snap23);
                for (int l = 0; l < 8; l++) {
                    if (snm[l] && (lbpow8[l] & (32u | 128u | 512u))) goto do_rare;
                }
                vst1q_u32(lm, left01); vst1q_u32(lm + 4, left23);
                vst1q_u32(lbrem8, brem01); vst1q_u32(lbrem8 + 4, brem23);
                for (int l = 0; l < 8; l++) {
                    if (snm[l]) {
                        lbpow8[l] <<= 1;
                        lbrem8[l] = lbpow8[l];
                        ladv_off8[l] = ((uint32_t)total_left - lm[l]) - lskip8[l];
                    }
                }
                brem01 = vld1q_u32(lbrem8); brem23 = vld1q_u32(lbrem8 + 4);
                uint64x2_t sn0 = vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_low_u32(snap01))));
                uint64x2_t sn1 = vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_high_u32(snap01))));
                uint64x2_t sn2 = vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_low_u32(snap23))));
                uint64x2_t sn3 = vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_high_u32(snap23))));
                sx0 = vbslq_f64(sn0, x0, sx0); sy0 = vbslq_f64(sn0, y0, sy0);
                sx1 = vbslq_f64(sn1, x1, sx1); sy1 = vbslq_f64(sn1, y1, sy1);
                sx2 = vbslq_f64(sn2, x2, sx2); sy2 = vbslq_f64(sn2, y2, sy2);
                sx3 = vbslq_f64(sn3, x3, sx3); sy3 = vbslq_f64(sn3, y3, sy3);
            }
        }
        if (queue != q_stack) free(queue);
        return;
    }

    int q_head = 0;
    int pid[4] = {-1, -1, -1, -1};
    double lx[4] = {0}, ly[4] = {0}, lcnt[4] = {0}, lcx[4] = {0}, lcy[4] = {0};
    double lsx[4] = {0}, lsy[4] = {0};
    uint64_t lleft[4] = {0}, lbpow[4] = {8, 8, 8, 8}, lbrem[4] = {8, 8, 8, 8}, ladv[4] = {0};
    uint64_t act_arr[4] = {0, 0, 0, 0};
    uint64_t lactive = 0;

    for (int l = 0; l < 4 && q_head < q_len; l++) {
        int id = queue[q_head++];
        pid[l] = id;
        lx[l] = lsx[l] = rx[id];
        ly[l] = lsy[l] = ry[id];
        lcnt[l] = rcnt[id];
        lcx[l] = rcx[id];
        lcy[l] = rcy[id];
        lleft[l] = total_left;
        lbpow[l] = 8; lbrem[l] = 8; ladv[l] = 0;
        act_arr[l] = ~0ULL;
        lactive |= (1ULL << l);
    }

    float64x2_t x0 = vld1q_f64(lx),     x1 = vld1q_f64(lx + 2);
    float64x2_t y0 = vld1q_f64(ly),     y1 = vld1q_f64(ly + 2);
    float64x2_t cnt0 = vld1q_f64(lcnt), cnt1 = vld1q_f64(lcnt + 2);
    float64x2_t cx0 = vld1q_f64(lcx),   cx1 = vld1q_f64(lcx + 2);
    float64x2_t cy0 = vld1q_f64(lcy),   cy1 = vld1q_f64(lcy + 2);
    float64x2_t sx0 = vld1q_f64(lsx),   sx1 = vld1q_f64(lsx + 2);
    float64x2_t sy0 = vld1q_f64(lsy),   sy1 = vld1q_f64(lsy + 2);
    uint64x2_t left0 = vld1q_u64(lleft), left1 = vld1q_u64(lleft + 2);
    uint64x2_t bpow0 = vld1q_u64(lbpow), bpow1 = vld1q_u64(lbpow + 2);
    uint64x2_t brem0 = vld1q_u64(lbrem), brem1 = vld1q_u64(lbrem + 2);
    uint64x2_t adv0 = vdupq_n_u64(0),    adv1 = vdupq_n_u64(0);
    uint64x2_t act0 = vld1q_u64(act_arr), act1 = vld1q_u64(act_arr + 2);

    const uint64x2_t v_uone = vdupq_n_u64(1);
    const uint64x2_t v_uzero = vdupq_n_u64(0);
    const uint64x2_t v_b32  = vdupq_n_u64(32);
    const uint64x2_t v_b128 = vdupq_n_u64(128);
    const uint64x2_t v_b512 = vdupq_n_u64(512);

    while (lactive != 0) {
        if (q_head >= q_len && (lactive & (lactive - 1)) == 0) {
            /* Final 1 lone tail pixel of the whole row */
            vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
            vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
            vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
            vst1q_u64(lleft, left0); vst1q_u64(lleft + 2, left1);
            int l = __builtin_ctzll(lactive);
            int id = pid[l];
            if (lleft[l] > 0) {
                repeat_if_info tmp_a[2] = { a[0], a[1] };
                tmp_a[0].repeat_count = lleft[l];
                double v[5] = { lcy[l], lcx[l], lcnt[l], ly[l], lx[l] };
                (void)exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                rx[id] = v[4]; ry[id] = v[3]; rcnt[id] = v[2];
            } else {
                rx[id] = lx[l]; ry[id] = ly[l]; rcnt[id] = lcnt[l];
            }
            break;
        }

        float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0));
        float64x2_t yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
        float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1));
        float64x2_t yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
        uint64x2_t m0 = vandq_u64(vcltq_f64(vaddq_f64(yy0, xx0), v_rad), act0);
        uint64x2_t m1 = vandq_u64(vcltq_f64(vaddq_f64(yy1, xx1), v_rad), act1);

        float64x2_t t0, t1;
        if (__builtin_expect(x_mode == 1, 1)) {
            t0 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y0, x0)));
            t1 = vabsq_f64(vmulq_f64(v_m2, vmulq_f64(y1, x1)));
        } else if (x_mode == 0) {
            t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y0, x0))));
            t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y1, x1))));
        } else if (x_mode == 2) {
            t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y0, vabsq_f64(x0)))));
            t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(y1, vabsq_f64(x1)))));
        } else if (x_mode == 3) {
            t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y0), x0))));
            t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y1), x1))));
        } else {
            t0 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y0), vabsq_f64(x0)))));
            t1 = bp_exact_f64x2(vmulq_f64(v_m2, bp_exact_f64x2(vmulq_f64(vabsq_f64(y1), vabsq_f64(x1)))));
        }
        float64x2_t d0 = vsubq_f64(yy0, xx0);
        float64x2_t d1 = vsubq_f64(yy1, xx1);
        if (use_abs) { d0 = vabsq_f64(d0); d1 = vabsq_f64(d1); }

        x0 = vbslq_f64(m0, vaddq_f64(cx0, t0), x0);
        y0 = vbslq_f64(m0, vaddq_f64(cy0, d0), y0);
        cnt0 = vaddq_f64(cnt0, vbslq_f64(m0, v_one, v_zero));
        x1 = vbslq_f64(m1, vaddq_f64(cx1, t1), x1);
        y1 = vbslq_f64(m1, vaddq_f64(cy1, d1), y1);
        cnt1 = vaddq_f64(cnt1, vbslq_f64(m1, v_one, v_zero));

        /* 1-periodic turns sine fast-reject */
        uint64x2_t c0, c1;
        if (__builtin_expect(use_f32_sine, 1)) {
            float32x4_t fx = vcombine_f32(vcvt_f32_f64(x0), vcvt_f32_f64(x1));
            float32x4_t fy = vcombine_f32(vcvt_f32_f64(y0), vcvt_f32_f64(y1));
            float32x4_t fu = vmulq_f32(fx, vf_sc360);
            float32x4_t fv = vmulq_f32(fy, vf_sc360);
            float32x4_t fp = vsubq_f32(fu, vrndnq_f32(fu));
            float32x4_t fq = vsubq_f32(fv, vrndnq_f32(fv));
            float32x4_t fa = vsubq_f32(vabsq_f32(fp), vf_q25);
            float32x4_t fb = vsubq_f32(vabsq_f32(fq), vf_q25);
            float32x4_t fz = vfmaq_f32(vmulq_f32(fa, fa), fb, fb);
            uint32x4_t fin = vandq_u32(vcgtq_f32(vmulq_f32(fp, fq), vf_zero), vcleq_f32(fz, vf_zhi));
            c0 = vandq_u64(vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_low_u32(fin)))), act0);
            c1 = vandq_u64(vreinterpretq_u64_s64(vmovl_s32(vreinterpret_s32_u32(vget_high_u32(fin)))), act1);
        } else {
            float64x2_t u0 = vmulq_f64(x0, v_sc360);
            float64x2_t u1 = vmulq_f64(x1, v_sc360);
            float64x2_t v0 = vmulq_f64(y0, v_sc360);
            float64x2_t v1 = vmulq_f64(y1, v_sc360);
            float64x2_t p0 = vsubq_f64(u0, vrndnq_f64(u0));
            float64x2_t p1 = vsubq_f64(u1, vrndnq_f64(u1));
            float64x2_t q0 = vsubq_f64(v0, vrndnq_f64(v0));
            float64x2_t q1 = vsubq_f64(v1, vrndnq_f64(v1));
            float64x2_t a0 = vsubq_f64(vabsq_f64(p0), v_q25);
            float64x2_t a1 = vsubq_f64(vabsq_f64(p1), v_q25);
            float64x2_t b0 = vsubq_f64(vabsq_f64(q0), v_q25);
            float64x2_t b1 = vsubq_f64(vabsq_f64(q1), v_q25);
            float64x2_t z0 = vfmaq_f64(vmulq_f64(a0, a0), b0, b0);
            float64x2_t z1 = vfmaq_f64(vmulq_f64(a1, a1), b1, b1);
            uint64x2_t in0 = vandq_u64(vcgtq_f64(vmulq_f64(p0, q0), v_zero), vcleq_f64(z0, v_zhi_norm));
            uint64x2_t in1 = vandq_u64(vcgtq_f64(vmulq_f64(p1, q1), v_zero), vcleq_f64(z1, v_zhi_norm));
            uint64x2_t big0 = vorrq_u64(vcgeq_f64(vabsq_f64(u0), v_1e6_norm), vcgeq_f64(vabsq_f64(v0), v_1e6_norm));
            uint64x2_t big1 = vorrq_u64(vcgeq_f64(vabsq_f64(u1), v_1e6_norm), vcgeq_f64(vabsq_f64(v1), v_1e6_norm));
            c0 = vandq_u64(vorrq_u64(in0, big0), act0);
            c1 = vandq_u64(vorrq_u64(in1, big1), act1);
        }

        left0 = vsubq_u64(left0, vandq_u64(v_uone, act0));
        left1 = vsubq_u64(left1, vandq_u64(v_uone, act1));
        brem0 = vsubq_u64(brem0, vandq_u64(v_uone, act0));
        brem1 = vsubq_u64(brem1, vandq_u64(v_uone, act1));
        adv0 = vsubq_u64(adv0, m0);
        adv1 = vsubq_u64(adv1, m1);

        uint64x2_t stopped0 = vbicq_u64(act0, m0);
        uint64x2_t stopped1 = vbicq_u64(act1, m1);
        uint64x2_t eq0 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x0), vreinterpretq_u64_f64(sx0)),
                                             vceqq_u64(vreinterpretq_u64_f64(y0), vreinterpretq_u64_f64(sy0))), act0);
        uint64x2_t eq1 = vandq_u64(vandq_u64(vceqq_u64(vreinterpretq_u64_f64(x1), vreinterpretq_u64_f64(sx1)),
                                             vceqq_u64(vreinterpretq_u64_f64(y1), vreinterpretq_u64_f64(sy1))), act1);
        uint64x2_t done0 = vandq_u64(vceqq_u64(left0, v_uzero), act0);
        uint64x2_t done1 = vandq_u64(vceqq_u64(left1, v_uzero), act1);
        uint64x2_t snap0 = vandq_u64(vceqq_u64(brem0, v_uzero), act0);
        uint64x2_t snap1 = vandq_u64(vceqq_u64(brem1, v_uzero), act1);

        uint64x2_t nwt_snap0 = vandq_u64(snap0, vorrq_u64(vceqq_u64(bpow0, v_b32), vorrq_u64(vceqq_u64(bpow0, v_b128), vceqq_u64(bpow0, v_b512))));
        uint64x2_t nwt_snap1 = vandq_u64(snap1, vorrq_u64(vceqq_u64(bpow1, v_b32), vorrq_u64(vceqq_u64(bpow1, v_b128), vceqq_u64(bpow1, v_b512))));
        uint64x2_t rare = vorrq_u64(
            vorrq_u64(vorrq_u64(c0, c1), vorrq_u64(stopped0, stopped1)),
            vorrq_u64(vorrq_u64(eq0, eq1), vorrq_u64(vorrq_u64(done0, done1), vorrq_u64(nwt_snap0, nwt_snap1))));

        if (__builtin_expect(vmaxvq_u32(vreinterpretq_u32_u64(rare)) != 0, 0)) {
            uint64_t cm[4], sm[4], eqm[4], dm[4], snm[4];
            vst1q_u64(cm, c0); vst1q_u64(cm + 2, c1);
            vst1q_u64(sm, stopped0); vst1q_u64(sm + 2, stopped1);
            vst1q_u64(eqm, eq0); vst1q_u64(eqm + 2, eq1);
            vst1q_u64(dm, done0); vst1q_u64(dm + 2, done1);
            vst1q_u64(snm, snap0); vst1q_u64(snm + 2, snap1);
            vst1q_f64(lx, x0); vst1q_f64(lx + 2, x1);
            vst1q_f64(ly, y0); vst1q_f64(ly + 2, y1);
            vst1q_f64(lcnt, cnt0); vst1q_f64(lcnt + 2, cnt1);
            vst1q_f64(lsx, sx0); vst1q_f64(lsx + 2, sx1);
            vst1q_f64(lsy, sy0); vst1q_f64(lsy + 2, sy1);
            vst1q_u64(lleft, left0); vst1q_u64(lleft + 2, left1);
            vst1q_u64(lbpow, bpow0); vst1q_u64(lbpow + 2, bpow1);
            vst1q_u64(lbrem, brem0); vst1q_u64(lbrem + 2, brem1);
            vst1q_u64(ladv, adv0); vst1q_u64(ladv + 2, adv1);

            for (int l = 0; l < 4; l++) {
                if (!act_arr[l]) continue;
                bool tr = false;
                if (cm[l] && pair_sine_gt_z(lx[l], ly[l], sc, thr, z_hi, a_hi)) {
                    ly[l] = yset;
                    tr = true;
                }
                bool finished = false;
                if (dm[l]) {
                    finished = true;
                } else if (sm[l] && !tr) {
                    finished = true;
                } else if (tr) {
                    /* Once y == yset and escaped, subsequent iterations never change (x, y, cnt). */
                    if (!(bp_exact_mul(ly[l], ly[l]) + bp_exact_mul(lx[l], lx[l]) < rad)) {
                        finished = true;
                    }
                }
                if (!finished && !tr && eqm[l]) {
                    uint64_t bper = lbpow[l] - lbrem[l];
                    if (bper > 0 && lleft[l] >= bper &&
                        (!ladv[l] || (fabs(lcnt[l]) < 0x1p52 && trunc(lcnt[l]) == lcnt[l]))) {
                        if (ladv[l]) lcnt[l] += (double)((lleft[l] / bper) * ladv[l]);
                        uint64_t rem = lleft[l] % bper;
                        if (rem > 0) {
                            repeat_if_info tmp_a[2] = { a[0], a[1] };
                            tmp_a[0].repeat_count = rem;
                            double v[5] = { lcy[l], lcx[l], lcnt[l], ly[l], lx[l] };
                            (void)exec_pair_quad(tmp_a, v, NULL, 5, qkind);
                            lx[l] = v[4]; ly[l] = v[3]; lcnt[l] = v[2];
                        }
                        finished = true;
                    }
                }
                if (!finished && snm[l]) {
                    lsx[l] = lx[l]; lsy[l] = ly[l];
                    lbpow[l] <<= 1;
                    lbrem[l] = lbpow[l];
                    ladv[l] = 0;
                    if ((lbpow[l] == 64 || lbpow[l] == 256 || lbpow[l] == 1024) && lleft[l] >= 128 &&
                        thr > 0.0 && fabs(sc) <= 1e7) {
                        double ax, ay, R, l_lip;
                        if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, lx[l], ly[l], lcx[l], lcy[l],
                                                       &ax, &ay, &R, &l_lip)) {
                            double rx_a = fmod(ax * sc, 360.0), ry_a = fmod(ay * sc, 360.0);
                            double sa = fabs(sin(rx_a * BP_PS_DEG_TO_RAD));
                            double sb = fabs(sin(ry_a * BP_PS_DEG_TO_RAD));
                            double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
                            if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                                lx[l] = ax; ly[l] = ay; lcnt[l] += (double)lleft[l];
                                finished = true;
                            }
                        }
                    }
                }
                if (finished) {
                    int id = pid[l];
                    rx[id] = lx[l]; ry[id] = ly[l]; rcnt[id] = lcnt[l];
                    if (q_head < q_len) {
                        int nid = queue[q_head++];
                        pid[l] = nid;
                        lx[l] = lsx[l] = rx[nid];
                        ly[l] = lsy[l] = ry[nid];
                        lcnt[l] = rcnt[nid];
                        lcx[l] = rcx[nid];
                        lcy[l] = rcy[nid];
                        lleft[l] = total_left;
                        lbpow[l] = 8; lbrem[l] = 8; ladv[l] = 0;
                        act_arr[l] = ~0ULL;
                    } else {
                        pid[l] = -1;
                        act_arr[l] = 0;
                        lactive &= ~(1ULL << l);
                        lleft[l] = 0; lbrem[l] = 8;
                    }
                }
            }
            x0 = vld1q_f64(lx); x1 = vld1q_f64(lx + 2);
            y0 = vld1q_f64(ly); y1 = vld1q_f64(ly + 2);
            cnt0 = vld1q_f64(lcnt); cnt1 = vld1q_f64(lcnt + 2);
            cx0 = vld1q_f64(lcx); cx1 = vld1q_f64(lcx + 2);
            cy0 = vld1q_f64(lcy); cy1 = vld1q_f64(lcy + 2);
            sx0 = vld1q_f64(lsx); sx1 = vld1q_f64(lsx + 2);
            sy0 = vld1q_f64(lsy); sy1 = vld1q_f64(lsy + 2);
            left0 = vld1q_u64(lleft); left1 = vld1q_u64(lleft + 2);
            bpow0 = vld1q_u64(lbpow); bpow1 = vld1q_u64(lbpow + 2);
            brem0 = vld1q_u64(lbrem); brem1 = vld1q_u64(lbrem + 2);
            adv0 = vld1q_u64(ladv); adv1 = vld1q_u64(ladv + 2);
            act0 = vld1q_u64(act_arr); act1 = vld1q_u64(act_arr + 2);
        } else {
            /* Update Brent snapshot in-register when no rare event fired */
            bpow0 = vbslq_u64(snap0, vshlq_n_u64(bpow0, 1), bpow0);
            bpow1 = vbslq_u64(snap1, vshlq_n_u64(bpow1, 1), bpow1);
            brem0 = vbslq_u64(snap0, bpow0, brem0);
            brem1 = vbslq_u64(snap1, bpow1, brem1);
            sx0 = vbslq_f64(snap0, x0, sx0);
            sy0 = vbslq_f64(snap0, y0, sy0);
            sx1 = vbslq_f64(snap1, x1, sx1);
            sy1 = vbslq_f64(snap1, y1, sy1);
            adv0 = vbicq_u64(adv0, snap0);
            adv1 = vbicq_u64(adv1, snap1);
        }
    }

    if (queue != q_stack) free(queue);
}
#endif

static int exec_pair_quad(const repeat_if_info *a, double *stack, uint8_t *types, int sp, int qkind) {
    const int x_mode = (qkind & 0xF) - 1;
    const bool use_abs = (qkind >> 4) != 0;
    double *st = stack + sp;
    double x = st[-1], y = st[-2], cnt = st[-3];
    const double cx = st[-4], cy = st[-5];
    const double rad = a[0].consts[0], m2 = a[0].consts[1];
    const double thr = a[1].consts[0], sc = a[1].consts[1], yset = a[1].consts[2];
    const double z_hi = (thr > 0.0 && thr < 1.0) ? (-log(thr) + 2e-4) : 0.0;
    const double a_hi = (z_hi > 0.0) ? (sqrt(2.0 * z_hi) / BP_PS_DEG_TO_RAD + 1e-4) : 180.0;
    uint64_t left = a->repeat_count;
    int written = 0;
    /* Fixed-point + sine-trap contraction certificate: if orbit is already trapped
     * inside a contractive disk D(ax,ay; R) < rad and sin(x*sc)*sin(y*sc) <= thr
     * throughout D, the remaining iterations never escape and never trigger the trap. */
    if (left >= 64 && thr > 0.0 && fabs(sc) <= 1e7) {
        double ax, ay, R, l_lip;
        if (esc_newton_fixed_point_out(x_mode, use_abs, m2, rad, x, y, cx, cy, &ax, &ay, &R, &l_lip)) {
            double rx = fmod(ax * sc, 360.0), ry = fmod(ay * sc, 360.0);
            double sa = fabs(sin(rx * BP_PS_DEG_TO_RAD));
            double sb = fabs(sin(ry * BP_PS_DEG_TO_RAD));
            double dr = R * fabs(sc) * BP_PS_DEG_TO_RAD + 1e-9;
            if ((sa + dr) * (sb + dr) < thr - 1e-9) {
                st[-1] = ax; st[-2] = ay; st[-3] = cnt + (double)left;
                if (types) memset(types + sp - 3, 0, 3);
                return 3;
            }
        }
    }
    enum { QH_BITS = 6, QH_N = 1 << QH_BITS, QH_WARM = 192 };
    uint64_t hx[QH_N], hy[QH_N];
    int64_t hc[QH_N];
    uint32_t hst[QH_N];
    bool hst_init = false;
    uint32_t it = 0;
    int detect = 1;
    /* Brent fallback state for orbits longer than the hash warm-up. */
    int brent = 0;
    uint64_t b_power = 1, b_period = 0, b_adv = 0;
    double snapx = 0, snapy = 0;
    while (left) {
        left--;
        it++;
        double xx = bp_exact_mul(x, x), yy = bp_exact_mul(y, y);
        double sum = yy + xx;
        int moved = sum < rad;
        if (moved) {
            double term;
            if (x_mode == 0) {
                term = bp_exact_mul(m2, bp_exact_mul(y, x));
            } else if (x_mode == 1) {
                term = fabs(bp_exact_mul(m2, bp_exact_mul(y, x)));
            } else if (x_mode == 2) {
                term = bp_exact_mul(m2, bp_exact_mul(y, fabs(x)));
            } else if (x_mode == 3) {
                term = bp_exact_mul(m2, bp_exact_mul(fabs(y), x));
            } else {
                term = bp_exact_mul(m2, bp_exact_mul(fabs(y), fabs(x)));
            }
            double delta = bp_exact_step(yy - xx);
            if (use_abs) delta = fabs(delta);
            x = cx + term;
            y = cy + delta;
            cnt = cnt + 1.0;
            written = 3;
        }
        if (pair_sine_gt_z(x, y, sc, thr, z_hi, a_hi)) {
            y = yset;
            if (!written) written = 2;
        } else if (!moved) {
            break; /* Both guards stay false forever. */
        }
        if (detect) {
            if (it >= 8) {
                if (!hst_init) {
                    memset(hst, 0, sizeof(hst));
                    hst_init = true;
                }
                uint64_t xb = bp_dbits(x), yb = bp_dbits(y);
                uint32_t h = (uint32_t)(((xb * 0x9e3779b97f4a7c15ULL) ^ (yb * 0xc2b2ae3d27d4eb4fULL)) >> (64 - QH_BITS));
                uint32_t s = hst[h];
                if (s && hx[h] == xb && hy[h] == yb) {
                    uint64_t p = (uint64_t)(it - s);
                    if (p > 0) {
                        if (fabs(cnt) < 0x1p52 && trunc(cnt) == cnt) {
                            int64_t adv = (int64_t)cnt - hc[h];
                            uint64_t q = left / p;
                            cnt = cnt + (double)(q * (uint64_t)adv);
                            left %= p;
                        }
                        detect = 0;
                    }
                } else {
                    hst[h] = it; hx[h] = xb; hy[h] = yb; hc[h] = (int64_t)cnt;
                }
                if (it == QH_WARM && left) {
                    detect = 0;
                    brent = 1;
                    snapx = x; snapy = y;
                    b_power = 1; b_period = 0; b_adv = 0;
                }
            }
        } else if (brent) {
            if (moved) b_adv++;
            b_period++;
            if (x == snapx && y == snapy && bp_dbits(x) == bp_dbits(snapx) && bp_dbits(y) == bp_dbits(snapy) &&
                left >= b_period &&
                (!b_adv || (fabs(cnt) < 0x1p52 && trunc(cnt) == cnt))) {
                if (b_adv) cnt = cnt + (double)((left / b_period) * b_adv);
                left %= b_period;
            }
            if (b_period == b_power) {
                snapx = x; snapy = y;
                b_power *= 2; b_period = 0; b_adv = 0;
            }
        }
    }
    st[-1] = x; st[-2] = y; st[-3] = cnt;
    if (types && written) memset(types + sp - written, 0, (size_t)written);
    return written;
}

static int exec_pair(const repeat_if_info *a, double *stack, uint8_t *types, int sp) {
    if (sp < a->R || !a->repeat_count) return 0;
    int c = a->cnt_slots[0];
    bool small = a->K == 3 && c == 2 && a[1].R == 2 && a[1].K == 2;
    if (small) {
        int qkind = __atomic_load_n(&((repeat_if_info *)a)->pair_qkind, __ATOMIC_RELAXED);
        if (qkind == 0) {
            int computed = pair_quadratic(a);
            qkind = computed > 0 ? computed : -1;
            __atomic_store_n(&((repeat_if_info *)a)->pair_qkind, qkind, __ATOMIC_RELAXED);
        }
        if (qkind > 0) return exec_pair_quad(a, stack, types, sp, qkind);
    }
    double r[2][BP_PS_IR_REGS_MAX], snapshot[BP_PS_SLOT_MAX];
    for (int j = 0; j < 2; j++) {
        for (int k = 0; k < a[j].n_consts; k++) r[j][a[j].R+k] = a[j].consts[k];
    }
    for (int k = 0; k < a->R; k++) r[0][k] = stack[sp-1-k];
    size_t bytes = (size_t)a->K * sizeof(double);
    int written = 0;
    memcpy(snapshot, r[0], bytes);
    unsigned period = 0, power = 1, advances = 0;
    uint64_t left = a->repeat_count;
    while (left) {
        left--;
        for (int j = 0; j < 2; j++) {
            const repeat_if_info *q = a+j;
            double *v = r[j];
            if (j) {
                if (small) memcpy(v, r[0], 2 * sizeof(double));
                else memcpy(v, r[0], (size_t)q->R * sizeof(double));
            }
            exec_ir_range(q->insns, 0, q->n_cond_insns, v);
            if (!v[q->cond_reg]) continue;
            exec_ir_range(q->insns, q->n_cond_insns, q->n_insns, v);
            if (small) {
                double x = v[q->out_regs[0]], y = v[q->out_regs[1]];
                r[0][0] = x;
                r[0][1] = y;
            } else {
                double tmp[BP_PS_SLOT_MAX];
                for (int k = 0; k < q->K; k++) tmp[k] = v[q->out_regs[k]];
                memcpy(r[0], tmp, (size_t)q->K * sizeof(double));
            }
            if (written < q->K) written = q->K;
            if (!j) { r[0][c] += 1.0; advances++; }
        }
        /* Brent detection at pair boundaries. Compare all changing state
         * bit-for-bit except the independent counter. Skip only whole cycles. */
        period++;
        if (!small) snapshot[c] = r[0][c];
        bool same = small ? !memcmp(snapshot, r[0], 2 * sizeof(double))
                          : !memcmp(snapshot, r[0], bytes);
        if (same && left >= period &&
            (!advances || (fabs(r[0][c]) < 0x1p52 && trunc(r[0][c]) == r[0][c]))) {
            if (advances) r[0][c] += (double)((left / period) * advances);
            left %= period;
        }
        if (period == power) {
            if (small) memcpy(snapshot, r[0], 2 * sizeof(double));
            else memcpy(snapshot, r[0], bytes);
            power *= 2; period = advances = 0;
        }
    }
    if (types && written) memset(types + sp - written, 0, (size_t)written);
    for (int k = 0; k < written; k++) stack[sp-1-k] = r[0][k];
    return written;
}


/* ---- Specialized native escape loop -------------------------------------
 * Recognizes the quadratic escape loop ("mandelbrot" repeat-if):
 *   cond: x2 = x*x; y2 = y*y; s = x2 + y2; c = (s < bound)
 *   body: t = y*x; nx = two*t + cx; d = y2 - x2; ny = cy + d
 *   nc:   slot0 <- nx, slot1 <- ny; pure counter slot2 += 1
 * and executes it natively (2x NEON f64x2, 4 lanes at once) with exactly the
 * same per-lane arithmetic (consts[1] == 2 makes the fused multiply by two
 * exact) and the same Brent cycle-snapshot schedule as the IR interpreter /
 * JIT. Pattern-matched on the IR only, so it is valid for any PDF.
 */
typedef double esc2d __attribute__((vector_size(16)));
typedef long long esc2i __attribute__((vector_size(16)));

static inline esc2d esc_mul2(esc2d a, esc2d b) {
    esc2d r = a * b;
#if defined(__aarch64__)
    __asm__("" : "+w"(r));
#elif defined(__x86_64__) || defined(__i386__)
    __asm__("" : "+x"(r));
#endif
    return r;
}
static inline esc2d esc_round2(esc2d r) {
#if defined(__aarch64__)
    __asm__("" : "+w"(r));
#elif defined(__x86_64__) || defined(__i386__)
    __asm__("" : "+x"(r));
#endif
    return r;
}
static inline esc2d esc_abs2(esc2d a) {
    esc2i m = { 0x7fffffffffffffffLL, 0x7fffffffffffffffLL };
    return (esc2d)((esc2i)a & m);
}
static inline esc2d esc_max2(esc2d a, esc2d b) {
    esc2i m = (esc2i)(b <= a);
    return (esc2d)(((esc2i)a & m) | ((esc2i)b & ~m));
}
static inline __attribute__((unused)) esc2d esc_fma2(esc2d a, esc2d b, esc2d c) {
#if defined(__FMA__) && (defined(__x86_64__) || defined(__i386__))
    return (esc2d)_mm_fmadd_pd((__m128d)a, (__m128d)b, (__m128d)c);
#else
    esc2d r;
    r[0] = __builtin_fma(a[0], b[0], c[0]);
    r[1] = __builtin_fma(a[1], b[1], c[1]);
    return r;
#endif
}
static inline esc2i esc_brent_mask(esc2d nx, esc2d ny, esc2d snx, esc2d sny, esc2d veps, esc2i am) {
    /* |nx-snx|<=eps && |ny-sny|<=eps; NaN-ignoring max is fine (cold path rechecks) */
    esc2d q = esc_max2(esc_abs2(nx - snx), esc_abs2(ny - sny));
    return (esc2i)(q <= veps) & am;
}

static int escape_shape_check_ex(const repeat_if_info *ri, bool allow_any_fma_m2) {
    if (ri->R != 5 || ri->n_consts != 2 || ri->n_cond_insns != 4 || ri->cond_reg != 10) return 0;
    if (ri->n_insns < 8 || ri->n_insns > 14 || ri->total_regs > 24) return 0;
    if (ri->K != 3 || ri->n_cnt != 1 || ri->cnt_slots[0] != 2 || ri->cnt_deltas[0] != 1.0) return 0;
    if (ri->n_nc != 2 || ri->nc_slots[0] != 0 || ri->nc_slots[1] != 1) return 0;
    if (ri->out_regs[2] != 2) return 0;
    if (ri->out_is_bool[0] || ri->out_is_bool[1] || ri->out_is_bool[2]) return 0;
    if (ri->repeat_count < 1) return 0;
    if (!(ri->consts[0] > 0.0) || !(ri->consts[0] <= 1e300)) return 0;
    static const ir_insn cond4[4] = {
        { IR_MUL, 7, 0, 0, 0 }, { IR_MUL, 8, 1, 1, 0 }, { IR_ADD, 9, 7, 8, 0 }, { IR_LT, 10, 9, 5, 0 }
    };
    for (int i = 0; i < 4; i++) {
        const ir_insn *p = &cond4[i], *q = &ri->insns[i];
        if (p->op != q->op || p->dst != q->dst) return 0;
        if (i == 2) {
            if (!((q->a == 7 && q->b == 8) || (q->a == 8 && q->b == 7))) return 0;
        } else if (p->a != q->a || p->b != q->b) return 0;
    }
    enum {
        T_NONE = 0, T_X, T_Y, T_CX, T_CY, T_M2, T_XX, T_YY,
        T_AX, T_AY, T_XY, T_AXY, T_XAY, T_AXAY,
        T_TERM0, T_TERM1, T_TERM2, T_TERM3, T_TERM4,
        T_XOUT0, T_XOUT1, T_XOUT2, T_XOUT3, T_XOUT4,
        T_DIFF, T_ADIFF, T_YOUT0, T_YOUT1
    };
    int tag[24] = {0};
    tag[0] = T_X; tag[1] = T_Y; tag[3] = T_CX; tag[4] = T_CY; tag[6] = T_M2;
    tag[7] = T_XX; tag[8] = T_YY;
    for (int i = 4; i < ri->n_insns; i++) {
        const ir_insn *q = &ri->insns[i];
        if (q->dst < 0 || q->dst >= 24) return 0;
        int ta = (q->a >= 0 && q->a < 24) ? tag[q->a] : T_NONE;
        int tb = (q->b >= 0 && q->b < 24) ? tag[q->b] : T_NONE;
        int tc = (q->c >= 0 && q->c < 24) ? tag[q->c] : T_NONE;
        int out = T_NONE;
        if (q->op == IR_ABS) {
            if (ta == T_X) out = T_AX;
            else if (ta == T_Y) out = T_AY;
            else if (ta == T_TERM0) out = T_TERM1;
            else if (ta == T_XY) out = T_AXAY;
            else if (ta == T_DIFF) out = T_ADIFF;
        } else if (q->op == IR_MUL) {
            if ((ta == T_X && tb == T_Y) || (ta == T_Y && tb == T_X)) out = T_XY;
            else if ((ta == T_AX && tb == T_Y) || (ta == T_Y && tb == T_AX)) out = T_AXY;
            else if ((ta == T_X && tb == T_AY) || (ta == T_AY && tb == T_X)) out = T_XAY;
            else if ((ta == T_AX && tb == T_AY) || (ta == T_AY && tb == T_AX)) out = T_AXAY;
            else if ((ta == T_M2 && tb == T_XY) || (ta == T_XY && tb == T_M2)) out = T_TERM0;
            else if ((ta == T_M2 && tb == T_AXY) || (ta == T_AXY && tb == T_M2)) out = T_TERM2;
            else if ((ta == T_M2 && tb == T_XAY) || (ta == T_XAY && tb == T_M2)) out = T_TERM3;
            else if ((ta == T_M2 && tb == T_AXAY) || (ta == T_AXAY && tb == T_M2)) out = T_TERM4;
        } else if (q->op == IR_FMA) {
            if ((allow_any_fma_m2 || ri->consts[1] == 2.0) && tc == T_CX) {
                if ((ta == T_M2 && tb == T_XY) || (ta == T_XY && tb == T_M2)) out = T_XOUT0;
                else if ((ta == T_M2 && tb == T_AXY) || (ta == T_AXY && tb == T_M2)) out = T_XOUT2;
                else if ((ta == T_M2 && tb == T_XAY) || (ta == T_XAY && tb == T_M2)) out = T_XOUT3;
                else if ((ta == T_M2 && tb == T_AXAY) || (ta == T_AXAY && tb == T_M2)) out = T_XOUT4;
            }
        } else if (q->op == IR_SUB) {
            if (ta == T_YY && tb == T_XX) out = T_DIFF;
            else if (ta == T_XX && tb == T_YY) out = T_DIFF;
        } else if (q->op == IR_ADD) {
            if (ta == T_CX && tb >= T_TERM0 && tb <= T_TERM4) out = T_XOUT0 + (tb - T_TERM0);
            else if (tb == T_CX && ta >= T_TERM0 && ta <= T_TERM4) out = T_XOUT0 + (ta - T_TERM0);
            else if ((ta == T_CY && tb == T_DIFF) || (tb == T_CY && ta == T_DIFF)) out = T_YOUT0;
            else if ((ta == T_CY && tb == T_ADIFF) || (tb == T_CY && ta == T_ADIFF)) out = T_YOUT1;
        }
        if (out == T_NONE) return 0;
        if (q->op == IR_SUB && ta == T_XX && tb == T_YY) {
            bool used_by_abs = false;
            for (int k = i + 1; k < ri->n_insns; k++) {
                if (ri->insns[k].op == IR_ABS && ri->insns[k].a == q->dst) used_by_abs = true;
            }
            if (!used_by_abs) return 0;
        }
        tag[q->dst] = out;
    }
    int tx = (ri->out_regs[0] >= 0 && ri->out_regs[0] < 24) ? tag[ri->out_regs[0]] : T_NONE;
    int ty = (ri->out_regs[1] >= 0 && ri->out_regs[1] < 24) ? tag[ri->out_regs[1]] : T_NONE;
    if (tx < T_XOUT0 || tx > T_XOUT4) return 0;
    if (ty != T_YOUT0 && ty != T_YOUT1) return 0;
    int x_mode = tx - T_XOUT0;
    int y_mode = (ty == T_YOUT1) ? 1 : 0;
    return (y_mode << 4) | (x_mode + 1);
}

static int escape_shape_check(const repeat_if_info *ri) {
    return escape_shape_check_ex(ri, false);
}

static int escape_shape(const repeat_if_info *ri) {
    int c = __atomic_load_n(&((repeat_if_info *)ri)->esc_cache, __ATOMIC_RELAXED);
    if (c) return (c >= 2) ? (c - 1) : 0;
    int qk = escape_shape_check(ri);
    __atomic_store_n(&((repeat_if_info *)ri)->esc_cache, qk ? (qk + 1) : 1, __ATOMIC_RELAXED);
    return qk;
}

static inline void escape_step_scalar(double x, double y, double cx, double cy, double m2,
                                      int x_mode, bool use_abs, double *nx, double *ny) {
    double xx = bp_exact_mul(x, x), yy = bp_exact_mul(y, y);
    double term;
    if (x_mode == 0) term = bp_exact_mul(m2, bp_exact_mul(y, x));
    else if (x_mode == 1) term = fabs(bp_exact_mul(m2, bp_exact_mul(y, x)));
    else if (x_mode == 2) term = bp_exact_mul(m2, bp_exact_mul(y, fabs(x)));
    else if (x_mode == 3) term = bp_exact_mul(m2, bp_exact_mul(fabs(y), x));
    else term = bp_exact_mul(m2, bp_exact_mul(fabs(y), fabs(x)));
    double delta = bp_exact_sub(yy, xx);
    if (use_abs) delta = fabs(delta);
    *nx = bp_exact_step(cx + term);
    *ny = bp_exact_step(cy + delta);
}

/* scalar single-lane version (scalar shading paths / non-brent repeats) */
__attribute__((noinline))
static void escape_lane(const repeat_if_info *ri, double x_in, double y_in, double cnt_in,
                        double cx, double cy, double *out_x, double *out_y, double *out_cnt) {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
    const int qkind = escape_shape(ri);
    const int x_mode = (qkind & 0xF) - 1;
    const bool use_abs = (qkind >> 4) != 0;
    const double bound = ri->consts[0], m2 = ri->consts[1];
    const uint64_t rep = ri->repeat_count;
    double x = x_in, y = y_in, ox = x, oy = y;
    if (rep >= 64) {
        double snx = x, sny = y;
        uint64_t lam = 0, power = 1, it = 0;
        for (;;) {
            double xx = x * x, yy = y * y;
            double s = xx + yy;
            if (!(s < bound)) { ox = x; oy = y; *out_cnt = cnt_in + (double)it; break; }
            double nx, ny;
            escape_step_scalar(x, y, cx, cy, m2, x_mode, use_abs, &nx, &ny);
            x = nx; y = ny;
            lam++;
            if (it >= 16) {
                double dx = x - snx; if (dx < 0) dx = -dx;
                double dy = y - sny; if (dy < 0) dy = -dy;
                if (dx <= 1e-15 && dy <= 1e-15) {
                    uint64_t rem = rep - 1ULL - it, phase = rem % lam;
                    for (uint64_t q = 0; q < phase; q++) {
                        double nx2, ny2;
                        escape_step_scalar(x, y, cx, cy, m2, x_mode, use_abs, &nx2, &ny2);
                        x = nx2; y = ny2;
                    }
                    ox = x; oy = y; *out_cnt = cnt_in + (double)rep;
                    break;
                }
            }
            if (lam == power) { snx = x; sny = y; power <<= 1; lam = 0; }
            it++;
            if (it >= rep) { ox = x; oy = y; *out_cnt = cnt_in + (double)rep; break; }
        }
    } else {
        uint64_t it = 0;
        for (;;) {
            double xx = x * x, yy = y * y;
            double s = xx + yy;
            if (!(s < bound)) { ox = x; oy = y; *out_cnt = cnt_in + (double)it; break; }
            double nx, ny;
            escape_step_scalar(x, y, cx, cy, m2, x_mode, use_abs, &nx, &ny);
            x = nx; y = ny;
            it++;
            if (it >= rep) { ox = x; oy = y; *out_cnt = cnt_in + (double)rep; break; }
        }
    }
    *out_x = ox; *out_y = oy;
}

typedef struct {
    esc2d x0, y0, x1, y1;       /* state at start of the iteration */
    esc2d nx0, ny0, nx1, ny1;   /* state after the body update */
    esc2d cx0, cy0, cx1, cy1;
    esc2d snx0, sny0, snx1, sny1;
    double cntin[4], ox[4], oy[4], oc[4];
    double m2;
    int x_mode;
    bool use_abs;
    uint32_t active;
    uint64_t it, lam, power, rep;
    int done;
} Esc4;

/* Cold path: lane escapes, Brent match, snapshot bookkeeping, loop end. */
__attribute__((noinline))
static void esc4_cold(Esc4 *s, esc2i f0v, esc2i f1v, esc2i b0v, esc2i b1v) {
    long long fb[4] = { f0v[0], f0v[1], f1v[0], f1v[1] };
    long long bb[4] = { b0v[0], b0v[1], b1v[0], b1v[1] };
    uint32_t active = s->active;
    uint64_t it = s->it, rep = s->rep;
    uint64_t lam = s->lam + 1, power = s->power;
    double tx[4], ty[4];
    if (fb[0] | fb[1] | fb[2] | fb[3]) {
        *(esc2d *)&tx[0] = s->x0; *(esc2d *)&tx[2] = s->x1;
        *(esc2d *)&ty[0] = s->y0; *(esc2d *)&ty[2] = s->y1;
        for (int l = 0; l < 4; l++) {
            if ((active & (1u << l)) && fb[l]) {
                s->ox[l] = tx[l]; s->oy[l] = ty[l]; s->oc[l] = s->cntin[l] + (double)it;
                active &= ~(1u << l);
            }
        }
    }
    if (active && (bb[0] | bb[1] | bb[2] | bb[3])) {
        *(esc2d *)&tx[0] = s->nx0; *(esc2d *)&tx[2] = s->nx1;
        *(esc2d *)&ty[0] = s->ny0; *(esc2d *)&ty[2] = s->ny1;
        for (int l = 0; l < 4; l++) {
            if (!((active & (1u << l)) && bb[l])) continue;
            double snx, sny, cx, cy;
            if (l == 0) { snx = s->snx0[0]; sny = s->sny0[0]; cx = s->cx0[0]; cy = s->cy0[0]; }
            else if (l == 1) { snx = s->snx0[1]; sny = s->sny0[1]; cx = s->cx0[1]; cy = s->cy0[1]; }
            else if (l == 2) { snx = s->snx1[0]; sny = s->sny1[0]; cx = s->cx1[0]; cy = s->cy1[0]; }
            else { snx = s->snx1[1]; sny = s->sny1[1]; cx = s->cx1[1]; cy = s->cy1[1]; }
            double dx = tx[l] - snx, dy = ty[l] - sny;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx <= 1e-15 && dy <= 1e-15) {
                uint64_t rem = rep - 1ULL - it, phase = rem % lam;
                double px = tx[l], py = ty[l];
                for (uint64_t q = 0; q < phase; q++) {
                    double nx2, ny2;
                    escape_step_scalar(px, py, cx, cy, s->m2, s->x_mode, s->use_abs, &nx2, &ny2);
                    px = nx2; py = ny2;
                }
                s->ox[l] = px; s->oy[l] = py; s->oc[l] = s->cntin[l] + (double)rep;
                active &= ~(1u << l);
            }
        }
    }
    if (lam == power) {
        s->snx0 = s->nx0; s->sny0 = s->ny0; s->snx1 = s->nx1; s->sny1 = s->ny1;
        power <<= 1; lam = 0;
    }
    it++;
    if (active && it >= rep) {
        *(esc2d *)&tx[0] = s->nx0; *(esc2d *)&tx[2] = s->nx1;
        *(esc2d *)&ty[0] = s->ny0; *(esc2d *)&ty[2] = s->ny1;
        for (int l = 0; l < 4; l++) {
            if (active & (1u << l)) { s->ox[l] = tx[l]; s->oy[l] = ty[l]; s->oc[l] = s->cntin[l] + (double)rep; }
        }
        active = 0;
    }
    s->active = active; s->it = it; s->lam = lam; s->power = power;
    s->done = (active == 0);
}

typedef struct {
    int64_t bx, by;
    double u0, u1, v0, v1;
    int8_t res; /* 0=empty, 1=proven_inside, -1=unknown */
} esc_tile_entry;

typedef struct {
    const repeat_if_info *ri;
    double L, ih, rad_c;
    double x[2][128], y[2][128], x2[2][128], y2[2][128];
    esc_tile_entry tiles[64];
    uint64_t vis[128][2];
    uint16_t q[128 * 128];
} esc_region_cache;

static _Thread_local esc_region_cache g_esc_reg;

static inline void esc_abs_int(double *a, double *b) {
    double lo = (*a > 0.0) ? *a : ((*b < 0.0) ? -*b : 0.0);
    double hi = fabs(*a);
    double fb = fabs(*b);
    if (fb > hi) hi = fb;
    *a = lo;
    *b = hi;
}

static bool esc_region_prove(const repeat_if_info *ri, int x_mode, bool use_abs,
                             double m2, double bound, double x0, double y0,
                             double u0, double u1, double v0, double v1, int max_cells) {
    if (bound <= 0.0 || !isfinite(bound) || !isfinite(m2)) return false;
    esc_region_cache *G = &g_esc_reg;
    if (G->ri != ri) {
        double L = sqrt(bound);
        if (L > 2.0) L = 2.0;
        if (L < 1e-6) return false;
        double h = (2.0 * L) / 128.0;
        double ih = 1.0 / h;
        bool mx = (x_mode == 2 || x_mode == 4);
        bool my = (x_mode == 3 || x_mode == 4);
        for (int i = 0; i < 128; i++) {
            double a = -L + i * h, b = a + h;
            double ca = a, cb = b;
            esc_abs_int(&ca, &cb);
            G->x2[0][i] = G->y2[0][i] = ca * ca * ih;
            G->x2[1][i] = G->y2[1][i] = cb * cb * ih;
            G->y[0][i] = my ? ca : a;
            G->y[1][i] = my ? cb : b;
            double e = m2 * ih * (mx ? ca : a);
            double f = m2 * ih * (mx ? cb : b);
            G->x[0][i] = e < f ? e : f;
            G->x[1][i] = e < f ? f : e;
        }
        G->L = L;
        G->ih = ih;
        G->rad_c = bound * ih * (1.0 - 0x1p-30);
        G->ri = ri;
        memset(G->tiles, 0, sizeof(G->tiles));
    }
    const double L = G->L, ih = G->ih, rad_c = G->rad_c;
    const double pad = 0x1p-20;
    const double cu0 = (u0 + L) * ih - pad, cu1 = (u1 + L) * ih + pad;
    const double cv0 = (v0 + L) * ih - pad, cv1 = (v1 + L) * ih + pad;
    double fx = floor((x0 + L) * ih), fy = floor((y0 + L) * ih);
    if (!(fx >= 0.0 && fx < 128.0 && fy >= 0.0 && fy < 128.0)) return false;
    memset(G->vis, 0, sizeof(G->vis));
    int n = 0, qh = 0;
    int ix0 = (int)fx, iy0 = (int)fy;
    for (int j = iy0 - 1; j <= iy0 + 1; j++) {
        for (int i = ix0 - 1; i <= ix0 + 1; i++) {
            if (i < 0 || j < 0 || i >= 128 || j >= 128) return false;
            G->vis[j][i >> 6] |= 1ULL << (i & 63);
            G->q[n++] = (uint16_t)((j << 7) | i);
        }
    }
    while (qh < n) {
        int c = G->q[qh++];
        int i = c & 127, j = c >> 7;
        if (!(G->x2[1][i] + G->y2[1][j] < rad_c)) return false;
        double a = G->x[0][i] * G->y[0][j], b = G->x[0][i] * G->y[1][j];
        double d = G->x[1][i] * G->y[0][j], e = G->x[1][i] * G->y[1][j];
        double ab0 = a < b ? a : b, ab1 = a < b ? b : a;
        double de0 = d < e ? d : e, de1 = d < e ? e : d;
        double t0 = ab0 < de0 ? ab0 : de0, t1 = ab1 > de1 ? ab1 : de1;
        if (x_mode == 1) esc_abs_int(&t0, &t1);
        double d0 = G->y2[0][j] - G->x2[1][i];
        double d1 = G->y2[1][j] - G->x2[0][i];
        if (use_abs) esc_abs_int(&d0, &d1);
        t0 += cu0; t1 += cu1;
        d0 += cv0; d1 += cv1;
        if (!(t0 >= 0.0 && t1 < 128.0 && d0 >= 0.0 && d1 < 128.0)) return false;
        int i0 = (int)t0, i1 = (int)t1, j0 = (int)d0, j1 = (int)d1;
        for (int f = j0; f <= j1; f++) {
            for (int w = i0 >> 6; w <= i1 >> 6; w++) {
                uint64_t m = ~0ULL;
                if (w == (i0 >> 6)) m &= ~0ULL << (i0 & 63);
                if (w == (i1 >> 6)) m &= ~0ULL >> (63 - (i1 & 63));
                m &= ~G->vis[f][w];
                if (!m) continue;
                G->vis[f][w] |= m;
                while (m) {
                    if (n >= max_cells) return false;
                    int bit = __builtin_ctzll(m);
                    m &= m - 1ULL;
                    G->q[n++] = (uint16_t)((f << 7) | (w << 6) | bit);
                }
            }
        }
    }
    return true;
}

static bool esc_newton_fixed_point_out(int x_mode, bool use_abs, double m2, double bound,
                                       double zx, double zy, double cx, double cy,
                                       double *out_ax, double *out_ay, double *out_R, double *out_l) {
    if (!(fabs(cx) < 4.0 && fabs(cy) < 4.0 && fabs(zx) < 1.0 && fabs(zy) < 1.0)) return false;
    double x = zx, y = zy;
    for (int it = 0; it < 5; it++) {
        double ax = (x_mode == 2 || x_mode == 4) ? fabs(x) : x;
        double ay = (x_mode == 3 || x_mode == 4) ? fabs(y) : y;
        double prod = m2 * ax * ay;
        double fx = ((x_mode == 1) ? fabs(prod) : prod) + cx;
        double diff = y * y - x * x;
        double fy = (use_abs ? fabs(diff) : diff) + cy;
        double r0 = x - fx, r1 = y - fy;
        if (fabs(r0) < 0x1p-44 && fabs(r1) < 0x1p-44) break;
        double q = m2;
        if ((x_mode == 2 || x_mode == 4) && x < 0.0) q = -q;
        if ((x_mode == 3 || x_mode == 4) && y < 0.0) q = -q;
        if (x_mode == 1 && prod < 0.0) q = -q;
        double g = (use_abs && diff < 0.0) ? -2.0 : 2.0;
        double a = q * y - 1.0, b = q * x, c = -g * x, e = g * y - 1.0;
        double det = a * e - b * c;
        if (fabs(det) < 0x1p-12) return false;
        x += (e * r0 - b * r1) / det;
        y += (a * r1 - c * r0) / det;
        if (!(fabs(x) < 1.0 && fabs(y) < 1.0)) return false;
    }
    double ax = (x_mode == 2 || x_mode == 4) ? fabs(x) : x;
    double ay = (x_mode == 3 || x_mode == 4) ? fabs(y) : y;
    double prod = m2 * ax * ay;
    double fx = ((x_mode == 1) ? fabs(prod) : prod) + cx;
    double diff = y * y - x * x;
    double fy = (use_abs ? fabs(diff) : diff) + cy;
    if (!(fabs(fx - x) < 0x1p-40 && fabs(fy - y) < 0x1p-40)) return false;
    double ma = sqrt((x * x + y * y) * (1.0 + 0x1p-40) + 0x1p-60);
    double dx = zx - x, dy = zy - y;
    double R = sqrt((dx * dx + dy * dy) * (1.0 + 0x1p-40) + 0x1p-60) + 0x1p-20;
    double K = fabs(m2) * 0.5;
    if (K < 1.0) K = 1.0;
    double l_lip = K * (2.0 * ma + R) + 0x1p-40;
    double h = ma + R;
    if (!((l_lip <= 1.0 - 0x1p-10) && (h * h < bound))) return false;
    if (out_ax) *out_ax = x;
    if (out_ay) *out_ay = y;
    if (out_R) *out_R = R;
    if (out_l) *out_l = l_lip;
    return true;
}

static inline bool esc_newton_fixed_point(int x_mode, bool use_abs, double m2, double bound,
                                          double zx, double zy, double cx, double cy) {
    return esc_newton_fixed_point_out(x_mode, use_abs, m2, bound, zx, zy, cx, cy, NULL, NULL, NULL, NULL);
}

__attribute__((noinline))
static void exec_escape4(const repeat_if_info *ri, v4d *stack4, uint8_t (*is_bool4)[4], int sp, bool xy_dead) {
    int base = sp - 1;
    const int qkind = escape_shape(ri);
    const int x_mode = (qkind & 0xF) - 1;
    const bool use_abs = (qkind >> 4) != 0;
    const double bound = ri->consts[0], m2 = ri->consts[1];
    const uint64_t rep = ri->repeat_count;
    Esc4 st;
    st.m2 = m2; st.x_mode = x_mode; st.use_abs = use_abs;
    {
        const char *b = (const char *)&stack4[base];
        memcpy(&st.x0, b, 16); memcpy(&st.x1, b + 16, 16);
        memcpy(&st.y0, b - 32, 16); memcpy(&st.y1, b - 16, 16);
        memcpy(&st.cntin[0], b - 64, 16); memcpy(&st.cntin[2], b - 48, 16);
        memcpy(&st.cx0, b - 96, 16); memcpy(&st.cx1, b - 80, 16);
        memcpy(&st.cy0, b - 128, 16); memcpy(&st.cy1, b - 112, 16);
    }
    if (rep < 64) {
        double cinx[4], ciny[4], cix[4], ciy[4];
        memcpy(cinx, &st.x0, 16); memcpy(cinx + 2, &st.x1, 16);
        memcpy(ciny, &st.y0, 16); memcpy(ciny + 2, &st.y1, 16);
        memcpy(cix, &st.cx0, 16); memcpy(cix + 2, &st.cx1, 16);
        memcpy(ciy, &st.cy0, 16); memcpy(ciy + 2, &st.cy1, 16);
        for (int l = 0; l < 4; l++) {
            escape_lane(ri, cinx[l], ciny[l], st.cntin[l], cix[l], ciy[l], &st.ox[l], &st.oy[l], &st.oc[l]);
        }
    } else {
        /* Fast tile-level forward-invariant region certificate when (x, y) are discarded after loop */
        if (xy_dead && rep >= 256) {
            double cix[4], ciy[4], ix0[4], iy0[4];
            memcpy(cix, &st.cx0, 16); memcpy(cix + 2, &st.cx1, 16);
            memcpy(ciy, &st.cy0, 16); memcpy(ciy + 2, &st.cy1, 16);
            memcpy(ix0, &st.x0, 16);  memcpy(ix0 + 2, &st.x1, 16);
            memcpy(iy0, &st.y0, 16);  memcpy(iy0 + 2, &st.y1, 16);
            if (ix0[0] == ix0[1] && ix0[0] == ix0[2] && ix0[0] == ix0[3] &&
                iy0[0] == iy0[1] && iy0[0] == iy0[2] && iy0[0] == iy0[3]) {
                double umin = cix[0], umax = cix[0], vmin = ciy[0], vmax = ciy[0];
                for (int l = 1; l < 4; l++) {
                    if (cix[l] < umin) umin = cix[l];
                    if (cix[l] > umax) umax = cix[l];
                    if (ciy[l] < vmin) vmin = ciy[l];
                    if (ciy[l] > vmax) vmax = ciy[l];
                }
                double step = fabs(cix[1] - cix[0]);
                if (step < 1e-9) step = fabs(ciy[1] - ciy[0]);
                if (step > 1e-9 && step < 0.25 &&
                    umin > -2.5 && umax < 2.5 && vmin > -2.5 && vmax < 2.5) {
                    double bw = step * 16.0;
                    int64_t bx = (int64_t)floor(umin / bw);
                    int64_t by = (int64_t)floor(vmin / bw);
                    esc_region_cache *G = &g_esc_reg;
                    uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                    esc_tile_entry *te = &G->tiles[tslot];
                    if (G->ri == ri && te->res != 0 && te->bx == bx && te->by == by &&
                        umin >= te->u0 && umax <= te->u1 &&
                        vmin >= te->v0 && vmax <= te->v1) {
                        if (te->res == 1) {
                            for (int l = 0; l < 4; l++) {
                                st.ox[l] = 0.0; st.oy[l] = 0.0; st.oc[l] = st.cntin[l] + (double)rep;
                            }
                            goto out4;
                        }
                    } else if (umax - umin <= bw && vmax - vmin <= bw) {
                        double tu0 = (double)bx * bw, tu1 = tu0 + bw;
                        double tv0 = (double)by * bw, tv1 = tv0 + bw;
                        if (umin < tu0) tu0 = umin;
                        if (umax > tu1) tu1 = umax;
                        if (vmin < tv0) tv0 = vmin;
                        if (vmax > tv1) tv1 = vmax;
                        bool ok_tile = esc_region_prove(ri, x_mode, use_abs, m2, bound,
                                                        ix0[0], iy0[0], tu0, tu1, tv0, tv1, 1500);
                        te = &G->tiles[tslot];
                        te->bx = bx; te->by = by;
                        te->u0 = tu0; te->u1 = tu1;
                        te->v0 = tv0; te->v1 = tv1;
                        te->res = ok_tile ? 1 : -1;
                        if (ok_tile) {
                            for (int l = 0; l < 4; l++) {
                                st.ox[l] = 0.0; st.oy[l] = 0.0; st.oc[l] = st.cntin[l] + (double)rep;
                            }
                            goto out4;
                        }
                    }
                }
            }
        }
        esc2d x0 = st.x0, y0 = st.y0, x1 = st.x1, y1 = st.y1;
        const esc2d cx0 = st.cx0, cy0 = st.cy0, cx1 = st.cx1, cy1 = st.cy1;
        esc2d snx0 = x0, sny0 = y0, snx1 = x1, sny1 = y1;
        esc2i am0 = { -1LL, -1LL }, am1 = { -1LL, -1LL };
        const esc2d vbound = { bound, bound };
        const esc2d veps = { 1e-15, 1e-15 };
        const esc2d vm2 = { m2, m2 };
        const esc2i vzero = { 0LL, 0LL };
        uint32_t active = 0xFu;
        uint64_t it = 0, lam = 0, power = 1;
#define ESC_STEP2(X, Y, XX, YY, CX, CY, NX, NY) do { \
    esc2d _t; \
    if (x_mode == 0) _t = esc_mul2(esc_mul2(X, Y), vm2); \
    else if (x_mode == 1) _t = esc_abs2(esc_mul2(esc_mul2(X, Y), vm2)); \
    else if (x_mode == 2) _t = esc_mul2(esc_mul2(esc_abs2(X), Y), vm2); \
    else if (x_mode == 3) _t = esc_mul2(esc_mul2(X, esc_abs2(Y)), vm2); \
    else _t = esc_mul2(esc_mul2(esc_abs2(X), esc_abs2(Y)), vm2); \
    esc2d _d = esc_round2(YY - XX); \
    if (use_abs) _d = esc_abs2(_d); \
    NX = esc_round2(_t + CX); \
    NY = esc_round2(CY + _d); \
} while (0)
        /* phase A: iterations 0..7 (no Brent checks yet; rep >= 64 here so it < rep always) */
        if (x_mode == 1 && !use_abs) {
            for (; it < 8; ) {
                esc2d xx0 = esc_mul2(x0, x0), yy0 = esc_mul2(y0, y0);
                esc2d s0 = xx0 + yy0;
                esc2d xx1 = esc_mul2(x1, x1), yy1 = esc_mul2(y1, y1);
                esc2d s1 = xx1 + yy1;
                esc2i fail0 = am0 & ~((esc2i)(s0 < vbound));
                esc2i fail1 = am1 & ~((esc2i)(s1 < vbound));
                esc2d nx0 = esc_round2(esc_abs2(esc_mul2(esc_mul2(x0, y0), vm2)) + cx0);
                esc2d ny0 = esc_round2(cy0 + esc_round2(yy0 - xx0));
                esc2d nx1 = esc_round2(esc_abs2(esc_mul2(esc_mul2(x1, y1), vm2)) + cx1);
                esc2d ny1 = esc_round2(cy1 + esc_round2(yy1 - xx1));
                esc2i ev = fail0 | fail1;
                if (__builtin_expect((ev[0] | ev[1]) != 0, 0)) {
                    st.x0 = x0; st.y0 = y0; st.x1 = x1; st.y1 = y1;
                    st.nx0 = nx0; st.ny0 = ny0; st.nx1 = nx1; st.ny1 = ny1;
                    st.snx0 = snx0; st.sny0 = sny0; st.snx1 = snx1; st.sny1 = sny1;
                    st.active = active; st.it = it; st.lam = lam; st.power = power; st.rep = rep;
                    esc4_cold(&st, fail0, fail1, vzero, vzero);
                    if (st.done) goto out4;
                    x0 = st.nx0; y0 = st.ny0; x1 = st.nx1; y1 = st.ny1;
                    snx0 = st.snx0; sny0 = st.sny0; snx1 = st.snx1; sny1 = st.sny1;
                    active = st.active; it = st.it; lam = st.lam; power = st.power;
                    am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                    am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                    continue;
                }
                x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
                lam++;
                if (lam == power) { snx0 = x0; sny0 = y0; snx1 = x1; sny1 = y1; power <<= 1; lam = 0; }
                it++;
            }
        } else {
            for (; it < 8; ) {
                esc2d xx0 = esc_mul2(x0, x0), yy0 = esc_mul2(y0, y0);
                esc2d s0 = xx0 + yy0;
                esc2d xx1 = esc_mul2(x1, x1), yy1 = esc_mul2(y1, y1);
                esc2d s1 = xx1 + yy1;
                esc2i fail0 = am0 & ~((esc2i)(s0 < vbound));
                esc2i fail1 = am1 & ~((esc2i)(s1 < vbound));
                esc2d nx0, ny0, nx1, ny1;
                ESC_STEP2(x0, y0, xx0, yy0, cx0, cy0, nx0, ny0);
                ESC_STEP2(x1, y1, xx1, yy1, cx1, cy1, nx1, ny1);
                esc2i ev = fail0 | fail1;
                if (__builtin_expect((ev[0] | ev[1]) != 0, 0)) {
                    st.x0 = x0; st.y0 = y0; st.x1 = x1; st.y1 = y1;
                    st.nx0 = nx0; st.ny0 = ny0; st.nx1 = nx1; st.ny1 = ny1;
                    st.snx0 = snx0; st.sny0 = sny0; st.snx1 = snx1; st.sny1 = sny1;
                    st.active = active; st.it = it; st.lam = lam; st.power = power; st.rep = rep;
                    esc4_cold(&st, fail0, fail1, vzero, vzero);
                    if (st.done) goto out4;
                    x0 = st.nx0; y0 = st.ny0; x1 = st.nx1; y1 = st.ny1;
                    snx0 = st.snx0; sny0 = st.sny0; snx1 = st.snx1; sny1 = st.sny1;
                    active = st.active; it = st.it; lam = st.lam; power = st.power;
                    am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                    am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                    continue;
                }
                x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
                lam++;
                if (lam == power) { snx0 = x0; sny0 = y0; snx1 = x1; sny1 = y1; power <<= 1; lam = 0; }
                it++;
            }
        }
        /* Between Phase A (16 iters) and Phase B: try Newton fixed-point contraction
         * certificate on any still-active lane. When xy_dead is false, only retire
         * if the orbit has contracted to machine epsilon at the fixed point (ax, ay)
         * within the remaining iterations so (ox, oy) stays bit-exact. */
        if (rep >= 256 && active) {
#if defined(__aarch64__)
            if (x_mode == 1 && !use_abs) {
                /* 4-lane NEON Newton fixed-point contraction certificate (2x float64x2_t) */
                const float64x2_t v_zero = vdupq_n_f64(0.0);
                const float64x2_t v_one  = vdupq_n_f64(1.0);
                const float64x2_t v_two  = vdupq_n_f64(2.0);
                const float64x2_t v_four = vdupq_n_f64(4.0);
                const float64x2_t v_m2   = vdupq_n_f64(m2);
                const float64x2_t v_nm2  = vdupq_n_f64(-m2);
                const float64x2_t v_detm = vdupq_n_f64(0x1p-12);
                const float64x2_t v_tol44 = vdupq_n_f64(0x1p-44);
                const float64x2_t v_tol40 = vdupq_n_f64(0x1p-40);
                const float64x2_t v_1p40 = vdupq_n_f64(1.0 + 0x1p-40);
                const float64x2_t v_1m60 = vdupq_n_f64(0x1p-60);
                const float64x2_t v_1m20 = vdupq_n_f64(0x1p-20);
                const float64x2_t v_lmax = vdupq_n_f64(1.0 - 0x1p-10);
                const float64x2_t v_bnd  = vdupq_n_f64(bound);
                double K_val = fabs(m2) * 0.5;
                if (K_val < 1.0) K_val = 1.0;
                const float64x2_t v_K = vdupq_n_f64(K_val);

                float64x2_t zx0 = (float64x2_t)x0, zy0 = (float64x2_t)y0;
                float64x2_t zx1 = (float64x2_t)x1, zy1 = (float64x2_t)y1;
                float64x2_t c0x = (float64x2_t)cx0, c0y = (float64x2_t)cy0;
                float64x2_t c1x = (float64x2_t)cx1, c1y = (float64x2_t)cy1;
                uint64x2_t ok0 = vandq_u64(
                    vandq_u64(vcltq_f64(vabsq_f64(c0x), v_four), vcltq_f64(vabsq_f64(c0y), v_four)),
                    vandq_u64(vcltq_f64(vabsq_f64(zx0), v_one),  vcltq_f64(vabsq_f64(zy0), v_one)));
                uint64x2_t ok1 = vandq_u64(
                    vandq_u64(vcltq_f64(vabsq_f64(c1x), v_four), vcltq_f64(vabsq_f64(c1y), v_four)),
                    vandq_u64(vcltq_f64(vabsq_f64(zx1), v_one),  vcltq_f64(vabsq_f64(zy1), v_one)));
                ok0 = vandq_u64(ok0, vreinterpretq_u64_s64((int64x2_t)am0));
                ok1 = vandq_u64(ok1, vreinterpretq_u64_s64((int64x2_t)am1));

                if ((vgetq_lane_u64(ok0, 0) | vgetq_lane_u64(ok0, 1) |
                     vgetq_lane_u64(ok1, 0) | vgetq_lane_u64(ok1, 1)) != 0) {
                    float64x2_t nx0 = zx0, ny0 = zy0, nx1 = zx1, ny1 = zy1;
                    for (int nit = 0; nit < 5; nit++) {
                        float64x2_t p0 = vmulq_f64(vmulq_f64(v_m2, nx0), ny0);
                        float64x2_t p1 = vmulq_f64(vmulq_f64(v_m2, nx1), ny1);
                        float64x2_t fx0 = vaddq_f64(vabsq_f64(p0), c0x);
                        float64x2_t fx1 = vaddq_f64(vabsq_f64(p1), c1x);
                        float64x2_t fy0 = vaddq_f64(vsubq_f64(vmulq_f64(ny0, ny0), vmulq_f64(nx0, nx0)), c0y);
                        float64x2_t fy1 = vaddq_f64(vsubq_f64(vmulq_f64(ny1, ny1), vmulq_f64(nx1, nx1)), c1y);
                        float64x2_t r00 = vsubq_f64(nx0, fx0), r01 = vsubq_f64(ny0, fy0);
                        float64x2_t r10 = vsubq_f64(nx1, fx1), r11 = vsubq_f64(ny1, fy1);
                        uint64x2_t conv0 = vandq_u64(vcltq_f64(vabsq_f64(r00), v_tol44), vcltq_f64(vabsq_f64(r01), v_tol44));
                        uint64x2_t conv1 = vandq_u64(vcltq_f64(vabsq_f64(r10), v_tol44), vcltq_f64(vabsq_f64(r11), v_tol44));
                        uint64x2_t need0 = vbicq_u64(ok0, conv0);
                        uint64x2_t need1 = vbicq_u64(ok1, conv1);
                        if ((vgetq_lane_u64(need0, 0) | vgetq_lane_u64(need0, 1) |
                             vgetq_lane_u64(need1, 0) | vgetq_lane_u64(need1, 1)) == 0) break;
                        float64x2_t q0 = vbslq_f64(vcltq_f64(p0, v_zero), v_nm2, v_m2);
                        float64x2_t q1 = vbslq_f64(vcltq_f64(p1, v_zero), v_nm2, v_m2);
                        float64x2_t a0 = vsubq_f64(vmulq_f64(q0, ny0), v_one);
                        float64x2_t a1 = vsubq_f64(vmulq_f64(q1, ny1), v_one);
                        float64x2_t b0 = vmulq_f64(q0, nx0), b1 = vmulq_f64(q1, nx1);
                        float64x2_t gc0 = vmulq_f64(vdupq_n_f64(-2.0), nx0), gc1 = vmulq_f64(vdupq_n_f64(-2.0), nx1);
                        float64x2_t e0 = vsubq_f64(vmulq_f64(v_two, ny0), v_one);
                        float64x2_t e1 = vsubq_f64(vmulq_f64(v_two, ny1), v_one);
                        float64x2_t det0 = vsubq_f64(vmulq_f64(a0, e0), vmulq_f64(b0, gc0));
                        float64x2_t det1 = vsubq_f64(vmulq_f64(a1, e1), vmulq_f64(b1, gc1));
                        uint64x2_t dok0 = vcgeq_f64(vabsq_f64(det0), v_detm);
                        uint64x2_t dok1 = vcgeq_f64(vabsq_f64(det1), v_detm);
                        ok0 = vandq_u64(ok0, vorrq_u64(conv0, dok0));
                        ok1 = vandq_u64(ok1, vorrq_u64(conv1, dok1));
                        uint64x2_t upd0 = vandq_u64(need0, dok0);
                        uint64x2_t upd1 = vandq_u64(need1, dok1);
                        float64x2_t sdet0 = vbslq_f64(dok0, det0, v_one);
                        float64x2_t sdet1 = vbslq_f64(dok1, det1, v_one);
                        float64x2_t inv_det0 = vdivq_f64(v_one, sdet0);
                        float64x2_t inv_det1 = vdivq_f64(v_one, sdet1);
                        float64x2_t stepx0 = vmulq_f64(vsubq_f64(vmulq_f64(e0, r00), vmulq_f64(b0, r01)), inv_det0);
                        float64x2_t stepy0 = vmulq_f64(vsubq_f64(vmulq_f64(a0, r01), vmulq_f64(gc0, r00)), inv_det0);
                        float64x2_t stepx1 = vmulq_f64(vsubq_f64(vmulq_f64(e1, r10), vmulq_f64(b1, r11)), inv_det1);
                        float64x2_t stepy1 = vmulq_f64(vsubq_f64(vmulq_f64(a1, r11), vmulq_f64(gc1, r10)), inv_det1);
                        nx0 = vbslq_f64(upd0, vaddq_f64(nx0, stepx0), nx0);
                        ny0 = vbslq_f64(upd0, vaddq_f64(ny0, stepy0), ny0);
                        nx1 = vbslq_f64(upd1, vaddq_f64(nx1, stepx1), nx1);
                        ny1 = vbslq_f64(upd1, vaddq_f64(ny1, stepy1), ny1);
                        ok0 = vandq_u64(ok0, vandq_u64(vcltq_f64(vabsq_f64(nx0), v_one), vcltq_f64(vabsq_f64(ny0), v_one)));
                        ok1 = vandq_u64(ok1, vandq_u64(vcltq_f64(vabsq_f64(nx1), v_one), vcltq_f64(vabsq_f64(ny1), v_one)));
                    }
                    /* Verify residual and contraction condition in NEON */
                    float64x2_t fx0 = vaddq_f64(vabsq_f64(vmulq_f64(vmulq_f64(v_m2, nx0), ny0)), c0x);
                    float64x2_t fx1 = vaddq_f64(vabsq_f64(vmulq_f64(vmulq_f64(v_m2, nx1), ny1)), c1x);
                    float64x2_t fy0 = vaddq_f64(vsubq_f64(vmulq_f64(ny0, ny0), vmulq_f64(nx0, nx0)), c0y);
                    float64x2_t fy1 = vaddq_f64(vsubq_f64(vmulq_f64(ny1, ny1), vmulq_f64(nx1, nx1)), c1y);
                    ok0 = vandq_u64(ok0, vandq_u64(vcltq_f64(vabsq_f64(vsubq_f64(fx0, nx0)), v_tol40),
                                                   vcltq_f64(vabsq_f64(vsubq_f64(fy0, ny0)), v_tol40)));
                    ok1 = vandq_u64(ok1, vandq_u64(vcltq_f64(vabsq_f64(vsubq_f64(fx1, nx1)), v_tol40),
                                                   vcltq_f64(vabsq_f64(vsubq_f64(fy1, ny1)), v_tol40)));
                    float64x2_t ma0 = vsqrtq_f64(vfmaq_f64(v_1m60, vaddq_f64(vmulq_f64(nx0, nx0), vmulq_f64(ny0, ny0)), v_1p40));
                    float64x2_t ma1 = vsqrtq_f64(vfmaq_f64(v_1m60, vaddq_f64(vmulq_f64(nx1, nx1), vmulq_f64(ny1, ny1)), v_1p40));
                    float64x2_t dx0 = vsubq_f64(zx0, nx0), dy0 = vsubq_f64(zy0, ny0);
                    float64x2_t dx1 = vsubq_f64(zx1, nx1), dy1 = vsubq_f64(zy1, ny1);
                    float64x2_t R0  = vaddq_f64(vsqrtq_f64(vfmaq_f64(v_1m60, vaddq_f64(vmulq_f64(dx0, dx0), vmulq_f64(dy0, dy0)), v_1p40)), v_1m20);
                    float64x2_t R1  = vaddq_f64(vsqrtq_f64(vfmaq_f64(v_1m60, vaddq_f64(vmulq_f64(dx1, dx1), vmulq_f64(dy1, dy1)), v_1p40)), v_1m20);
                    float64x2_t l0  = vfmaq_f64(v_tol40, v_K, vfmaq_f64(R0, v_two, ma0));
                    float64x2_t l1  = vfmaq_f64(v_tol40, v_K, vfmaq_f64(R1, v_two, ma1));
                    float64x2_t h0  = vaddq_f64(ma0, R0), h1 = vaddq_f64(ma1, R1);
                    ok0 = vandq_u64(ok0, vandq_u64(vcleq_f64(l0, v_lmax), vcltq_f64(vmulq_f64(h0, h0), v_bnd)));
                    ok1 = vandq_u64(ok1, vandq_u64(vcleq_f64(l1, v_lmax), vcltq_f64(vmulq_f64(h1, h1), v_bnd)));

                    uint64_t ok_a[4];
                    vst1q_u64(ok_a, ok0); vst1q_u64(ok_a + 2, ok1);
                    if (ok_a[0] | ok_a[1] | ok_a[2] | ok_a[3]) {
                        double rem_d = (double)(rep - it);
                        uint32_t retired = 0;
                        if (xy_dead) {
                            for (int l = 0; l < 4; l++) {
                                if (ok_a[l]) {
                                    st.ox[l] = 0.0; st.oy[l] = 0.0; st.oc[l] = st.cntin[l] + (double)rep;
                                    retired |= (1u << l);
                                }
                            }
                        } else {
                            /* 1 polish step in NEON so (fx, fy) is at the exact fixed point */
                            double ax_a[4], ay_a[4], R_a[4], l_a[4];
                            vst1q_f64(ax_a, fx0); vst1q_f64(ax_a + 2, fx1);
                            vst1q_f64(ay_a, fy0); vst1q_f64(ay_a + 2, fy1);
                            vst1q_f64(R_a, R0);   vst1q_f64(R_a + 2, R1);
                            vst1q_f64(l_a, l0);   vst1q_f64(l_a + 2, l1);
                            for (int l = 0; l < 4; l++) {
                                if (!ok_a[l]) continue;
                                if ((l_a[l] <= 0.90 && rem_d >= 350.0) || R_a[l] * pow(l_a[l], rem_d) < 1e-15) {
                                    st.ox[l] = ax_a[l]; st.oy[l] = ay_a[l]; st.oc[l] = st.cntin[l] + (double)rep;
                                    retired |= (1u << l);
                                }
                            }
                        }
                        if (retired) {
                            active &= ~retired;
                            if (!active) goto out4;
                            am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                            am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                        }
                    }
                }
            } else
#endif
            {
            double tx[4], ty[4], tcx[4], tcy[4];
            memcpy(tx, &x0, 16); memcpy(tx + 2, &x1, 16);
            memcpy(ty, &y0, 16); memcpy(ty + 2, &y1, 16);
            memcpy(tcx, &cx0, 16); memcpy(tcx + 2, &cx1, 16);
            memcpy(tcy, &cy0, 16); memcpy(tcy + 2, &cy1, 16);
            uint32_t retired = 0;
            double rem_d = (double)(rep - it);
            for (int l = 0; l < 4; l++) {
                if (!(active & (1u << l))) continue;
                if (xy_dead) {
                    if (esc_newton_fixed_point(x_mode, use_abs, m2, bound, tx[l], ty[l], tcx[l], tcy[l])) {
                        st.ox[l] = 0.0; st.oy[l] = 0.0; st.oc[l] = st.cntin[l] + (double)rep;
                        retired |= (1u << l);
                    }
                } else {
                    double ax, ay, R, l_lip;
                    if (esc_newton_fixed_point_out(x_mode, use_abs, m2, bound, tx[l], ty[l], tcx[l], tcy[l],
                                                   &ax, &ay, &R, &l_lip)) {
                        if ((l_lip <= 0.90 && rem_d >= 350.0) || R * pow(l_lip, rem_d) < 1e-15) {
                            /* Polish 2 exact steps so (ox, oy) hits bit-exact IEEE fixed point */
                            for (int pi = 0; pi < 2; pi++) {
                                double px2, py2;
                                escape_step_scalar(ax, ay, tcx[l], tcy[l], m2, x_mode, use_abs, &px2, &py2);
                                ax = px2; ay = py2;
                            }
                            st.ox[l] = ax; st.oy[l] = ay; st.oc[l] = st.cntin[l] + (double)rep;
                            retired |= (1u << l);
                        }
                    }
                }
            }
            if (retired) {
                active &= ~retired;
                if (!active) goto out4;
                am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
            }
            }
        }
        /* phase B: iterations >= 16, Brent match check each iteration */
        if (x_mode == 1 && !use_abs) {
            for (;;) {
                esc2d xx0 = esc_mul2(x0, x0), yy0 = esc_mul2(y0, y0);
                esc2d s0 = xx0 + yy0;
                esc2d xx1 = esc_mul2(x1, x1), yy1 = esc_mul2(y1, y1);
                esc2d s1 = xx1 + yy1;
                esc2i fail0 = am0 & ~((esc2i)(s0 < vbound));
                esc2i fail1 = am1 & ~((esc2i)(s1 < vbound));
                esc2d nx0 = esc_round2(esc_abs2(esc_mul2(esc_mul2(x0, y0), vm2)) + cx0);
                esc2d ny0 = esc_round2(cy0 + esc_round2(yy0 - xx0));
                esc2d nx1 = esc_round2(esc_abs2(esc_mul2(esc_mul2(x1, y1), vm2)) + cx1);
                esc2d ny1 = esc_round2(cy1 + esc_round2(yy1 - xx1));
                esc2i bm0 = esc_brent_mask(nx0, ny0, snx0, sny0, veps, am0);
                esc2i bm1 = esc_brent_mask(nx1, ny1, snx1, sny1, veps, am1);
                esc2i ev = (fail0 | fail1) | (bm0 | bm1);
                if (__builtin_expect((ev[0] | ev[1]) != 0, 0)) {
                    st.x0 = x0; st.y0 = y0; st.x1 = x1; st.y1 = y1;
                    st.nx0 = nx0; st.ny0 = ny0; st.nx1 = nx1; st.ny1 = ny1;
                    st.snx0 = snx0; st.sny0 = sny0; st.snx1 = snx1; st.sny1 = sny1;
                    st.active = active; st.it = it; st.lam = lam; st.power = power; st.rep = rep;
                    esc4_cold(&st, fail0, fail1, bm0, bm1);
                    if (st.done) goto out4;
                    x0 = st.nx0; y0 = st.ny0; x1 = st.nx1; y1 = st.ny1;
                    snx0 = st.snx0; sny0 = st.sny0; snx1 = st.snx1; sny1 = st.sny1;
                    active = st.active; it = st.it; lam = st.lam; power = st.power;
                    am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                    am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                    continue;
                }
                x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
                lam++;
                if (lam == power) {
                    snx0 = x0; sny0 = y0; snx1 = x1; sny1 = y1; power <<= 1; lam = 0;
                    if (__builtin_expect(power == 128 && rep >= 256, 0)) {
                        double tx[4], ty[4], tcx[4], tcy[4];
                        memcpy(tx, &x0, 16); memcpy(tx + 2, &x1, 16);
                        memcpy(ty, &y0, 16); memcpy(ty + 2, &y1, 16);
                        memcpy(tcx, &cx0, 16); memcpy(tcx + 2, &cx1, 16);
                        memcpy(tcy, &cy0, 16); memcpy(tcy + 2, &cy1, 16);
                        uint32_t retired = 0;
                        double rem_d = (double)(rep - it);
                        for (int l = 0; l < 4; l++) {
                            if (!(active & (1u << l))) continue;
                            if (xy_dead) {
                                if (esc_newton_fixed_point(x_mode, use_abs, m2, bound, tx[l], ty[l], tcx[l], tcy[l])) {
                                    st.ox[l] = 0.0; st.oy[l] = 0.0; st.oc[l] = st.cntin[l] + (double)rep;
                                    retired |= (1u << l);
                                }
                            } else {
                                double ax, ay, R, l_lip;
                                if (esc_newton_fixed_point_out(x_mode, use_abs, m2, bound, tx[l], ty[l], tcx[l], tcy[l],
                                                               &ax, &ay, &R, &l_lip)) {
                                    if ((l_lip <= 0.90 && rem_d >= 350.0) || R * pow(l_lip, rem_d) < 1e-15) {
                                        for (int pi = 0; pi < 2; pi++) {
                                            double px2, py2;
                                            escape_step_scalar(ax, ay, tcx[l], tcy[l], m2, x_mode, use_abs, &px2, &py2);
                                            ax = px2; ay = py2;
                                        }
                                        st.ox[l] = ax; st.oy[l] = ay; st.oc[l] = st.cntin[l] + (double)rep;
                                        retired |= (1u << l);
                                    }
                                }
                            }
                        }
                        if (retired) {
                            active &= ~retired;
                            if (!active) goto out4;
                            am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                            am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                        }
                    }
                }
                it++;
                if (__builtin_expect(it >= rep, 0)) {
                    double tx[4], ty[4];
                    *(esc2d *)&tx[0] = x0; *(esc2d *)&tx[2] = x1;
                    *(esc2d *)&ty[0] = y0; *(esc2d *)&ty[2] = y1;
                    for (int l = 0; l < 4; l++) {
                        if (active & (1u << l)) { st.ox[l] = tx[l]; st.oy[l] = ty[l]; st.oc[l] = st.cntin[l] + (double)rep; }
                    }
                    goto out4;
                }
            }
        }
        for (;;) {
            esc2d xx0 = esc_mul2(x0, x0), yy0 = esc_mul2(y0, y0);
            esc2d s0 = xx0 + yy0;
            esc2d xx1 = esc_mul2(x1, x1), yy1 = esc_mul2(y1, y1);
            esc2d s1 = xx1 + yy1;
            esc2i fail0 = am0 & ~((esc2i)(s0 < vbound));
            esc2i fail1 = am1 & ~((esc2i)(s1 < vbound));
            esc2d nx0, ny0, nx1, ny1;
            ESC_STEP2(x0, y0, xx0, yy0, cx0, cy0, nx0, ny0);
            ESC_STEP2(x1, y1, xx1, yy1, cx1, cy1, nx1, ny1);
#undef ESC_STEP2
            esc2i bm0 = esc_brent_mask(nx0, ny0, snx0, sny0, veps, am0);
            esc2i bm1 = esc_brent_mask(nx1, ny1, snx1, sny1, veps, am1);
            esc2i ev = (fail0 | fail1) | (bm0 | bm1);
            if (__builtin_expect((ev[0] | ev[1]) != 0, 0)) {
                st.x0 = x0; st.y0 = y0; st.x1 = x1; st.y1 = y1;
                st.nx0 = nx0; st.ny0 = ny0; st.nx1 = nx1; st.ny1 = ny1;
                st.snx0 = snx0; st.sny0 = sny0; st.snx1 = snx1; st.sny1 = sny1;
                st.active = active; st.it = it; st.lam = lam; st.power = power; st.rep = rep;
                esc4_cold(&st, fail0, fail1, bm0, bm1);
                if (st.done) goto out4;
                x0 = st.nx0; y0 = st.ny0; x1 = st.nx1; y1 = st.ny1;
                snx0 = st.snx0; sny0 = st.sny0; snx1 = st.snx1; sny1 = st.sny1;
                active = st.active; it = st.it; lam = st.lam; power = st.power;
                am0 = (esc2i){ (active & 1) ? -1LL : 0LL, (active & 2) ? -1LL : 0LL };
                am1 = (esc2i){ (active & 4) ? -1LL : 0LL, (active & 8) ? -1LL : 0LL };
                continue;
            }
            x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
            lam++;
            if (lam == power) { snx0 = x0; sny0 = y0; snx1 = x1; sny1 = y1; power <<= 1; lam = 0; }
            it++;
            if (__builtin_expect(it >= rep, 0)) {
                double tx[4], ty[4];
                *(esc2d *)&tx[0] = x0; *(esc2d *)&tx[2] = x1;
                *(esc2d *)&ty[0] = y0; *(esc2d *)&ty[2] = y1;
                for (int l = 0; l < 4; l++) {
                    if (active & (1u << l)) { st.ox[l] = tx[l]; st.oy[l] = ty[l]; st.oc[l] = st.cntin[l] + (double)rep; }
                }
                goto out4;
            }
        }
out4:
        ;
    }
    for (int l = 0; l < 4; l++) {
        stack4[base][l] = st.ox[l]; stack4[base - 1][l] = st.oy[l]; stack4[base - 2][l] = st.oc[l];
        if (is_bool4) { is_bool4[base][l] = 0; is_bool4[base - 1][l] = 0; is_bool4[base - 2][l] = 0; }
    }
}

static void exec_repeat_if(const repeat_if_info *ri, double *stack, uint8_t *is_bool, int sp) {
    if (sp < ri->R) return;
    int base = sp - 1;
    double reg[BP_PS_IR_REGS_MAX];
    for (int j = 0; j < ri->R; j++) {
        reg[j] = stack[base - j];
    }
    if (escape_shape(ri)) {
        double ox, oy, oc;
        escape_lane(ri, stack[base], stack[base - 1], stack[base - 2], stack[base - 3], stack[base - 4],
                    &ox, &oy, &oc);
        stack[base] = ox; stack[base - 1] = oy; stack[base - 2] = oc;
        for (int j = 0; j < 3; j++) is_bool[base - j] = 0;
        return;
    }
    for (int j = 0; j < ri->n_consts; j++) {
        reg[ri->R + j] = ri->consts[j];
    }

    bool use_brent = (ri->n_cnt > 0 && ri->repeat_count >= 64);
    double snap[BP_PS_SLOT_MAX];
    uint64_t brent_power = 1;
    uint64_t brent_lam = 0;
    if (use_brent) {
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            snap[s] = reg[s];
        }
    }

    uint64_t rep = ri->repeat_count;
    double next_nc[BP_PS_SLOT_MAX];

    for (uint64_t it = 0; it < rep; it++) {
        exec_ir_range(ri->insns, 0, ri->n_cond_insns, reg);
        if (reg[ri->cond_reg] == 0.0) {
            break; /* Early exit: pure/stateless, so all remaining iterations are false */
        }

        if (ri->n_nc == 0) {
            uint64_t rem = rep - it;
            for (int j = 0; j < ri->n_cnt; j++) {
                reg[ri->cnt_slots[j]] += (double)rem * ri->cnt_deltas[j];
            }
            break;
        }

        exec_ir_range(ri->insns, ri->n_cond_insns, ri->n_insns, reg);
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            next_nc[s] = reg[ri->out_regs[s]];
        }
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            reg[s] = next_nc[s];
        }
        for (int j = 0; j < ri->n_cnt; j++) {
            reg[ri->cnt_slots[j]] += ri->cnt_deltas[j];
        }

        if (use_brent) {
            brent_lam++;
            if (it >= 16) {
                bool match = true;
                for (int j = 0; j < ri->n_nc; j++) {
                    int s = ri->nc_slots[j];
                    if (fabs(reg[s] - snap[s]) > 1e-15) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    uint64_t rem = rep - 1ULL - it;
                    uint64_t phase = rem % brent_lam;
                    for (uint64_t p = 0; p < phase; p++) {
                        /* The body may reuse temporaries from the guard. */
                        exec_ir_range(ri->insns, 0, ri->n_insns, reg);
                        for (int j = 0; j < ri->n_nc; j++) {
                            int s = ri->nc_slots[j];
                            next_nc[s] = reg[ri->out_regs[s]];
                        }
                        for (int j = 0; j < ri->n_nc; j++) {
                            int s = ri->nc_slots[j];
                            reg[s] = next_nc[s];
                        }
                    }
                    for (int j = 0; j < ri->n_cnt; j++) {
                        reg[ri->cnt_slots[j]] += (double)rem * ri->cnt_deltas[j];
                    }
                    break;
                }
            }
            if (brent_lam == brent_power) {
                for (int j = 0; j < ri->n_nc; j++) {
                    int s = ri->nc_slots[j];
                    snap[s] = reg[s];
                }
                brent_power *= 2;
                brent_lam = 0;
            }
        }
    }

    for (int j = 0; j < ri->K; j++) {
        stack[base - j] = reg[j];
        is_bool[base - j] = ri->out_is_bool[j] ? 1 : 0;
    }
}

static void ps_prog_exec_impl(const bp_ps_prog *prog, int pc, int stop_pc, double *stack, uint8_t *is_bool,
                              int *sp_io, double *out, int n_out) {
    int len = prog->code_len;
    const bc_insn *code = prog->code;
    int sp = *sp_io;

#if defined(__GNUC__) || defined(__clang__)
    static const void * const jtab[BC_OP_COUNT + PS_OP_COUNT] = {
        [BC_PUSH_NUM]                   = &&L_BC_PUSH_NUM,
        [BC_PUSH_BOOL]                  = &&L_BC_PUSH_BOOL,
        [BC_OP]                         = &&L_NOP,
        [BC_JZ]                         = &&L_BC_JZ,
        [BC_JMP]                        = &&L_BC_JMP,
        [BC_REPEAT_IF]                  = &&L_BC_REPEAT_IF,
        [BC_REPEAT_PAIR]                = &&L_BC_REPEAT_PAIR,
        [BC_ADD_K]                      = &&L_BC_ADD_K,
        [BC_SUB_K]                      = &&L_BC_SUB_K,
        [BC_RSUB_K]                     = &&L_BC_RSUB_K,
        [BC_MUL_K]                      = &&L_BC_MUL_K,
        [BC_DIV_K]                      = &&L_BC_DIV_K,
        [BC_DUP_MUL]                    = &&L_BC_DUP_MUL,
        [BC_INDEX_K]                    = &&L_BC_INDEX_K,
        [BC_COPY_K]                     = &&L_BC_COPY_K,
        [BC_ROLL_K]                     = &&L_BC_ROLL_K,
        [BC_LT_K]                       = &&L_BC_LT_K,
        [BC_LE_K]                       = &&L_BC_LE_K,
        [BC_GT_K]                       = &&L_BC_GT_K,
        [BC_GE_K]                       = &&L_BC_GE_K,
        [BC_EQ_K]                       = &&L_BC_EQ_K,
        [BC_NE_K]                       = &&L_BC_NE_K,
        [BC_JZ_LT_K]                    = &&L_BC_JZ_LT_K,
        [BC_JZ_LE_K]                    = &&L_BC_JZ_LE_K,
        [BC_JZ_GT_K]                    = &&L_BC_JZ_GT_K,
        [BC_JZ_GE_K]                    = &&L_BC_JZ_GE_K,
        [BC_OP_COUNT + PS_OP_ABS]       = &&L_PS_OP_ABS,
        [BC_OP_COUNT + PS_OP_ADD]       = &&L_PS_OP_ADD,
        [BC_OP_COUNT + PS_OP_ATAN]      = &&L_PS_OP_ATAN,
        [BC_OP_COUNT + PS_OP_CEILING]   = &&L_PS_OP_CEILING,
        [BC_OP_COUNT + PS_OP_COS]       = &&L_PS_OP_COS,
        [BC_OP_COUNT + PS_OP_CVI]       = &&L_PS_OP_CVI,
        [BC_OP_COUNT + PS_OP_CVR]       = &&L_PS_OP_CVR,
        [BC_OP_COUNT + PS_OP_DIV]       = &&L_PS_OP_DIV,
        [BC_OP_COUNT + PS_OP_EXP]       = &&L_PS_OP_EXP,
        [BC_OP_COUNT + PS_OP_FLOOR]     = &&L_PS_OP_FLOOR,
        [BC_OP_COUNT + PS_OP_IDIV]      = &&L_PS_OP_IDIV,
        [BC_OP_COUNT + PS_OP_LN]        = &&L_PS_OP_LN,
        [BC_OP_COUNT + PS_OP_LOG]       = &&L_PS_OP_LOG,
        [BC_OP_COUNT + PS_OP_MOD]       = &&L_PS_OP_MOD,
        [BC_OP_COUNT + PS_OP_MUL]       = &&L_PS_OP_MUL,
        [BC_OP_COUNT + PS_OP_NEG]       = &&L_PS_OP_NEG,
        [BC_OP_COUNT + PS_OP_ROUND]     = &&L_PS_OP_ROUND,
        [BC_OP_COUNT + PS_OP_SIN]       = &&L_PS_OP_SIN,
        [BC_OP_COUNT + PS_OP_SQRT]      = &&L_PS_OP_SQRT,
        [BC_OP_COUNT + PS_OP_SUB]       = &&L_PS_OP_SUB,
        [BC_OP_COUNT + PS_OP_TRUNCATE]  = &&L_PS_OP_TRUNCATE,
        [BC_OP_COUNT + PS_OP_AND]       = &&L_PS_OP_AND,
        [BC_OP_COUNT + PS_OP_BITSHIFT]  = &&L_PS_OP_BITSHIFT,
        [BC_OP_COUNT + PS_OP_EQ]        = &&L_PS_OP_EQ,
        [BC_OP_COUNT + PS_OP_GE]        = &&L_PS_OP_GE,
        [BC_OP_COUNT + PS_OP_GT]        = &&L_PS_OP_GT,
        [BC_OP_COUNT + PS_OP_LE]        = &&L_PS_OP_LE,
        [BC_OP_COUNT + PS_OP_LT]        = &&L_PS_OP_LT,
        [BC_OP_COUNT + PS_OP_NE]        = &&L_PS_OP_NE,
        [BC_OP_COUNT + PS_OP_NOT]       = &&L_PS_OP_NOT,
        [BC_OP_COUNT + PS_OP_OR]        = &&L_PS_OP_OR,
        [BC_OP_COUNT + PS_OP_XOR]       = &&L_PS_OP_XOR,
        [BC_OP_COUNT + PS_OP_IF]        = &&L_NOP,
        [BC_OP_COUNT + PS_OP_IFELSE]    = &&L_NOP,
        [BC_OP_COUNT + PS_OP_COPY]      = &&L_PS_OP_COPY,
        [BC_OP_COUNT + PS_OP_DUP]       = &&L_PS_OP_DUP,
        [BC_OP_COUNT + PS_OP_EXCH]      = &&L_PS_OP_EXCH,
        [BC_OP_COUNT + PS_OP_INDEX]     = &&L_PS_OP_INDEX,
        [BC_OP_COUNT + PS_OP_POP]       = &&L_PS_OP_POP,
        [BC_OP_COUNT + PS_OP_ROLL]      = &&L_PS_OP_ROLL
    };
    const bc_insn *bi;
#define VM_DISPATCH() do { \
        if (__builtin_expect(pc >= len || pc == stop_pc, 0)) goto L_DONE; \
        bi = &code[pc++]; \
        goto *jtab[bi->flat_op]; \
    } while (0)

    VM_DISPATCH();

L_BC_PUSH_NUM:
    if (sp < BP_PS_STACK_MAX) { stack[sp] = bi->u.num; is_bool[sp] = 0; sp++; }
    VM_DISPATCH();
L_BC_PUSH_BOOL:
    if (sp < BP_PS_STACK_MAX) { stack[sp] = bi->u.bval ? 1.0 : 0.0; is_bool[sp] = 1; sp++; }
    VM_DISPATCH();
L_BC_JZ:
    if (sp > 0) { double cond = stack[--sp]; if (cond == 0.0) pc = bi->u.target; }
    VM_DISPATCH();
L_BC_JMP:
    pc = bi->u.target;
    VM_DISPATCH();
L_BC_REPEAT_PAIR:
    exec_pair(&prog->repeats[bi->u.repeat_idx], stack, is_bool, sp);
    VM_DISPATCH();
L_BC_REPEAT_IF:
    exec_repeat_if(&prog->repeats[bi->u.repeat_idx], stack, is_bool, sp);
    VM_DISPATCH();
L_BC_ADD_K:
    if (sp >= 1) { stack[sp - 1] += bi->u.num; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_SUB_K:
    if (sp >= 1) { stack[sp - 1] -= bi->u.num; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_RSUB_K:
    if (sp >= 1) { stack[sp - 1] = bi->u.num - stack[sp - 1]; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_MUL_K:
    if (sp >= 1) { stack[sp - 1] *= bi->u.num; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_DIV_K:
    if (sp >= 1) { stack[sp - 1] /= bi->u.num; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_DUP_MUL:
    if (sp >= 1) { stack[sp - 1] *= stack[sp - 1]; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_BC_INDEX_K: {
    int idx = bi->u.target;
    if (idx >= 0 && idx < sp && sp < BP_PS_STACK_MAX) {
        stack[sp] = stack[sp - 1 - idx];
        is_bool[sp] = is_bool[sp - 1 - idx];
        sp++;
    }
    VM_DISPATCH();
}
L_BC_COPY_K: {
    int n = bi->u.target;
    if (n > 0 && n <= sp && sp + n <= BP_PS_STACK_MAX) {
        for (int k = 0; k < n; k++) {
            stack[sp + k] = stack[sp - n + k];
            is_bool[sp + k] = is_bool[sp - n + k];
        }
        sp += n;
    }
    VM_DISPATCH();
}
L_BC_ROLL_K: {
    int n = bi->u.target >> 8;
    int k = bi->u.target & 0xFF;
    if (n > 1 && n <= sp && k != 0) {
        double tmp[64];
        uint8_t tmpb[64];
        int start = sp - n;
        for (int p = 0; p < n; p++) {
            int dst = p + k;
            if (dst >= n) dst -= n;
            tmp[dst] = stack[start + p];
            tmpb[dst] = is_bool[start + p];
        }
        memcpy(stack + start, tmp, (size_t)n * sizeof(double));
        memcpy(is_bool + start, tmpb, (size_t)n);
    }
    VM_DISPATCH();
}
L_BC_LT_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] < bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_LE_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] <= bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_GT_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] > bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_GE_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] >= bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_EQ_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] == bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_NE_K:
    if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] != bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
    VM_DISPATCH();
L_BC_JZ_LT_K:
    if (sp >= 1) { if (!(stack[--sp] < bi->u.num)) pc = bi->aux; }
    VM_DISPATCH();
L_BC_JZ_LE_K:
    if (sp >= 1) { if (!(stack[--sp] <= bi->u.num)) pc = bi->aux; }
    VM_DISPATCH();
L_BC_JZ_GT_K:
    if (sp >= 1) { if (!(stack[--sp] > bi->u.num)) pc = bi->aux; }
    VM_DISPATCH();
L_BC_JZ_GE_K:
    if (sp >= 1) { if (!(stack[--sp] >= bi->u.num)) pc = bi->aux; }
    VM_DISPATCH();
L_PS_OP_ABS:
    if (sp >= 1) { stack[sp - 1] = fabs(stack[sp - 1]); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_ADD:
    if (sp >= 2) { stack[sp - 2] += stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_ATAN:
    if (sp >= 2) { stack[sp - 2] = ps_atan_deg(stack[sp - 2], stack[sp - 1]); is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_CEILING:
    if (sp >= 1) { stack[sp - 1] = ceil(stack[sp - 1]); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_COS:
    if (sp >= 1) { stack[sp - 1] = cos(stack[sp - 1] * BP_PS_DEG_TO_RAD); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_CVI:
    if (sp >= 1) { stack[sp - 1] = (double)(int64_t)stack[sp - 1]; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_CVR:
    if (sp >= 1) { is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_DIV:
    if (sp >= 2) { double d = stack[sp - 1]; stack[sp - 2] = (d != 0.0) ? (stack[sp - 2] / d) : 0.0; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_EXP:
    if (sp >= 2) { stack[sp - 2] = pow(stack[sp - 2], stack[sp - 1]); is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_FLOOR:
    if (sp >= 1) { stack[sp - 1] = floor(stack[sp - 1]); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_IDIV:
    if (sp >= 2) { int64_t d = (int64_t)stack[sp - 1]; stack[sp - 2] = (d != 0) ? (double)((int64_t)stack[sp - 2] / d) : 0.0; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_LN:
    if (sp >= 1) { double a = stack[sp - 1]; stack[sp - 1] = (a > 0.0) ? log(a) : 0.0; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_LOG:
    if (sp >= 1) { double a = stack[sp - 1]; stack[sp - 1] = (a > 0.0) ? log10(a) : 0.0; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_MOD:
    if (sp >= 2) { int64_t d = (int64_t)stack[sp - 1]; stack[sp - 2] = (d != 0) ? (double)((int64_t)stack[sp - 2] % d) : 0.0; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_MUL:
    if (sp >= 2) { stack[sp - 2] *= stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_NEG:
    if (sp >= 1) { stack[sp - 1] = -stack[sp - 1]; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_ROUND:
    if (sp >= 1) { stack[sp - 1] = ps_round_val(stack[sp - 1]); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_SIN:
    if (sp >= 1) { stack[sp - 1] = sin(stack[sp - 1] * BP_PS_DEG_TO_RAD); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_SQRT:
    if (sp >= 1) { double a = stack[sp - 1]; stack[sp - 1] = (a >= 0.0) ? sqrt(a) : 0.0; is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_SUB:
    if (sp >= 2) { stack[sp - 2] -= stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_TRUNCATE:
    if (sp >= 1) { stack[sp - 1] = trunc(stack[sp - 1]); is_bool[sp - 1] = 0; }
    VM_DISPATCH();
L_PS_OP_AND:
    if (sp >= 2) {
        if (is_bool[sp - 2] && is_bool[sp - 1]) {
            stack[sp - 2] = (stack[sp - 2] != 0.0 && stack[sp - 1] != 0.0) ? 1.0 : 0.0;
            is_bool[sp - 2] = 1;
        } else {
            stack[sp - 2] = (double)((int32_t)stack[sp - 2] & (int32_t)stack[sp - 1]);
            is_bool[sp - 2] = 0;
        }
        sp--;
    }
    VM_DISPATCH();
L_PS_OP_OR:
    if (sp >= 2) {
        if (is_bool[sp - 2] && is_bool[sp - 1]) {
            stack[sp - 2] = (stack[sp - 2] != 0.0 || stack[sp - 1] != 0.0) ? 1.0 : 0.0;
            is_bool[sp - 2] = 1;
        } else {
            stack[sp - 2] = (double)((int32_t)stack[sp - 2] | (int32_t)stack[sp - 1]);
            is_bool[sp - 2] = 0;
        }
        sp--;
    }
    VM_DISPATCH();
L_PS_OP_XOR:
    if (sp >= 2) {
        if (is_bool[sp - 2] && is_bool[sp - 1]) {
            stack[sp - 2] = ((stack[sp - 2] != 0.0) != (stack[sp - 1] != 0.0)) ? 1.0 : 0.0;
            is_bool[sp - 2] = 1;
        } else {
            stack[sp - 2] = (double)((int32_t)stack[sp - 2] ^ (int32_t)stack[sp - 1]);
            is_bool[sp - 2] = 0;
        }
        sp--;
    }
    VM_DISPATCH();
L_PS_OP_NOT:
    if (sp >= 1) {
        if (is_bool[sp - 1]) {
            stack[sp - 1] = (stack[sp - 1] == 0.0) ? 1.0 : 0.0;
            is_bool[sp - 1] = 1;
        } else {
            stack[sp - 1] = (double)(~(int32_t)stack[sp - 1]);
            is_bool[sp - 1] = 0;
        }
    }
    VM_DISPATCH();
L_PS_OP_BITSHIFT:
    if (sp >= 2) { stack[sp - 2] = ps_bitshift_val(stack[sp - 2], stack[sp - 1]); is_bool[sp - 2] = 0; sp--; }
    VM_DISPATCH();
L_PS_OP_EQ:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] == stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_NE:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] != stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_LT:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] < stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_LE:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] <= stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_GT:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] > stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_GE:
    if (sp >= 2) { stack[sp - 2] = (stack[sp - 2] >= stack[sp - 1]) ? 1.0 : 0.0; is_bool[sp - 2] = 1; sp--; }
    VM_DISPATCH();
L_PS_OP_DUP:
    if (sp >= 1 && sp < BP_PS_STACK_MAX) { stack[sp] = stack[sp - 1]; is_bool[sp] = is_bool[sp - 1]; sp++; }
    VM_DISPATCH();
L_PS_OP_POP:
    if (sp >= 1) sp--;
    VM_DISPATCH();
L_PS_OP_EXCH:
    if (sp >= 2) {
        double t = stack[sp - 1]; uint8_t tb = is_bool[sp - 1];
        stack[sp - 1] = stack[sp - 2]; is_bool[sp - 1] = is_bool[sp - 2];
        stack[sp - 2] = t; is_bool[sp - 2] = tb;
    }
    VM_DISPATCH();
L_PS_OP_INDEX:
    if (sp >= 1) {
        int n = (int)stack[--sp];
        if (n >= 0 && n < sp && sp < BP_PS_STACK_MAX) {
            stack[sp] = stack[sp - 1 - n];
            is_bool[sp] = is_bool[sp - 1 - n];
            sp++;
        }
    }
    VM_DISPATCH();
L_PS_OP_COPY:
    if (sp >= 1) {
        int n = (int)stack[--sp];
        if (n > 0 && n <= sp && sp + n <= BP_PS_STACK_MAX) {
            for (int k = 0; k < n; k++) {
                stack[sp + k] = stack[sp - n + k];
                is_bool[sp + k] = is_bool[sp - n + k];
            }
            sp += n;
        }
    }
    VM_DISPATCH();
L_PS_OP_ROLL:
    if (sp >= 2) {
        int j = (int)stack[--sp];
        int n = (int)stack[--sp];
        if (n > 1 && n <= sp) {
            int k = ((j % n) + n) % n;
            if (k != 0) {
                double tmp[BP_PS_STACK_MAX];
                uint8_t tmpb[BP_PS_STACK_MAX];
                int start = sp - n;
                for (int p = 0; p < n; p++) {
                    int dst = (p + k) % n;
                    tmp[dst] = stack[start + p];
                    tmpb[dst] = is_bool[start + p];
                }
                memcpy(stack + start, tmp, (size_t)n * sizeof(double));
                memcpy(is_bool + start, tmpb, (size_t)n);
            }
        }
    }
    VM_DISPATCH();
L_NOP:
    VM_DISPATCH();
#undef VM_DISPATCH
L_DONE:;
#else
    while (pc < len && pc != stop_pc) {
        const bc_insn *bi = &code[pc++];
        switch (bi->kind) {
            case BC_PUSH_NUM:
                if (sp < BP_PS_STACK_MAX) {
                    stack[sp] = bi->u.num;
                    is_bool[sp] = 0;
                    sp++;
                }
                break;
            case BC_PUSH_BOOL:
                if (sp < BP_PS_STACK_MAX) {
                    stack[sp] = bi->u.bval ? 1.0 : 0.0;
                    is_bool[sp] = 1;
                    sp++;
                }
                break;
            case BC_JZ:
                if (sp > 0) {
                    double cond = stack[--sp];
                    if (cond == 0.0) pc = bi->u.target;
                }
                break;
            case BC_JMP:
                pc = bi->u.target;
                break;
            case BC_REPEAT_PAIR:
                exec_pair(&prog->repeats[bi->u.repeat_idx], stack, is_bool, sp);
                break;
            case BC_REPEAT_IF:
                exec_repeat_if(&prog->repeats[bi->u.repeat_idx], stack, is_bool, sp);
                break;
            case BC_ADD_K:
                if (sp >= 1) { stack[sp - 1] += bi->u.num; is_bool[sp - 1] = 0; }
                break;
            case BC_SUB_K:
                if (sp >= 1) { stack[sp - 1] -= bi->u.num; is_bool[sp - 1] = 0; }
                break;
            case BC_RSUB_K:
                if (sp >= 1) { stack[sp - 1] = bi->u.num - stack[sp - 1]; is_bool[sp - 1] = 0; }
                break;
            case BC_MUL_K:
                if (sp >= 1) { stack[sp - 1] *= bi->u.num; is_bool[sp - 1] = 0; }
                break;
            case BC_DIV_K:
                if (sp >= 1) { stack[sp - 1] /= bi->u.num; is_bool[sp - 1] = 0; }
                break;
            case BC_DUP_MUL:
                if (sp >= 1) { stack[sp - 1] *= stack[sp - 1]; is_bool[sp - 1] = 0; }
                break;
            case BC_INDEX_K: {
                int idx = bi->u.target;
                if (idx >= 0 && idx < sp && sp < BP_PS_STACK_MAX) {
                    stack[sp] = stack[sp - 1 - idx];
                    is_bool[sp] = is_bool[sp - 1 - idx];
                    sp++;
                }
                break;
            }
            case BC_COPY_K: {
                int n = bi->u.target;
                if (n > 0 && n <= sp && sp + n <= BP_PS_STACK_MAX) {
                    for (int k = 0; k < n; k++) {
                        stack[sp + k] = stack[sp - n + k];
                        is_bool[sp + k] = is_bool[sp - n + k];
                    }
                    sp += n;
                }
                break;
            }
            case BC_ROLL_K: {
                int n = bi->u.target >> 8;
                int k = bi->u.target & 0xFF;
                if (n > 1 && n <= sp && k != 0) {
                    double tmp[64];
                    uint8_t tmpb[64];
                    int start = sp - n;
                    for (int p = 0; p < n; p++) {
                        int dst = p + k;
                        if (dst >= n) dst -= n;
                        tmp[dst] = stack[start + p];
                        tmpb[dst] = is_bool[start + p];
                    }
                    memcpy(stack + start, tmp, (size_t)n * sizeof(double));
                    memcpy(is_bool + start, tmpb, (size_t)n);
                }
                break;
            }
            case BC_LT_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] < bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_LE_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] <= bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_GT_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] > bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_GE_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] >= bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_EQ_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] == bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_NE_K:
                if (sp >= 1) { stack[sp - 1] = (stack[sp - 1] != bi->u.num) ? 1.0 : 0.0; is_bool[sp - 1] = 1; }
                break;
            case BC_JZ_LT_K:
                if (sp >= 1) { if (!(stack[--sp] < bi->u.num)) pc = bi->aux; }
                break;
            case BC_JZ_LE_K:
                if (sp >= 1) { if (!(stack[--sp] <= bi->u.num)) pc = bi->aux; }
                break;
            case BC_JZ_GT_K:
                if (sp >= 1) { if (!(stack[--sp] > bi->u.num)) pc = bi->aux; }
                break;
            case BC_JZ_GE_K:
                if (sp >= 1) { if (!(stack[--sp] >= bi->u.num)) pc = bi->aux; }
                break;
            case BC_OP:
                switch (bi->u.op) {
                    case PS_OP_ABS:
                        if (sp >= 1) { stack[sp - 1] = fabs(stack[sp - 1]); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_ADD:
                        if (sp >= 2) { stack[sp - 2] += stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
                        break;
                    case PS_OP_ATAN:
                        if (sp >= 2) {
                            stack[sp - 2] = ps_atan_deg(stack[sp - 2], stack[sp - 1]);
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_CEILING:
                        if (sp >= 1) { stack[sp - 1] = ceil(stack[sp - 1]); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_COS:
                        if (sp >= 1) { stack[sp - 1] = cos(stack[sp - 1] * BP_PS_DEG_TO_RAD); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_CVI:
                        if (sp >= 1) { stack[sp - 1] = (double)(int64_t)stack[sp - 1]; is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_CVR:
                        if (sp >= 1) { is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_DIV:
                        if (sp >= 2) {
                            double d = stack[sp - 1];
                            stack[sp - 2] = (d != 0.0) ? (stack[sp - 2] / d) : 0.0;
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_EXP:
                        if (sp >= 2) {
                            stack[sp - 2] = pow(stack[sp - 2], stack[sp - 1]);
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_FLOOR:
                        if (sp >= 1) { stack[sp - 1] = floor(stack[sp - 1]); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_IDIV:
                        if (sp >= 2) {
                            int64_t d = (int64_t)stack[sp - 1];
                            stack[sp - 2] = (d != 0) ? (double)((int64_t)stack[sp - 2] / d) : 0.0;
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_LN:
                        if (sp >= 1) {
                            double a = stack[sp - 1];
                            stack[sp - 1] = (a > 0.0) ? log(a) : 0.0;
                            is_bool[sp - 1] = 0;
                        }
                        break;
                    case PS_OP_LOG:
                        if (sp >= 1) {
                            double a = stack[sp - 1];
                            stack[sp - 1] = (a > 0.0) ? log10(a) : 0.0;
                            is_bool[sp - 1] = 0;
                        }
                        break;
                    case PS_OP_MOD:
                        if (sp >= 2) {
                            int64_t d = (int64_t)stack[sp - 1];
                            stack[sp - 2] = (d != 0) ? (double)((int64_t)stack[sp - 2] % d) : 0.0;
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_MUL:
                        if (sp >= 2) { stack[sp - 2] *= stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
                        break;
                    case PS_OP_NEG:
                        if (sp >= 1) { stack[sp - 1] = -stack[sp - 1]; is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_ROUND:
                        if (sp >= 1) { stack[sp - 1] = ps_round_val(stack[sp - 1]); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_SIN:
                        if (sp >= 1) { stack[sp - 1] = sin(stack[sp - 1] * BP_PS_DEG_TO_RAD); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_SQRT:
                        if (sp >= 1) {
                            double a = stack[sp - 1];
                            stack[sp - 1] = (a >= 0.0) ? sqrt(a) : 0.0;
                            is_bool[sp - 1] = 0;
                        }
                        break;
                    case PS_OP_SUB:
                        if (sp >= 2) { stack[sp - 2] -= stack[sp - 1]; is_bool[sp - 2] = 0; sp--; }
                        break;
                    case PS_OP_TRUNCATE:
                        if (sp >= 1) { stack[sp - 1] = trunc(stack[sp - 1]); is_bool[sp - 1] = 0; }
                        break;
                    case PS_OP_AND:
                        if (sp >= 2) {
                            if (is_bool[sp - 2] && is_bool[sp - 1]) {
                                stack[sp - 2] = (stack[sp - 2] != 0.0 && stack[sp - 1] != 0.0) ? 1.0 : 0.0;
                                is_bool[sp - 2] = 1;
                            } else {
                                stack[sp - 2] = (double)((int32_t)stack[sp - 2] & (int32_t)stack[sp - 1]);
                                is_bool[sp - 2] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_OR:
                        if (sp >= 2) {
                            if (is_bool[sp - 2] && is_bool[sp - 1]) {
                                stack[sp - 2] = (stack[sp - 2] != 0.0 || stack[sp - 1] != 0.0) ? 1.0 : 0.0;
                                is_bool[sp - 2] = 1;
                            } else {
                                stack[sp - 2] = (double)((int32_t)stack[sp - 2] | (int32_t)stack[sp - 1]);
                                is_bool[sp - 2] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_XOR:
                        if (sp >= 2) {
                            if (is_bool[sp - 2] && is_bool[sp - 1]) {
                                stack[sp - 2] = ((stack[sp - 2] != 0.0) != (stack[sp - 1] != 0.0)) ? 1.0 : 0.0;
                                is_bool[sp - 2] = 1;
                            } else {
                                stack[sp - 2] = (double)((int32_t)stack[sp - 2] ^ (int32_t)stack[sp - 1]);
                                is_bool[sp - 2] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_NOT:
                        if (sp >= 1) {
                            if (is_bool[sp - 1]) {
                                stack[sp - 1] = (stack[sp - 1] == 0.0) ? 1.0 : 0.0;
                                is_bool[sp - 1] = 1;
                            } else {
                                stack[sp - 1] = (double)(~(int32_t)stack[sp - 1]);
                                is_bool[sp - 1] = 0;
                            }
                        }
                        break;
                    case PS_OP_BITSHIFT:
                        if (sp >= 2) {
                            stack[sp - 2] = ps_bitshift_val(stack[sp - 2], stack[sp - 1]);
                            is_bool[sp - 2] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_EQ:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] == stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_NE:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] != stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_LT:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] < stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_LE:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] <= stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_GT:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] > stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_GE:
                        if (sp >= 2) {
                            stack[sp - 2] = (stack[sp - 2] >= stack[sp - 1]) ? 1.0 : 0.0;
                            is_bool[sp - 2] = 1;
                            sp--;
                        }
                        break;
                    case PS_OP_DUP:
                        if (sp >= 1 && sp < BP_PS_STACK_MAX) {
                            stack[sp] = stack[sp - 1];
                            is_bool[sp] = is_bool[sp - 1];
                            sp++;
                        }
                        break;
                    case PS_OP_POP:
                        if (sp >= 1) sp--;
                        break;
                    case PS_OP_EXCH:
                        if (sp >= 2) {
                            double t = stack[sp - 1];
                            uint8_t tb = is_bool[sp - 1];
                            stack[sp - 1] = stack[sp - 2];
                            is_bool[sp - 1] = is_bool[sp - 2];
                            stack[sp - 2] = t;
                            is_bool[sp - 2] = tb;
                        }
                        break;
                    case PS_OP_INDEX:
                        if (sp >= 1) {
                            int n = (int)stack[--sp];
                            if (n >= 0 && n < sp && sp < BP_PS_STACK_MAX) {
                                stack[sp] = stack[sp - 1 - n];
                                is_bool[sp] = is_bool[sp - 1 - n];
                                sp++;
                            }
                        }
                        break;
                    case PS_OP_COPY:
                        if (sp >= 1) {
                            int n = (int)stack[--sp];
                            if (n > 0 && n <= sp && sp + n <= BP_PS_STACK_MAX) {
                                for (int k = 0; k < n; k++) {
                                    stack[sp + k] = stack[sp - n + k];
                                    is_bool[sp + k] = is_bool[sp - n + k];
                                }
                                sp += n;
                            }
                        }
                        break;
                    case PS_OP_ROLL:
                        if (sp >= 2) {
                            int j = (int)stack[--sp];
                            int n = (int)stack[--sp];
                            if (n > 1 && n <= sp) {
                                int k = ((j % n) + n) % n;
                                if (k != 0) {
                                    double tmp[BP_PS_STACK_MAX];
                                    uint8_t tmpb[BP_PS_STACK_MAX];
                                    int start = sp - n;
                                    for (int p = 0; p < n; p++) {
                                        int dst = (p + k) % n;
                                        tmp[dst] = stack[start + p];
                                        tmpb[dst] = is_bool[start + p];
                                    }
                                    memcpy(stack + start, tmp, (size_t)n * sizeof(double));
                                    memcpy(is_bool + start, tmpb, (size_t)n);
                                }
                            }
                        }
                        break;
                    default:
                        break;
                }
                break;
        }
    }
#endif

    *sp_io = sp;
    if (out) {
        int avail = sp;
        int base = (avail >= n_out) ? (avail - n_out) : 0;
        for (int i = 0; i < n_out; i++) {
            out[i] = (base + i < avail) ? stack[base + i] : 0.0;
        }
    }
}

static void ps_prog_exec_from(const bp_ps_prog *prog, int pc, double *stack, uint8_t *is_bool, int sp,
                              double *out, int n_out) {
    int spv = sp;
    ps_prog_exec_impl(prog, pc, prog->code_len, stack, is_bool, &spv, out, n_out);
}

static void ps_prog_exec(const bp_ps_prog *prog, const double *in, int n_in, double *out, int n_out) {
    double stack[BP_PS_STACK_MAX];
    uint8_t is_bool[BP_PS_STACK_MAX];
    int sp = 0;
    for (int i = 0; i < n_in && sp < BP_PS_STACK_MAX; i++) {
        stack[sp] = in[i];
        is_bool[sp] = 0;
        sp++;
    }
    if (prog->bias && prog->resume == 0 && sp >= 2) {
        int64_t a = (int64_t)stack[0], b = (int64_t)stack[1];
        for (int i = 0; i < prog->steps; i++) {
            int64_t d = (i < prog->phase2_start) ? prog->divisor : prog->divisor2;
            int64_t k = prog->coef[i];
            int64_t f = ((k < 0) ? b : k) * b + prog->bias[i];
            int64_t t = prog->step_xor[i] ? (a ^ f) : (a + f);
            int64_t r = t % d;
            a = b; b = r;
        }
        stack[0] = (double)a;
        stack[1] = (double)b;
    }
    ps_prog_exec_from(prog, 0, stack, is_bool, sp, out, n_out);
}

#include "bp_ps_fast.h"

#if defined(__GNUC__) || defined(__clang__)

#if BP_PS_HAVE_JIT_X64
static void BP_SYSV_ABI jit_handle_exit4(const repeat_if_info *ri, const v4d *reg, v4d *out_slots, uint32_t exited, uint64_t it) {
    for (int l = 0; l < 4; l++) {
        if (exited & (1u << l)) {
            for (int j = 0; j < ri->K; j++) {
                out_slots[j][l] = reg[j][l];
            }
            for (int c = 0; c < ri->n_cnt; c++) {
                int s = ri->cnt_slots[c];
                out_slots[s][l] = reg[s][l] + (double)it * ri->cnt_deltas[c];
            }
        }
    }
}

static uint32_t BP_SYSV_ABI jit_handle_brent4(const repeat_if_info *ri, const v4d *reg, v4d *out_slots,
                                  uint32_t masks, uint64_t it, uint64_t brent_lam) {
    uint32_t bmask = masks & 0xFu;
    uint32_t active = (masks >> 8) & 0xFu;
    uint64_t rem = ri->repeat_count - 1ULL - it;
    uint64_t phase = rem % brent_lam;
    for (int l = 0; l < 4; l++) {
        if (!(bmask & (1u << l))) continue;
        double lreg[64];
        double next_nc[BP_PS_SLOT_MAX];
        for (int r = 0; r < ri->R + ri->n_consts; r++) lreg[r] = reg[r][l];
        for (uint64_t p = 0; p < phase; p++) {
            exec_ir_range(ri->insns, 0, ri->n_insns, lreg);
            for (int j = 0; j < ri->n_nc; j++) {
                int s = ri->nc_slots[j];
                next_nc[s] = lreg[ri->out_regs[s]];
            }
            for (int j = 0; j < ri->n_nc; j++) {
                int s = ri->nc_slots[j];
                lreg[s] = next_nc[s];
            }
        }
        for (int j = 0; j < ri->n_cnt; j++) {
            int s = ri->cnt_slots[j];
            lreg[s] += (double)ri->repeat_count * ri->cnt_deltas[j];
        }
        for (int j = 0; j < ri->K; j++) {
            out_slots[j][l] = lreg[j];
        }
    }
    return active & ~bmask;
}

typedef struct {
    double one;
    double tol;
    uint64_t abs_mask;
    uint64_t neg_zero;
} jit_const_pool;

static const jit_const_pool g_jit_consts = {
    1.0, 1e-15, 0x7fffffffffffffffULL, 0x8000000000000000ULL
};

typedef struct { uint8_t *buf; size_t len, cap; bool err; } jit_buf;

static void jb_u8(jit_buf *j, uint8_t b) { if (j->err || j->len >= j->cap) { j->err = true; return; } j->buf[j->len++] = b; }
static void jb_u32(jit_buf *j, uint32_t v) { if (j->err || j->len > j->cap || j->cap - j->len < 4) { j->err = true; return; } memcpy(j->buf + j->len, &v, 4); j->len += 4; }
static void jb_u64(jit_buf *j, uint64_t v) { if (j->err || j->len > j->cap || j->cap - j->len < 8) { j->err = true; return; } memcpy(j->buf + j->len, &v, 8); j->len += 8; }
static void jb_patch32(jit_buf *j, size_t at, int64_t v) {
    if (j->err || at > j->cap || j->cap - at < 4 || v < INT32_MIN || v > INT32_MAX) {
        j->err = true;
        return;
    }
    int32_t v32 = (int32_t)v;
    memcpy(j->buf + at, &v32, 4);
}

static void vex3(jit_buf *j, int reg, int rm, int vvvv, int L, int pp, int mmmmm, int W, uint8_t op) {
    uint8_t R = (reg & 8) ? 0 : 1;
    uint8_t B = (rm & 8) ? 0 : 1;
    uint8_t b1 = (uint8_t)((R << 7) | (1 << 6) | (B << 5) | (mmmmm & 0x1F));
    uint8_t b2 = (uint8_t)(((W & 1) << 7) | (((~vvvv) & 0xF) << 3) | ((L & 1) << 2) | (pp & 3));
    jb_u8(j, 0xC4); jb_u8(j, b1); jb_u8(j, b2); jb_u8(j, op);
}
static void vex_rr(jit_buf *j, int dst, int src1, int src2, int mmmmm, int pp, int W, uint8_t op) {
    vex3(j, dst, src2, src1, 1, pp, mmmmm, W, op);
    jb_u8(j, (uint8_t)(0xC0 | ((dst & 7) << 3) | (src2 & 7)));
}
static void vex_rm_disp32(jit_buf *j, int reg, int src1, int base, int32_t disp, int mmmmm, int pp, int W, uint8_t op) {
    vex3(j, reg, base, src1, 1, pp, mmmmm, W, op);
    jb_u8(j, (uint8_t)(0x80 | ((reg & 7) << 3) | (base & 7)));
    jb_u32(j, (uint32_t)disp);
}
static void vex_rsp_disp32(jit_buf *j, int reg, int src1, int32_t disp, int mmmmm, int pp, int W, uint8_t op) {
    vex3(j, reg, 4, src1, 1, pp, mmmmm, W, op);
    jb_u8(j, (uint8_t)(0x84 | ((reg & 7) << 3)));
    jb_u8(j, 0x24);
    jb_u32(j, (uint32_t)disp);
}
static void emit_vbroadcast_r9_d8(jit_buf *j, int dst, int8_t disp8) {
    vex3(j, dst, 9, 0, 1, 1, 2, 0, 0x19);
    jb_u8(j, (uint8_t)(0x41 | ((dst & 7) << 3)));
    jb_u8(j, (uint8_t)disp8);
}

static void emit_vmovapd_rr(jit_buf *j, int dst, int src) { if (dst != src) vex_rr(j, dst, 0, src, 1, 1, 0, 0x28); }
static void emit_vmovapd_load(jit_buf *j, int dst, int base, int32_t disp) { vex_rm_disp32(j, dst, 0, base, disp, 1, 1, 0, 0x28); }
static void emit_vmovapd_store(jit_buf *j, int base, int32_t disp, int src) { vex_rm_disp32(j, src, 0, base, disp, 1, 1, 0, 0x29); }
static void emit_vmovapd_rsp_load(jit_buf *j, int dst, int32_t disp) { vex_rsp_disp32(j, dst, 0, disp, 1, 1, 0, 0x28); }
static void emit_vmovapd_rsp_store(jit_buf *j, int32_t disp, int src) { vex_rsp_disp32(j, src, 0, disp, 1, 1, 0, 0x29); }

static void emit_vxorpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x57); }
static void emit_vandpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x54); }
static void emit_vorpd(jit_buf *j, int d, int a, int b)  { vex_rr(j, d, a, b, 1, 1, 0, 0x56); }
static void emit_vaddpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x58); }
static void emit_vsubpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x5C); }
static void emit_vmulpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x59); }
static void emit_vdivpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x5E); }
static void emit_vmaxpd(jit_buf *j, int d, int a, int b) { vex_rr(j, d, a, b, 1, 1, 0, 0x5F); }
static void emit_vsqrtpd(jit_buf *j, int d, int src)     { vex_rr(j, d, 0, src, 1, 1, 0, 0x51); }
static void emit_vcmppd(jit_buf *j, int d, int a, int b, uint8_t imm) { vex_rr(j, d, a, b, 1, 1, 0, 0xC2); jb_u8(j, imm); }
static void emit_vblendvpd(jit_buf *j, int d, int f, int t, int mask) {
    vex_rr(j, d, f, t, 3, 1, 0, 0x4B); jb_u8(j, (uint8_t)((mask & 0xF) << 4));
}
#ifdef __FMA__
#endif
static void emit_vmovmskpd(jit_buf *j, int src) { vex_rr(j, 0, 0, src, 1, 1, 0, 0x50); }

static int jit_load_reg(jit_buf *j, const int *loc, int r, int scratch_ymm) {
    if (loc[r] >= 0) return loc[r];
    emit_vmovapd_load(j, scratch_ymm, 14, r * 32);
    return scratch_ymm;
}
static int jit_dst_reg(const int *loc, int r, int scratch_ymm) { return (loc[r] >= 0) ? loc[r] : scratch_ymm; }
static void jit_store_if_spill(jit_buf *j, const int *loc, int r, int ymm_used) {
    if (loc[r] < 0) emit_vmovapd_store(j, 14, r * 32, ymm_used);
}

static bool jit_op_supported(ir_op op) {
    switch (op) {
        case IR_NEG: case IR_ABS: case IR_SQRT: case IR_ADD: case IR_SUB:
        case IR_MUL: case IR_DIV: case IR_EQ: case IR_LT: case IR_LNOT:
        case IR_LAND: case IR_LOR: case IR_LXOR: case IR_SELECT: case IR_FMA:
            return true;
        default: return false;
    }
}

static void emit_ir_insn_avx2(jit_buf *j, const ir_insn *in, const int *loc) {
    int ydst = jit_dst_reg(loc, in->dst, 13);
    int ya = jit_load_reg(j, loc, in->a, 14);
    int yb = 0;
    if (in->op >= IR_ADD && in->op != IR_LNOT) yb = jit_load_reg(j, loc, in->b, 15);
    switch (in->op) {
        case IR_ADD: emit_vaddpd(j, ydst, ya, yb); break;
        case IR_SUB: emit_vsubpd(j, ydst, ya, yb); break;
        case IR_MUL: emit_vmulpd(j, ydst, ya, yb); break;
        case IR_FMA: {
            int yc = jit_load_reg(j, loc, in->c, 13);
            emit_vmulpd(j, 14, ya, yb);
            emit_vaddpd(j, ydst, 14, yc);
            break;
        }
        case IR_DIV:
            emit_vdivpd(j, 14, ya, yb);
            emit_vcmppd(j, 15, yb, 12, 4);
            emit_vandpd(j, ydst, 14, 15);
            break;
        case IR_NEG:
            emit_vbroadcast_r9_d8(j, 15, 24); emit_vxorpd(j, ydst, ya, 15); break;
        case IR_ABS:
            emit_vbroadcast_r9_d8(j, 15, 16); emit_vandpd(j, ydst, ya, 15); break;
        case IR_SQRT:
            emit_vcmppd(j, 15, ya, 12, 13);
            emit_vmaxpd(j, 14, ya, 12);
            emit_vsqrtpd(j, 14, 14);
            emit_vandpd(j, ydst, 14, 15);
            break;
        case IR_LT:
            emit_vbroadcast_r9_d8(j, 15, 0); emit_vcmppd(j, ydst, ya, yb, 1); emit_vandpd(j, ydst, ydst, 15); break;
        case IR_EQ:
            emit_vbroadcast_r9_d8(j, 15, 0); emit_vcmppd(j, ydst, ya, yb, 0); emit_vandpd(j, ydst, ydst, 15); break;
        case IR_LNOT:
            emit_vbroadcast_r9_d8(j, 15, 0); emit_vcmppd(j, ydst, ya, 12, 0); emit_vandpd(j, ydst, ydst, 15); break;
        case IR_LAND:
            emit_vcmppd(j, 14, ya, 12, 4); emit_vcmppd(j, 15, yb, 12, 4);
            emit_vandpd(j, 14, 14, 15); emit_vbroadcast_r9_d8(j, 15, 0); emit_vandpd(j, ydst, 14, 15); break;
        case IR_LOR:
            emit_vcmppd(j, 14, ya, 12, 4); emit_vcmppd(j, 15, yb, 12, 4);
            emit_vorpd(j, 14, 14, 15); emit_vbroadcast_r9_d8(j, 15, 0); emit_vandpd(j, ydst, 14, 15); break;
        case IR_LXOR:
            emit_vcmppd(j, 14, ya, 12, 4); emit_vcmppd(j, 15, yb, 12, 4);
            emit_vxorpd(j, 14, 14, 15); emit_vbroadcast_r9_d8(j, 15, 0); emit_vandpd(j, ydst, 14, 15); break;
        case IR_SELECT: {
            int yc = jit_load_reg(j, loc, in->c, 13);
            emit_vcmppd(j, 14, ya, 12, 4); emit_vblendvpd(j, ydst, yc, yb, 14); break;
        }
        default: break;
    }
    jit_store_if_spill(j, loc, in->dst, ydst);
}

static bool jit_compile_repeat4(repeat_if_info *ri) {
    if (ri->total_regs > 64 || ri->n_nc == 0 || ri->repeat_count == 0) return false;
    for (int i = 0; i < ri->n_insns; i++) if (!jit_op_supported(ri->insns[i].op)) return false;

    int loc[64];
    for (int r = 0; r < 64; r++) loc[r] = -1;
    int first_use[64], last_use[64];
    bool live_loop[64] = {0};
    bool is_pure_cnt[64] = {0};
    for (int c = 0; c < ri->n_cnt; c++) is_pure_cnt[ri->cnt_slots[c]] = true;
    for (int r = 0; r < ri->total_regs; r++) { first_use[r] = 100000; last_use[r] = -1; }
    for (int r = 0; r < ri->R; r++) {
        if (!is_pure_cnt[r]) live_loop[r] = true;
    }
    for (int j = 0; j < ri->n_nc; j++) live_loop[ri->out_regs[ri->nc_slots[j]]] = true;
    for (int i = 0; i < ri->n_insns; i++) {
        const ir_insn *in = &ri->insns[i];
        int ops[4] = { in->dst, in->a, in->b, in->c };
        int nops = (in->op == IR_FMA || in->op == IR_SELECT) ? 4 : ((in->op >= IR_ADD && in->op != IR_LNOT) ? 3 : 2);
        for (int k = 0; k < nops; k++) {
            int r = ops[k];
            if (r < ri->R && is_pure_cnt[r]) live_loop[r] = true;
            if (r >= ri->R && r < ri->R + ri->n_consts) live_loop[r] = true;
            if (i < first_use[r]) first_use[r] = i;
            if (i > last_use[r]) last_use[r] = i;
        }
    }
    if (ri->cond_reg >= 0 && ri->n_cond_insns - 1 > last_use[ri->cond_reg]) last_use[ri->cond_reg] = ri->n_cond_insns - 1;
    for (int j = 0; j < ri->n_nc; j++) {
        int out_r = ri->out_regs[ri->nc_slots[j]];
        if (out_r >= 0 && out_r < ri->total_regs) last_use[out_r] = ri->n_insns;
    }

    int next_ymm = 0;
    for (int r = 0; r < ri->R + ri->n_consts && next_ymm < 12; r++) if (live_loop[r]) loc[r] = next_ymm++;
    int reg_busy_until[12];
    for (int y = 0; y < 12; y++) reg_busy_until[y] = (y < next_ymm) ? 100000 : -1;
    for (int r = ri->R + ri->n_consts; r < ri->total_regs; r++) {
        if (last_use[r] < 0) continue;
        for (int y = next_ymm; y < 12; y++) {
            if (reg_busy_until[y] < first_use[r]) { loc[r] = y; reg_busy_until[y] = last_use[r]; break; }
        }
    }
    int max_ymm_used = 0;
    for (int r = 0; r < ri->total_regs; r++) if (loc[r] + 1 > max_ymm_used) max_ymm_used = loc[r] + 1;

    int snap_ymm[BP_PS_SLOT_MAX];
    for (int k = 0; k < ri->n_nc; k++) snap_ymm[k] = -1;
    bool use_brent = (ri->n_cnt > 0 && ri->repeat_count >= 64);
    if (use_brent) {
        for (int k = 0; k < ri->n_nc; k++) {
            if (max_ymm_used < 12) snap_ymm[k] = max_ymm_used++;
        }
    }

    size_t cap = ((size_t)ri->n_insns * 64 + 2048 + 4095) & ~(size_t)4095;
#ifdef _WIN32
    uint8_t *code = (uint8_t *)VirtualAlloc(NULL, cap, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!code) return false;
#else
    uint8_t *code = (uint8_t *)mmap(NULL, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return false;
#endif
    jit_buf jb = { code, 0, cap, false };
    jit_buf *j = &jb;

    int snap_off = 32;
    int nctmp_off = snap_off + ri->n_nc * 32;
    int ysave_off = nctmp_off + ri->n_nc * 32;
    int frame_bytes = (ysave_off + 12 * 32 + 31) & ~31;

    jb_u8(j, 0x53); jb_u8(j, 0x55);
    jb_u8(j, 0x41); jb_u8(j, 0x54); jb_u8(j, 0x41); jb_u8(j, 0x55);
    jb_u8(j, 0x41); jb_u8(j, 0x56); jb_u8(j, 0x41); jb_u8(j, 0x57);
    jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0xE5);
    jb_u8(j, 0x48); jb_u8(j, 0x83); jb_u8(j, 0xE4); jb_u8(j, 0xE0);
    jb_u8(j, 0x48); jb_u8(j, 0x81); jb_u8(j, 0xEC); jb_u32(j, (uint32_t)frame_bytes);

    jb_u8(j, 0x49); jb_u8(j, 0x89); jb_u8(j, 0xFE);
    jb_u8(j, 0x49); jb_u8(j, 0x89); jb_u8(j, 0xF7);
    jb_u8(j, 0x49); jb_u8(j, 0x89); jb_u8(j, 0xD4);
    jb_u8(j, 0x41); jb_u8(j, 0xBD); jb_u32(j, 0x0F);
    jb_u8(j, 0x31); jb_u8(j, 0xDB);
    jb_u8(j, 0x49); jb_u8(j, 0xB8); jb_u64(j, ri->repeat_count);
    jb_u8(j, 0x49); jb_u8(j, 0xB9); jb_u64(j, (uint64_t)(uintptr_t)&g_jit_consts);

    emit_vxorpd(j, 12, 12, 12);
    for (int r = 0; r < ri->R + ri->n_consts; r++) {
        if (loc[r] >= 0) emit_vmovapd_load(j, loc[r], 14, r * 32);
    }

    if (use_brent) {
        jb_u8(j, 0x31); jb_u8(j, 0xF6);
        jb_u8(j, 0xBF); jb_u32(j, 1);
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ys = jit_load_reg(j, loc, s, 13);
            if (snap_ymm[k] >= 0) emit_vmovapd_rr(j, snap_ymm[k], ys);
            else emit_vmovapd_rsp_store(j, snap_off + k * 32, ys);
        }
    }

    bool nc_no_alias = true;
    for (int k = 0; k < ri->n_nc; k++) {
        int out_r = ri->out_regs[ri->nc_slots[k]];
        for (int m = 0; m < ri->n_nc; m++) {
            if (m != k && out_r == ri->nc_slots[m]) { nc_no_alias = false; break; }
        }
    }

    bool direct_cond_cmp = false;
    if (ri->n_cond_insns > 0) {
        const ir_insn *last_c = &ri->insns[ri->n_cond_insns - 1];
        if (last_c->dst == ri->cond_reg && (last_c->op == IR_LT || last_c->op == IR_EQ)) {
            bool used_in_body = false;
            for (int i = ri->n_cond_insns; i < ri->n_insns; i++) {
                if (ri->insns[i].a == ri->cond_reg || ri->insns[i].b == ri->cond_reg || ri->insns[i].c == ri->cond_reg) {
                    used_in_body = true; break;
                }
            }
            if (!used_in_body) direct_cond_cmp = true;
        }
    }

    size_t loop_top = j->len;
    int cond_emit_end = direct_cond_cmp ? (ri->n_cond_insns - 1) : ri->n_cond_insns;
    for (int i = 0; i < cond_emit_end; i++) emit_ir_insn_avx2(j, &ri->insns[i], loc);

    if (direct_cond_cmp) {
        const ir_insn *lc = &ri->insns[ri->n_cond_insns - 1];
        int ya = jit_load_reg(j, loc, lc->a, 14);
        int yb = jit_load_reg(j, loc, lc->b, 15);
        emit_vcmppd(j, 13, ya, yb, (lc->op == IR_LT) ? 1 : 0);
        emit_vmovmskpd(j, 13);
    } else {
        int ycond = jit_load_reg(j, loc, ri->cond_reg, 13);
        emit_vcmppd(j, 13, ycond, 12, 4);
        emit_vmovmskpd(j, 13);
    }
    jb_u8(j, 0xF7); jb_u8(j, 0xD0);
    jb_u8(j, 0x44); jb_u8(j, 0x21); jb_u8(j, 0xE8);
    jb_u8(j, 0x0F); jb_u8(j, 0x85); size_t jnz_exit_patch = j->len; jb_u32(j, 0);
    size_t after_exit_ret = j->len;

    for (int i = ri->n_cond_insns; i < ri->n_insns; i++) emit_ir_insn_avx2(j, &ri->insns[i], loc);

    if (nc_no_alias) {
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ysrc = jit_load_reg(j, loc, ri->out_regs[s], 13);
            int ydst = jit_dst_reg(loc, s, 13);
            emit_vmovapd_rr(j, ydst, ysrc);
            jit_store_if_spill(j, loc, s, ydst);
        }
    } else {
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ysrc = jit_load_reg(j, loc, ri->out_regs[s], 13);
            emit_vmovapd_rsp_store(j, nctmp_off + k * 32, ysrc);
        }
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ydst = jit_dst_reg(loc, s, 13);
            emit_vmovapd_rsp_load(j, ydst, nctmp_off + k * 32);
            jit_store_if_spill(j, loc, s, ydst);
        }
    }

    size_t jnz_brent_patch = 0, after_brent_ret = 0;
    if (use_brent) {
        jb_u8(j, 0x48); jb_u8(j, 0xFF); jb_u8(j, 0xC6);
        jb_u8(j, 0x48); jb_u8(j, 0x83); jb_u8(j, 0xFB); jb_u8(j, 16);
        jb_u8(j, 0x0F); jb_u8(j, 0x8C); size_t jl_skip_brent = j->len; jb_u32(j, 0);

        emit_vbroadcast_r9_d8(j, 14, 16);
        emit_vbroadcast_r9_d8(j, 15, 8);
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ys = jit_load_reg(j, loc, s, 13);
            if (snap_ymm[k] >= 0) emit_vsubpd(j, 13, ys, snap_ymm[k]);
            else vex_rsp_disp32(j, 13, ys, snap_off + k * 32, 1, 1, 0, 0x5C);
            emit_vandpd(j, 13, 13, 14);
            emit_vcmppd(j, 13, 13, 15, 2);
            emit_vmovmskpd(j, 13);
            if (k == 0) { jb_u8(j, 0x89); jb_u8(j, 0xC1); }
            else { jb_u8(j, 0x21); jb_u8(j, 0xC1); }
        }
        jb_u8(j, 0x44); jb_u8(j, 0x85); jb_u8(j, 0xE9);
        jb_u8(j, 0x0F); jb_u8(j, 0x85); jnz_brent_patch = j->len; jb_u32(j, 0);
        after_brent_ret = j->len;

        jb_patch32(j, jl_skip_brent, (int64_t)j->len - (int64_t)(jl_skip_brent + 4));

        jb_u8(j, 0x48); jb_u8(j, 0x39); jb_u8(j, 0xFE);
        jb_u8(j, 0x0F); jb_u8(j, 0x85); size_t jne_snap = j->len; jb_u32(j, 0);
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int ys = jit_load_reg(j, loc, s, 13);
            if (snap_ymm[k] >= 0) emit_vmovapd_rr(j, snap_ymm[k], ys);
            else emit_vmovapd_rsp_store(j, snap_off + k * 32, ys);
        }
        jb_u8(j, 0x48); jb_u8(j, 0xD1); jb_u8(j, 0xE7);
        jb_u8(j, 0x31); jb_u8(j, 0xF6);
        jb_patch32(j, jne_snap, (int64_t)j->len - (int64_t)(jne_snap + 4));
    }

    jb_u8(j, 0x48); jb_u8(j, 0xFF); jb_u8(j, 0xC3);
    jb_u8(j, 0x4C); jb_u8(j, 0x39); jb_u8(j, 0xC3);
    jb_u8(j, 0x0F); jb_u8(j, 0x82);
    jb_u32(j, (uint32_t)(int32_t)((int64_t)loop_top - (int64_t)(j->len + 4)));

    jb_u8(j, 0x45); jb_u8(j, 0x85); jb_u8(j, 0xED);
    jb_u8(j, 0x0F); jb_u8(j, 0x84); size_t jz_done = j->len; jb_u32(j, 0);
    for (int r = 0; r < ri->K; r++) if (loc[r] >= 0) emit_vmovapd_store(j, 14, r * 32, loc[r]);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xE7);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xF6);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xFA);
    jb_u8(j, 0x44); jb_u8(j, 0x89); jb_u8(j, 0xE9);
    jb_u8(j, 0x4D); jb_u8(j, 0x89); jb_u8(j, 0xC0); /* mov r8, r8 (r8 is repeat_count) */
    jb_u8(j, 0x48); jb_u8(j, 0xB8); jb_u64(j, (uint64_t)(uintptr_t)jit_handle_exit4);
    jb_u8(j, 0xFF); jb_u8(j, 0xD0);

    size_t l_done = j->len;
    jb_patch32(j, jz_done, (int64_t)l_done - (int64_t)(jz_done + 4));
    jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0xEC);
    jb_u8(j, 0x41); jb_u8(j, 0x5F); jb_u8(j, 0x41); jb_u8(j, 0x5E);
    jb_u8(j, 0x41); jb_u8(j, 0x5D); jb_u8(j, 0x41); jb_u8(j, 0x5C);
    jb_u8(j, 0x5D); jb_u8(j, 0x5B); jb_u8(j, 0xC3);

    jb_patch32(j, jnz_exit_patch, (int64_t)j->len - (int64_t)(jnz_exit_patch + 4));
    jb_u8(j, 0x89); jb_u8(j, 0xC1);
    jb_u8(j, 0xF7); jb_u8(j, 0xD1);
    jb_u8(j, 0x41); jb_u8(j, 0x21); jb_u8(j, 0xCD);
    /* If all lanes have now exited (r13d == 0), skip saving/restoring YMMs and brent regs */
    jb_u8(j, 0x45); jb_u8(j, 0x85); jb_u8(j, 0xED); /* test r13d, r13d */
    jb_u8(j, 0x0F); jb_u8(j, 0x84); size_t jz_skip_ysave = j->len; jb_u32(j, 0);
    for (int y = 0; y < max_ymm_used; y++) emit_vmovapd_rsp_store(j, ysave_off + y * 32, y);
    jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0x74); jb_u8(j, 0x24); jb_u8(j, 8);
    jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0x7C); jb_u8(j, 0x24); jb_u8(j, 16);
    jb_patch32(j, jz_skip_ysave, (int64_t)j->len - (int64_t)(jz_skip_ysave + 4));
    for (int r = 0; r < ri->K; r++) if (loc[r] >= 0) emit_vmovapd_store(j, 14, r * 32, loc[r]);
    jb_u8(j, 0x89); jb_u8(j, 0xC1);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xE7);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xF6);
    jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xFA);
    jb_u8(j, 0x49); jb_u8(j, 0x89); jb_u8(j, 0xD8); /* mov r8, rbx (it) */
    jb_u8(j, 0x48); jb_u8(j, 0xB8); jb_u64(j, (uint64_t)(uintptr_t)jit_handle_exit4);
    jb_u8(j, 0xFF); jb_u8(j, 0xD0);
    jb_u8(j, 0x45); jb_u8(j, 0x85); jb_u8(j, 0xED);
    jb_u8(j, 0x0F); jb_u8(j, 0x84); jb_u32(j, (uint32_t)(int32_t)((int64_t)l_done - (int64_t)(j->len + 4)));
    jb_u8(j, 0x48); jb_u8(j, 0x8B); jb_u8(j, 0x74); jb_u8(j, 0x24); jb_u8(j, 8);
    jb_u8(j, 0x48); jb_u8(j, 0x8B); jb_u8(j, 0x7C); jb_u8(j, 0x24); jb_u8(j, 16);
    jb_u8(j, 0x49); jb_u8(j, 0xB8); jb_u64(j, ri->repeat_count);
    jb_u8(j, 0x49); jb_u8(j, 0xB9); jb_u64(j, (uint64_t)(uintptr_t)&g_jit_consts);
    for (int y = 0; y < max_ymm_used; y++) emit_vmovapd_rsp_load(j, y, ysave_off + y * 32);
    emit_vxorpd(j, 12, 12, 12);
    jb_u8(j, 0xE9); jb_u32(j, (uint32_t)(int32_t)((int64_t)after_exit_ret - (int64_t)(j->len + 4)));

    if (use_brent) {
        jb_patch32(j, jnz_brent_patch, (int64_t)j->len - (int64_t)(jnz_brent_patch + 4));
        jb_u8(j, 0x44); jb_u8(j, 0x21); jb_u8(j, 0xE9);
        for (int y = 0; y < max_ymm_used; y++) emit_vmovapd_rsp_store(j, ysave_off + y * 32, y);
        for (int r = 0; r < ri->R + ri->n_consts; r++) if (loc[r] >= 0) emit_vmovapd_store(j, 14, r * 32, loc[r]);
        jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0x74); jb_u8(j, 0x24); jb_u8(j, 8);
        jb_u8(j, 0x48); jb_u8(j, 0x89); jb_u8(j, 0x7C); jb_u8(j, 0x24); jb_u8(j, 16);
        jb_u8(j, 0x45); jb_u8(j, 0xC1); jb_u8(j, 0xE5); jb_u8(j, 0x08);
        jb_u8(j, 0x44); jb_u8(j, 0x09); jb_u8(j, 0xE9);
        jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xE7);
        jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xF6);
        jb_u8(j, 0x4C); jb_u8(j, 0x89); jb_u8(j, 0xFA);
        jb_u8(j, 0x49); jb_u8(j, 0x89); jb_u8(j, 0xD8);
        jb_u8(j, 0x4C); jb_u8(j, 0x8B); jb_u8(j, 0x4C); jb_u8(j, 0x24); jb_u8(j, 8);
        jb_u8(j, 0x48); jb_u8(j, 0xB8); jb_u64(j, (uint64_t)(uintptr_t)jit_handle_brent4);
        jb_u8(j, 0xFF); jb_u8(j, 0xD0);
        jb_u8(j, 0x41); jb_u8(j, 0x89); jb_u8(j, 0xC5);
        jb_u8(j, 0x45); jb_u8(j, 0x85); jb_u8(j, 0xED);
        jb_u8(j, 0x0F); jb_u8(j, 0x84); jb_u32(j, (uint32_t)(int32_t)((int64_t)l_done - (int64_t)(j->len + 4)));
        jb_u8(j, 0x48); jb_u8(j, 0x8B); jb_u8(j, 0x74); jb_u8(j, 0x24); jb_u8(j, 8);
        jb_u8(j, 0x48); jb_u8(j, 0x8B); jb_u8(j, 0x7C); jb_u8(j, 0x24); jb_u8(j, 16);
        jb_u8(j, 0x49); jb_u8(j, 0xB8); jb_u64(j, ri->repeat_count);
        jb_u8(j, 0x49); jb_u8(j, 0xB9); jb_u64(j, (uint64_t)(uintptr_t)&g_jit_consts);
        for (int y = 0; y < max_ymm_used; y++) emit_vmovapd_rsp_load(j, y, ysave_off + y * 32);
        emit_vxorpd(j, 12, 12, 12);
        jb_u8(j, 0xE9); jb_u32(j, (uint32_t)(int32_t)((int64_t)after_brent_ret - (int64_t)(j->len + 4)));
    }

#ifdef _WIN32
    DWORD old_prot = 0;
    if (j->err || !VirtualProtect(code, cap, PAGE_EXECUTE_READ, &old_prot)) {
        VirtualFree(code, 0, MEM_RELEASE);
        return false;
    }
#else
    if (j->err || mprotect(code, cap, PROT_READ | PROT_EXEC) != 0) { munmap(code, cap); return false; }
#endif
    ri->jit_fn = (bp_jit_repeat4_fn)(uintptr_t)code;
    ri->jit_mem = code;
    ri->jit_size = cap;
    return true;
}
#elif BP_PS_HAVE_JIT_A64
static void jit_handle_exit2(const repeat_if_info *ri, const double (*reg2)[2], double (*out2)[2],
                             uint32_t exited, uint64_t it) {
    for (int l = 0; l < 2; l++) {
        if (exited & (1u << l)) {
            for (int j = 0; j < ri->K; j++) out2[j][l] = reg2[j][l];
            for (int c = 0; c < ri->n_cnt; c++) {
                int s = ri->cnt_slots[c];
                out2[s][l] = reg2[s][l] + (double)it * ri->cnt_deltas[c];
            }
        }
    }
}

static uint32_t jit_handle_brent2(const repeat_if_info *ri, const double (*reg2)[2], double (*out2)[2],
                                  uint32_t masks, uint64_t it, uint64_t brent_lam) {
    uint32_t bmask = masks & 0x3u;
    uint32_t active = (masks >> 8) & 0x3u;
    uint64_t rem = ri->repeat_count - 1ULL - it;
    uint64_t phase = rem % brent_lam;
    for (int l = 0; l < 2; l++) {
        if (!(bmask & (1u << l))) continue;
        double lreg[64];
        double next_nc[BP_PS_SLOT_MAX];
        for (int r = 0; r < ri->R + ri->n_consts; r++) lreg[r] = reg2[r][l];
        for (uint64_t p = 0; p < phase; p++) {
            exec_ir_range(ri->insns, 0, ri->n_insns, lreg);
            for (int j = 0; j < ri->n_nc; j++) {
                int s = ri->nc_slots[j];
                next_nc[s] = lreg[ri->out_regs[s]];
            }
            for (int j = 0; j < ri->n_nc; j++) {
                int s = ri->nc_slots[j];
                lreg[s] = next_nc[s];
            }
        }
        for (int j = 0; j < ri->n_cnt; j++) {
            int s = ri->cnt_slots[j];
            lreg[s] += (double)ri->repeat_count * ri->cnt_deltas[j];
        }
        for (int j = 0; j < ri->K; j++) out2[j][l] = lreg[j];
    }
    return active & ~bmask;
}

typedef struct {
    double one[2];
    double tol[2];
    uint64_t bits[2];
} jit_const_pool_a64;

static const _Alignas(16) jit_const_pool_a64 g_jit_consts_a64 = {
    { 1.0, 1.0 },
    { 1e-15, 1e-15 },
    { 1ULL, 2ULL }
};

typedef struct { uint32_t *buf; size_t len, cap; bool err; } a64_buf;

static void a64_emit(a64_buf *j, uint32_t insn) {
    if (j->err || j->len >= j->cap) { j->err = true; return; }
    j->buf[j->len++] = insn;
}
static void a64_patch_imm19(a64_buf *j, size_t idx, size_t target) {
    if (j->err || idx >= j->cap) { j->err = true; return; }
    int64_t d = (int64_t)target - (int64_t)idx;
    if (d < -262144 || d > 262143) { j->err = true; return; }
    j->buf[idx] |= ((uint32_t)(int32_t)d & 0x7FFFFu) << 5;
}
static void a64_patch_imm26(a64_buf *j, size_t idx, size_t target) {
    if (j->err || idx >= j->cap) { j->err = true; return; }
    int64_t d = (int64_t)target - (int64_t)idx;
    if (d < -33554432 || d > 33554431) { j->err = true; return; }
    j->buf[idx] |= ((uint32_t)(int32_t)d & 0x3FFFFFFu);
}

static void a64_mov_u64(a64_buf *j, int rd, uint64_t val) {
    a64_emit(j, 0xD2800000u | ((uint32_t)(val & 0xFFFFu) << 5) | (uint32_t)rd);
    if ((val >> 16) & 0xFFFFu)
        a64_emit(j, 0xF2A00000u | ((uint32_t)((val >> 16) & 0xFFFFu) << 5) | (uint32_t)rd);
    if ((val >> 32) & 0xFFFFu)
        a64_emit(j, 0xF2C00000u | ((uint32_t)((val >> 32) & 0xFFFFu) << 5) | (uint32_t)rd);
    if ((val >> 48) & 0xFFFFu)
        a64_emit(j, 0xF2E00000u | ((uint32_t)((val >> 48) & 0xFFFFu) << 5) | (uint32_t)rd);
}
static void a64_mov_x(a64_buf *j, int rd, int rm) { a64_emit(j, 0xAA0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd); }
static void a64_ldr_q(a64_buf *j, int qt, int xn, int byte_off) {
    if (byte_off < 0 || (byte_off & 15) != 0 || (byte_off >> 4) > 4095) { j->err = true; return; }
    a64_emit(j, 0x3DC00000u | ((((uint32_t)byte_off >> 4) & 0xFFFu) << 10) | ((uint32_t)xn << 5) | (uint32_t)qt);
}
static void a64_str_q(a64_buf *j, int qt, int xn, int byte_off) {
    if (byte_off < 0 || (byte_off & 15) != 0 || (byte_off >> 4) > 4095) { j->err = true; return; }
    a64_emit(j, 0x3D800000u | ((((uint32_t)byte_off >> 4) & 0xFFFu) << 10) | ((uint32_t)xn << 5) | (uint32_t)qt);
}
static void a64_stp_x(a64_buf *j, int t1, int t2, int xn, int byte_off) {
    if ((byte_off & 7) != 0 || (byte_off >> 3) < -64 || (byte_off >> 3) > 63) { j->err = true; return; }
    a64_emit(j, 0xA9000000u | ((((uint32_t)(byte_off >> 3)) & 0x7Fu) << 15) | ((uint32_t)t2 << 10) | ((uint32_t)xn << 5) | (uint32_t)t1);
}
static void a64_ldp_x(a64_buf *j, int t1, int t2, int xn, int byte_off) {
    if ((byte_off & 7) != 0 || (byte_off >> 3) < -64 || (byte_off >> 3) > 63) { j->err = true; return; }
    a64_emit(j, 0xA9400000u | ((((uint32_t)(byte_off >> 3)) & 0x7Fu) << 15) | ((uint32_t)t2 << 10) | ((uint32_t)xn << 5) | (uint32_t)t1);
}
static void a64_stp_q(a64_buf *j, int t1, int t2, int xn, int byte_off) {
    if ((byte_off & 15) != 0 || (byte_off >> 4) < -64 || (byte_off >> 4) > 63) { j->err = true; return; }
    a64_emit(j, 0xAD000000u | ((((uint32_t)(byte_off >> 4)) & 0x7Fu) << 15) | ((uint32_t)t2 << 10) | ((uint32_t)xn << 5) | (uint32_t)t1);
}
static void a64_ldp_q(a64_buf *j, int t1, int t2, int xn, int byte_off) {
    if ((byte_off & 15) != 0 || (byte_off >> 4) < -64 || (byte_off >> 4) > 63) { j->err = true; return; }
    a64_emit(j, 0xAD400000u | ((((uint32_t)(byte_off >> 4)) & 0x7Fu) << 15) | ((uint32_t)t2 << 10) | ((uint32_t)xn << 5) | (uint32_t)t1);
}
static void a64_fadd(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4E60D400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fsub(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4EE0D400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fmul(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x6E60DC00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fdiv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x6E60FC00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fneg(a64_buf *j, int d, int n)         { a64_emit(j, 0x6EE0F800u | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fabs(a64_buf *j, int d, int n)         { a64_emit(j, 0x4EE0F800u | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fsqrt(a64_buf *j, int d, int n)        { a64_emit(j, 0x6EE1F800u | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fmax(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4E60F400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fcmeq(a64_buf *j, int d, int n, int m) { a64_emit(j, 0x4E60E400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fcmge(a64_buf *j, int d, int n, int m) { a64_emit(j, 0x6E60E400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fcmgt(a64_buf *j, int d, int n, int m) { a64_emit(j, 0x6EE0E400u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_andv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4E201C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_bicv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4E601C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_orrv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x4EA01C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_eorv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x6E201C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_bslv(a64_buf *j, int d, int n, int m)  { a64_emit(j, 0x6E601C00u | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_vmov(a64_buf *j, int d, int n)         { if (d != n) a64_orrv(j, d, n, n); }
static void a64_addp_2d(a64_buf *j, int d, int n)      { a64_emit(j, 0x5EF1B800u | ((uint32_t)n << 5) | (uint32_t)d); }
static void a64_fmov_ws(a64_buf *j, int wd, int sn)    { a64_emit(j, 0x1E260000u | ((uint32_t)sn << 5) | (uint32_t)wd); }

static bool jit_op_supported_a64(ir_op op) {
    switch (op) {
        case IR_NEG: case IR_ABS: case IR_SQRT: case IR_ADD: case IR_SUB:
        case IR_MUL: case IR_DIV: case IR_EQ: case IR_LT: case IR_LNOT:
        case IR_LAND: case IR_LOR: case IR_LXOR: case IR_SELECT: case IR_FMA:
            return true;
        default: return false;
    }
}

static int a64_load_reg(a64_buf *j, const int *loc, int r, int scratch) {
    if (loc[r] >= 0) return loc[r];
    a64_ldr_q(j, scratch, 19, r * 16);
    return scratch;
}
static int a64_dst_reg(const int *loc, int r, int scratch) {
    return (loc[r] >= 0) ? loc[r] : scratch;
}
static void a64_store_if_spill(a64_buf *j, const int *loc, int r, int vreg) {
    if (loc[r] < 0) a64_str_q(j, vreg, 19, r * 16);
}

static void emit_ir_insn_a64(a64_buf *j, const ir_insn *in, const int *loc) {
    int vd = a64_dst_reg(loc, in->dst, 29);
    int va = a64_load_reg(j, loc, in->a, 29);
    int vb = 0;
    if (in->op >= IR_ADD && in->op != IR_LNOT) vb = a64_load_reg(j, loc, in->b, 30);
    switch (in->op) {
        case IR_ADD: a64_fadd(j, vd, va, vb); break;
        case IR_SUB: a64_fsub(j, vd, va, vb); break;
        case IR_MUL: a64_fmul(j, vd, va, vb); break;
        case IR_FMA: {
            int vc = a64_load_reg(j, loc, in->c, 31);
            a64_fmul(j, 29, va, vb);
            a64_fadd(j, vd, 29, vc);
            break;
        }
        case IR_DIV:
            a64_fdiv(j, 31, va, vb);
            a64_fcmeq(j, 30, vb, 26);
            a64_bicv(j, vd, 31, 30);
            break;
        case IR_NEG:  a64_fneg(j, vd, va); break;
        case IR_ABS:  a64_fabs(j, vd, va); break;
        case IR_SQRT:
            a64_fcmge(j, 30, va, 26);
            a64_fmax(j, 29, va, 26);
            a64_fsqrt(j, 29, 29);
            a64_andv(j, vd, 29, 30);
            break;
        case IR_LT:
            a64_fcmgt(j, 29, vb, va);
            a64_andv(j, vd, 29, 27);
            break;
        case IR_EQ:
            a64_fcmeq(j, 29, va, vb);
            a64_andv(j, vd, 29, 27);
            break;
        case IR_LNOT:
            a64_fcmeq(j, 29, va, 26);
            a64_andv(j, vd, 29, 27);
            break;
        case IR_LAND:
            a64_fcmeq(j, 29, va, 26);
            a64_fcmeq(j, 30, vb, 26);
            a64_orrv(j, 29, 29, 30);
            a64_bicv(j, vd, 27, 29);
            break;
        case IR_LOR:
            a64_fcmeq(j, 29, va, 26);
            a64_fcmeq(j, 30, vb, 26);
            a64_andv(j, 29, 29, 30);
            a64_bicv(j, vd, 27, 29);
            break;
        case IR_LXOR:
            a64_fcmeq(j, 29, va, 26);
            a64_fcmeq(j, 30, vb, 26);
            a64_eorv(j, 29, 29, 30);
            a64_andv(j, vd, 29, 27);
            break;
        case IR_SELECT: {
            int vc = a64_load_reg(j, loc, in->c, 31);
            a64_fcmeq(j, 29, va, 26); /* ~0 where a==0 (select c), 0 where a!=0 (select b) */
            a64_bslv(j, 29, vc, vb);
            a64_vmov(j, vd, 29);
            break;
        }
        default: break;
    }
    a64_store_if_spill(j, loc, in->dst, vd);
}

static bool jit_compile_repeat2_a64(repeat_if_info *ri) {
    if (ri->total_regs > 64 || ri->n_nc == 0 || ri->repeat_count == 0) return false;
    for (int i = 0; i < ri->n_insns; i++) if (!jit_op_supported_a64(ri->insns[i].op)) return false;

    int loc[64];
    for (int r = 0; r < 64; r++) loc[r] = -1;
    int first_use[64], last_use[64];
    bool live_loop[64] = {0};
    bool is_pure_cnt[64] = {0};
    for (int c = 0; c < ri->n_cnt; c++) is_pure_cnt[ri->cnt_slots[c]] = true;
    for (int r = 0; r < ri->total_regs; r++) { first_use[r] = 100000; last_use[r] = -1; }
    for (int r = 0; r < ri->R; r++) if (!is_pure_cnt[r]) live_loop[r] = true;
    for (int j = 0; j < ri->n_nc; j++) live_loop[ri->out_regs[ri->nc_slots[j]]] = true;
    for (int i = 0; i < ri->n_insns; i++) {
        const ir_insn *in = &ri->insns[i];
        int ops[4] = { in->dst, in->a, in->b, in->c };
        int nops = (in->op == IR_FMA || in->op == IR_SELECT) ? 4 : ((in->op >= IR_ADD && in->op != IR_LNOT) ? 3 : 2);
        for (int k = 0; k < nops; k++) {
            int r = ops[k];
            if (r < ri->R && is_pure_cnt[r]) live_loop[r] = true;
            if (r >= ri->R && r < ri->R + ri->n_consts) live_loop[r] = true;
            if (i < first_use[r]) first_use[r] = i;
            if (i > last_use[r]) last_use[r] = i;
        }
    }
    if (ri->cond_reg >= 0 && ri->n_cond_insns - 1 > last_use[ri->cond_reg]) last_use[ri->cond_reg] = ri->n_cond_insns - 1;
    for (int j = 0; j < ri->n_nc; j++) {
        int out_r = ri->out_regs[ri->nc_slots[j]];
        if (out_r >= 0 && out_r < ri->total_regs) last_use[out_r] = ri->n_insns;
    }

    /* v0..v24 available for IR regs + Brent snapshots (v25={1,2}, v26=0, v27=1, v28=1e-13, v29..v31 scratch) */
    bool use_brent = (ri->n_cnt > 0 && ri->repeat_count >= 64);
    int ir_v_cap = 25;
    if (use_brent) {
        int want_snap = ri->n_nc < 4 ? ri->n_nc : 4;
        ir_v_cap = 25 - want_snap;
    }

    int next_v = 0;
    for (int r = 0; r < ri->R + ri->n_consts && next_v < ir_v_cap; r++) if (live_loop[r]) loc[r] = next_v++;
    int reg_busy_until[25];
    for (int v = 0; v < 25; v++) reg_busy_until[v] = (v < next_v) ? 100000 : -1;
    for (int r = ri->R + ri->n_consts; r < ri->total_regs; r++) {
        if (last_use[r] < 0) continue;
        for (int v = next_v; v < ir_v_cap; v++) {
            if (reg_busy_until[v] < first_use[r]) { loc[r] = v; reg_busy_until[v] = last_use[r]; break; }
        }
    }
    int max_v_used = next_v;
    for (int r = 0; r < ri->total_regs; r++) if (loc[r] >= max_v_used) max_v_used = loc[r] + 1;

    int snap_v[BP_PS_SLOT_MAX];
    for (int k = 0; k < ri->n_nc; k++) snap_v[k] = -1;
    if (use_brent) {
        for (int k = 0; k < ri->n_nc; k++) {
            if (max_v_used < 25) snap_v[k] = max_v_used++;
        }
    }

    int qsave_off = 224;
    int snap_off = qsave_off + max_v_used * 16;
    int nctmp_off = snap_off + ri->n_nc * 16;
    int frame_bytes = (nctmp_off + ri->n_nc * 16 + 15) & ~15;
    if (frame_bytes > 4080) return false;

    size_t cap = ((size_t)ri->n_insns * 32u + 4096u + 4095u) & ~(size_t)4095u;
#ifdef __APPLE__
    void *code = mmap(NULL, cap, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *code = mmap(NULL, cap, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (code == MAP_FAILED) return false;

#ifdef __APPLE__
    pthread_jit_write_protect_np(0);
#endif
    a64_buf jb = { (uint32_t *)code, 0, cap / sizeof(uint32_t), false };
    a64_buf *j = &jb;

    /* Prologue: sub sp, sp, #frame_bytes; save x19..x30 and q8..q15 */
    a64_emit(j, 0xD1000000u | (((uint32_t)frame_bytes & 0xFFFu) << 10) | (31u << 5) | 31u);
    a64_stp_x(j, 19, 20, 31, 0);
    a64_stp_x(j, 21, 22, 31, 16);
    a64_stp_x(j, 23, 24, 31, 32);
    a64_stp_x(j, 25, 26, 31, 48);
    a64_stp_x(j, 27, 28, 31, 64);
    a64_stp_x(j, 29, 30, 31, 80);
    a64_stp_q(j, 8, 9, 31, 96);
    a64_stp_q(j, 10, 11, 31, 128);
    a64_stp_q(j, 12, 13, 31, 160);
    a64_stp_q(j, 14, 15, 31, 192);

    a64_mov_x(j, 19, 0); /* x19 = reg2 */
    a64_mov_x(j, 20, 1); /* x20 = out2 */
    a64_mov_x(j, 21, 2); /* x21 = ri */
    a64_mov_u64(j, 22, 0ULL); /* x22 = it */
    a64_mov_u64(j, 23, ri->repeat_count); /* x23 = rep */
    a64_mov_u64(j, 24, 3ULL); /* x24 = active (0x3) */
    a64_mov_u64(j, 27, (uint64_t)(uintptr_t)&g_jit_consts_a64);

    /* Load fixed SIMD constants */
    a64_ldr_q(j, 27, 27, 0);   /* v27 = {1.0, 1.0} */
    a64_ldr_q(j, 28, 27, 16);  /* v28 = {1e-13, 1e-13} */
    a64_ldr_q(j, 25, 27, 32);  /* v25 = {1ULL, 2ULL} */
    a64_eorv(j, 26, 26, 26);   /* v26 = {0.0, 0.0} */

    for (int r = 0; r < ri->R + ri->n_consts; r++) {
        if (loc[r] >= 0) a64_ldr_q(j, loc[r], 19, r * 16);
    }

    if (use_brent) {
        a64_mov_u64(j, 25, 1ULL); /* brent_power = 1 */
        a64_mov_u64(j, 26, 0ULL); /* brent_lam = 0 */
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vs = a64_load_reg(j, loc, s, 29);
            if (snap_v[k] >= 0) a64_vmov(j, snap_v[k], vs);
            else a64_str_q(j, vs, 31, snap_off + k * 16);
        }
    }

    bool nc_no_alias = true;
    for (int k = 0; k < ri->n_nc; k++) {
        int out_r = ri->out_regs[ri->nc_slots[k]];
        for (int m = 0; m < ri->n_nc; m++) {
            if (m != k && out_r == ri->nc_slots[m]) { nc_no_alias = false; break; }
        }
    }

    bool direct_cond_cmp = false;
    if (ri->n_cond_insns > 0) {
        const ir_insn *last_c = &ri->insns[ri->n_cond_insns - 1];
        if (last_c->dst == ri->cond_reg && (last_c->op == IR_LT || last_c->op == IR_EQ)) {
            bool used_in_body = false;
            for (int i = ri->n_cond_insns; i < ri->n_insns; i++) {
                if (ri->insns[i].a == ri->cond_reg || ri->insns[i].b == ri->cond_reg || ri->insns[i].c == ri->cond_reg) {
                    used_in_body = true; break;
                }
            }
            if (!used_in_body) direct_cond_cmp = true;
        }
    }

    size_t loop_top = j->len;
    int cond_emit_end = direct_cond_cmp ? (ri->n_cond_insns - 1) : ri->n_cond_insns;
    for (int i = 0; i < cond_emit_end; i++) emit_ir_insn_a64(j, &ri->insns[i], loc);

    if (direct_cond_cmp) {
        const ir_insn *lc = &ri->insns[ri->n_cond_insns - 1];
        int va = a64_load_reg(j, loc, lc->a, 29);
        int vb = a64_load_reg(j, loc, lc->b, 30);
        if (lc->op == IR_LT) a64_fcmgt(j, 29, vb, va); /* ~0 where a < b (continue) */
        else                 a64_fcmeq(j, 29, va, vb); /* ~0 where a == b (continue) */
        a64_bicv(j, 29, 25, 29); /* {1, 2} & ~continue = exited bitmask */
    } else {
        int vc = a64_load_reg(j, loc, ri->cond_reg, 29);
        a64_fcmeq(j, 29, vc, 26); /* ~0 where cond == 0 (exited) */
        a64_andv(j, 29, 29, 25);  /* {1, 2} & exited */
    }
    a64_addp_2d(j, 29, 29);
    a64_fmov_ws(j, 9, 29);                        /* w9 = raw_exited */
    a64_emit(j, 0x0A000000u | (9u << 16) | (24u << 5) | 10u); /* and w10, w24, w9 */
    size_t cbnz_exit_idx = j->len;
    a64_emit(j, 0x35000000u | 10u);               /* cbnz w10, slow_exit */
    size_t after_exit_ret = j->len;

    for (int i = ri->n_cond_insns; i < ri->n_insns; i++) emit_ir_insn_a64(j, &ri->insns[i], loc);

    if (nc_no_alias) {
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vsrc = a64_load_reg(j, loc, ri->out_regs[s], 29);
            int vdst = a64_dst_reg(loc, s, 29);
            a64_vmov(j, vdst, vsrc);
            a64_store_if_spill(j, loc, s, vdst);
        }
    } else {
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vsrc = a64_load_reg(j, loc, ri->out_regs[s], 29);
            a64_str_q(j, vsrc, 31, nctmp_off + k * 16);
        }
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vdst = a64_dst_reg(loc, s, 29);
            a64_ldr_q(j, vdst, 31, nctmp_off + k * 16);
            a64_store_if_spill(j, loc, s, vdst);
        }
    }

    size_t cbnz_brent_idx = 0, after_brent_ret = 0;
    if (use_brent) {
        a64_emit(j, 0x91000400u | (26u << 5) | 26u); /* add x26, x26, #1 */
        a64_emit(j, 0xF100001Fu | (16u << 10) | (22u << 5)); /* cmp x22, #16 */
        size_t blo_skip_brent = j->len;
        a64_emit(j, 0x54000003u); /* b.lo skip_brent */

        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vs = a64_load_reg(j, loc, s, 29);
            int vsnap = snap_v[k];
            if (vsnap < 0) { a64_ldr_q(j, 31, 31, snap_off + k * 16); vsnap = 31; }
            a64_fsub(j, 29, vs, vsnap);
            a64_fabs(j, 29, 29);
            a64_fcmge(j, 29, 28, 29); /* 1e-13 >= |diff| */
            if (k == 0) a64_vmov(j, 30, 29);
            else        a64_andv(j, 30, 30, 29);
        }
        a64_andv(j, 30, 30, 25);
        a64_addp_2d(j, 30, 30);
        a64_fmov_ws(j, 9, 30);
        a64_emit(j, 0x0A000000u | (9u << 16) | (24u << 5) | 10u); /* and w10, w24, w9 */
        cbnz_brent_idx = j->len;
        a64_emit(j, 0x35000000u | 10u); /* cbnz w10, slow_brent */
        after_brent_ret = j->len;

        a64_patch_imm19(j, blo_skip_brent, j->len);

        a64_emit(j, 0xEB00001Fu | (25u << 16) | (26u << 5)); /* cmp x26, x25 */
        size_t bne_snap = j->len;
        a64_emit(j, 0x54000001u); /* b.ne skip_snap */
        for (int k = 0; k < ri->n_nc; k++) {
            int s = ri->nc_slots[k];
            int vs = a64_load_reg(j, loc, s, 29);
            if (snap_v[k] >= 0) a64_vmov(j, snap_v[k], vs);
            else a64_str_q(j, vs, 31, snap_off + k * 16);
        }
        a64_emit(j, 0xD37FF800u | (25u << 5) | 25u); /* lsl x25, x25, #1 */
        a64_mov_u64(j, 26, 0ULL);                     /* brent_lam = 0 */
        a64_patch_imm19(j, bne_snap, j->len);
    }

    a64_emit(j, 0x91000400u | (22u << 5) | 22u);             /* add x22, x22, #1 */
    a64_emit(j, 0xEB00001Fu | (23u << 16) | (22u << 5));     /* cmp x22, x23 */
    size_t blo_loop = j->len;
    a64_emit(j, 0x54000003u);                                 /* b.lo loop_top */
    a64_patch_imm19(j, blo_loop, loop_top);

    /* Normal loop end: flush remaining active lanes */
    size_t cbz_done = j->len;
    a64_emit(j, 0x34000000u | 24u);                           /* cbz w24, l_done */
    for (int r = 0; r < ri->K; r++) if (loc[r] >= 0) a64_str_q(j, loc[r], 19, r * 16);
    a64_mov_x(j, 0, 21);
    a64_mov_x(j, 1, 19);
    a64_mov_x(j, 2, 20);
    a64_mov_x(j, 3, 24);
    a64_mov_x(j, 4, 23);
    a64_mov_u64(j, 9, (uint64_t)(uintptr_t)jit_handle_exit2);
    a64_emit(j, 0xD63F0000u | (9u << 5));                     /* blr x9 */

    size_t l_done = j->len;
    a64_patch_imm19(j, cbz_done, l_done);
    a64_ldp_q(j, 14, 15, 31, 192);
    a64_ldp_q(j, 12, 13, 31, 160);
    a64_ldp_q(j, 10, 11, 31, 128);
    a64_ldp_q(j, 8, 9, 31, 96);
    a64_ldp_x(j, 29, 30, 31, 80);
    a64_ldp_x(j, 27, 28, 31, 64);
    a64_ldp_x(j, 25, 26, 31, 48);
    a64_ldp_x(j, 23, 24, 31, 32);
    a64_ldp_x(j, 21, 22, 31, 16);
    a64_ldp_x(j, 19, 20, 31, 0);
    a64_emit(j, 0x91000000u | (((uint32_t)frame_bytes & 0xFFFu) << 10) | (31u << 5) | 31u);
    a64_emit(j, 0xD65F03C0u);                                 /* ret */

    /* Cold path: slow_exit (w10 = exited, w24 = active) */
    a64_patch_imm19(j, cbnz_exit_idx, j->len);
    a64_emit(j, 0x0A200000u | (10u << 16) | (24u << 5) | 24u); /* bic w24, w24, w10 */
    size_t cbz_skip_qsave = j->len;
    a64_emit(j, 0x34000000u | 24u); /* cbz w24, skip_qsave */
    for (int v = 0; v < max_v_used; v++) a64_str_q(j, v, 31, qsave_off + v * 16);
    a64_patch_imm19(j, cbz_skip_qsave, j->len);
    for (int r = 0; r < ri->K; r++) if (loc[r] >= 0) a64_str_q(j, loc[r], 19, r * 16);
    a64_mov_x(j, 0, 21);
    a64_mov_x(j, 1, 19);
    a64_mov_x(j, 2, 20);
    a64_mov_x(j, 3, 10);
    a64_mov_x(j, 4, 22);
    a64_mov_u64(j, 9, (uint64_t)(uintptr_t)jit_handle_exit2);
    a64_emit(j, 0xD63F0000u | (9u << 5));
    size_t cbz_exit_done = j->len;
    a64_emit(j, 0x34000000u | 24u);                           /* cbz w24, l_done */
    a64_patch_imm19(j, cbz_exit_done, l_done);
    for (int v = 0; v < max_v_used; v++) a64_ldr_q(j, v, 31, qsave_off + v * 16);
    a64_ldr_q(j, 27, 27, 0);
    a64_ldr_q(j, 28, 27, 16);
    a64_ldr_q(j, 25, 27, 32);
    a64_eorv(j, 26, 26, 26);
    size_t b_exit_ret = j->len;
    a64_emit(j, 0x14000000u);
    a64_patch_imm26(j, b_exit_ret, after_exit_ret);

    /* Cold path: slow_brent (w10 = bmask, w24 = active) */
    if (use_brent) {
        a64_patch_imm19(j, cbnz_brent_idx, j->len);
        for (int v = 0; v < max_v_used; v++) a64_str_q(j, v, 31, qsave_off + v * 16);
        for (int r = 0; r < ri->R + ri->n_consts; r++) if (loc[r] >= 0) a64_str_q(j, loc[r], 19, r * 16);
        a64_emit(j, 0x2A000000u | (24u << 16) | (8u << 10) | (10u << 5) | 10u); /* orr w10, w10, w24, lsl #8 */
        a64_mov_x(j, 0, 21);
        a64_mov_x(j, 1, 19);
        a64_mov_x(j, 2, 20);
        a64_mov_x(j, 3, 10);
        a64_mov_x(j, 4, 22);
        a64_mov_x(j, 5, 26);
        a64_mov_u64(j, 9, (uint64_t)(uintptr_t)jit_handle_brent2);
        a64_emit(j, 0xD63F0000u | (9u << 5));
        a64_mov_x(j, 24, 0);
        size_t cbz_brent_done = j->len;
        a64_emit(j, 0x34000000u | 24u);
        a64_patch_imm19(j, cbz_brent_done, l_done);
        for (int v = 0; v < max_v_used; v++) a64_ldr_q(j, v, 31, qsave_off + v * 16);
        a64_ldr_q(j, 27, 27, 0);
        a64_ldr_q(j, 28, 27, 16);
        a64_ldr_q(j, 25, 27, 32);
        a64_eorv(j, 26, 26, 26);
        size_t b_brent_ret = j->len;
        a64_emit(j, 0x14000000u);
        a64_patch_imm26(j, b_brent_ret, after_brent_ret);
    }

#ifdef __APPLE__
    pthread_jit_write_protect_np(1);
    if (j->err) { munmap(code, cap); return false; }
    sys_icache_invalidate(code, j->len * sizeof(uint32_t));
#else
    if (j->err || mprotect(code, cap, PROT_READ | PROT_EXEC) != 0) { munmap(code, cap); return false; }
    __builtin___clear_cache((char *)code, (char *)code + j->len * sizeof(uint32_t));
#endif
    ri->jit_fn = (bp_jit_repeat2_fn)(uintptr_t)code;
    ri->jit_mem = code;
    ri->jit_size = cap;
    return true;
}
#endif /* BP_PS_HAVE_JIT */

/* Vectorized 4-lane sin/cos in degrees using exact quadrant reduction (90 deg is exact
 * in IEEE-754) + degree-13/14 Taylor on [-pi/4, pi/4] (< 2e-14 max error). */
static inline v4d ps_trig_deg4(v4d deg, bool is_cos) {
#if defined(__aarch64__)
    double da[4];
    memcpy(da, &deg, sizeof(da));
    if (fabs(da[0]) < 1e9 && fabs(da[1]) < 1e9 && fabs(da[2]) < 1e9 && fabs(da[3]) < 1e9) {
        const float64x2_t vinv90 = vdupq_n_f64(1.0 / 90.0);
        const float64x2_t v90    = vdupq_n_f64(90.0);
        const float64x2_t vd2r   = vdupq_n_f64(BP_PS_DEG_TO_RAD);
        const float64x2_t v1     = vdupq_n_f64(1.0);
        const float64x2_t s1 = vdupq_n_f64(-1.0 / 6.0);
        const float64x2_t s2 = vdupq_n_f64( 1.0 / 120.0);
        const float64x2_t s3 = vdupq_n_f64(-1.0 / 5040.0);
        const float64x2_t s4 = vdupq_n_f64( 1.0 / 362880.0);
        const float64x2_t s5 = vdupq_n_f64(-1.0 / 39916800.0);
        const float64x2_t s6 = vdupq_n_f64( 1.0 / 6227020800.0);
        const float64x2_t c1 = vdupq_n_f64(-0.5);
        const float64x2_t c2 = vdupq_n_f64( 1.0 / 24.0);
        const float64x2_t c3 = vdupq_n_f64(-1.0 / 720.0);
        const float64x2_t c4 = vdupq_n_f64( 1.0 / 40320.0);
        const float64x2_t c5 = vdupq_n_f64(-1.0 / 3628800.0);
        const float64x2_t c6 = vdupq_n_f64( 1.0 / 479001600.0);
        const float64x2_t c7 = vdupq_n_f64(-1.0 / 87178291200.0);
        const int64x2_t vaddq = vdupq_n_s64(is_cos ? 1 : 0);
        const uint64x2_t vmask1 = vdupq_n_u64(1ULL);
        const uint64x2_t vmask2 = vdupq_n_u64(2ULL);
        double out[4];
        for (int p = 0; p < 4; p += 2) {
            float64x2_t d = vld1q_f64(da + p);
            float64x2_t q = vrndnq_f64(vmulq_f64(d, vinv90));
            float64x2_t r = vmulq_f64(vfmsq_f64(d, q, v90), vd2r);
            float64x2_t u = vmulq_f64(r, r);
            float64x2_t sr = vfmaq_f64(s5, u, s6);
            sr = vfmaq_f64(s4, u, sr);
            sr = vfmaq_f64(s3, u, sr);
            sr = vfmaq_f64(s2, u, sr);
            sr = vfmaq_f64(s1, u, sr);
            sr = vmulq_f64(r, vfmaq_f64(v1, u, sr));
            float64x2_t cr = vfmaq_f64(c6, u, c7);
            cr = vfmaq_f64(c5, u, cr);
            cr = vfmaq_f64(c4, u, cr);
            cr = vfmaq_f64(c3, u, cr);
            cr = vfmaq_f64(c2, u, cr);
            cr = vfmaq_f64(c1, u, cr);
            cr = vfmaq_f64(v1, u, cr);
            int64x2_t qi = vaddq_s64(vcvtq_s64_f64(q), vaddq);
            uint64x2_t qu = vreinterpretq_u64_s64(qi);
            uint64x2_t odd = vtstq_u64(qu, vmask1);
            float64x2_t res = vbslq_f64(odd, cr, sr);
            uint64x2_t neg = vshlq_n_u64(vandq_u64(qu, vmask2), 62);
            res = vreinterpretq_f64_u64(veorq_u64(vreinterpretq_u64_f64(res), neg));
            vst1q_f64(out + p, res);
        }
        v4d vout;
        memcpy(&vout, out, sizeof(vout));
        return vout;
    }
#endif
    v4d vout;
    for (int l = 0; l < 4; l++)
        vout[l] = is_cos ? cos(deg[l] * BP_PS_DEG_TO_RAD) : sin(deg[l] * BP_PS_DEG_TO_RAD);
    return vout;
}

__attribute__((noinline))
static void exec_ir4_slow_val(ir_op op, const v4d *ap, const v4d *bp, v4d *out) {
    const v4d a = *ap;
    const v4d b = *bp;
    v4d d = {0, 0, 0, 0};
    switch (op) {
        case IR_SIN:      d = ps_trig_deg4(a, false); break;
        case IR_COS:      d = ps_trig_deg4(a, true); break;
        case IR_EXP:      for (int l = 0; l < 4; l++) d[l] = pow(a[l], b[l]); break;
        case IR_LN:       for (int l = 0; l < 4; l++) d[l] = (a[l] > 0.0) ? log(a[l]) : 0.0; break;
        case IR_LOG:      for (int l = 0; l < 4; l++) d[l] = (a[l] > 0.0) ? log10(a[l]) : 0.0; break;
        case IR_FLOOR:    for (int l = 0; l < 4; l++) d[l] = floor(a[l]); break;
        case IR_CEIL:     for (int l = 0; l < 4; l++) d[l] = ceil(a[l]); break;
        case IR_ROUND:    for (int l = 0; l < 4; l++) d[l] = ps_round_val(a[l]); break;
        case IR_TRUNC:    for (int l = 0; l < 4; l++) d[l] = trunc(a[l]); break;
        case IR_CVI:      for (int l = 0; l < 4; l++) d[l] = (double)(int64_t)a[l]; break;
        case IR_IDIV:     for (int l = 0; l < 4; l++) { int64_t d0 = (int64_t)b[l]; d[l] = d0 ? (double)((int64_t)a[l] / d0) : 0.0; } break;
        case IR_MOD:      for (int l = 0; l < 4; l++) { int64_t d0 = (int64_t)b[l]; d[l] = d0 ? (double)((int64_t)a[l] % d0) : 0.0; } break;
        case IR_ATAN:     for (int l = 0; l < 4; l++) d[l] = ps_atan_deg(a[l], b[l]); break;
        case IR_BNOT:     for (int l = 0; l < 4; l++) d[l] = (double)(~(int32_t)a[l]); break;
        case IR_BAND:     for (int l = 0; l < 4; l++) d[l] = (double)((int32_t)a[l] & (int32_t)b[l]); break;
        case IR_BOR:      for (int l = 0; l < 4; l++) d[l] = (double)((int32_t)a[l] | (int32_t)b[l]); break;
        case IR_BXOR:     for (int l = 0; l < 4; l++) d[l] = (double)((int32_t)a[l] ^ (int32_t)b[l]); break;
        case IR_BITSHIFT: for (int l = 0; l < 4; l++) d[l] = ps_bitshift_val(a[l], b[l]); break;
        default: break;
    }
    *out = d;
}

static inline void exec_ir4_range(const ir_insn * restrict insns, int start, int end, v4d * restrict reg) {
    for (int i = start; i < end; i++) {
        const ir_insn in = insns[i];
        v4d a = reg[in.a];
        v4d b = reg[in.b];
        switch (in.op) {
            case IR_NEG:    reg[in.dst] = -a; break;
            case IR_ABS:    for (int l = 0; l < 4; l++) reg[in.dst][l] = fabs(a[l]); break;
            case IR_SQRT:   for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] >= 0.0) ? sqrt(a[l]) : 0.0; break;
            case IR_ADD:    reg[in.dst] = a + b; break;
            case IR_SUB:    reg[in.dst] = a - b; break;
            case IR_MUL:    reg[in.dst] = a * b; break;
            case IR_FMA:    reg[in.dst] = a * b + reg[in.c]; break;
            case IR_DIV:    for (int l = 0; l < 4; l++) reg[in.dst][l] = (b[l] != 0.0) ? (a[l] / b[l]) : 0.0; break;
            case IR_EQ:     for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] == b[l]) ? 1.0 : 0.0; break;
            case IR_LT:     for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] < b[l]) ? 1.0 : 0.0; break;
            case IR_LNOT:   for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] == 0.0) ? 1.0 : 0.0; break;
            case IR_LAND:   for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] != 0.0 && b[l] != 0.0) ? 1.0 : 0.0; break;
            case IR_LOR:    for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] != 0.0 || b[l] != 0.0) ? 1.0 : 0.0; break;
            case IR_LXOR:   for (int l = 0; l < 4; l++) reg[in.dst][l] = ((a[l] != 0.0) != (b[l] != 0.0)) ? 1.0 : 0.0; break;
            case IR_SELECT: {
                v4d c = reg[in.c];
                for (int l = 0; l < 4; l++) reg[in.dst][l] = (a[l] != 0.0) ? b[l] : c[l];
                break;
            }
            default:        exec_ir4_slow_val(in.op, &a, &b, &reg[in.dst]); break;
        }
    }
}

static void exec_repeat_if4(const repeat_if_info *ri, v4d *stack4, uint8_t (*is_bool4)[4], int sp, bool xy_dead) {
    if (sp < ri->R) return;
    if (escape_shape(ri)) { exec_escape4(ri, stack4, is_bool4, sp, xy_dead); return; }
    int base = sp - 1;
    if (ri->total_regs > 64) {
        for (int l = 0; l < 4; l++) {
            double ls[BP_PS_STACK_MAX];
            uint8_t lb[BP_PS_STACK_MAX];
            for (int k = 0; k < sp; k++) { ls[k] = stack4[k][l]; lb[k] = is_bool4[k][l]; }
            exec_repeat_if(ri, ls, lb, sp);
            for (int j = 0; j < ri->K; j++) {
                stack4[base - j][l] = ls[base - j];
                is_bool4[base - j][l] = lb[base - j];
            }
        }
        return;
    }

    _Alignas(32) v4d reg[64];
    _Alignas(32) v4d out_slots[BP_PS_SLOT_MAX];
    for (int j = 0; j < ri->R; j++) reg[j] = stack4[base - j];
    for (int j = 0; j < ri->n_consts; j++) {
        double c = ri->consts[j];
        reg[ri->R + j] = (v4d){c, c, c, c};
    }

#if BP_PS_HAVE_JIT_X64
    if (ri->jit_fn) {
        ri->jit_fn(reg, out_slots, ri);
        for (int j = 0; j < ri->K; j++) {
            stack4[base - j] = out_slots[j];
            uint8_t b = ri->out_is_bool[j] ? 1 : 0;
            for (int l = 0; l < 4; l++) is_bool4[base - j][l] = b;
        }
        return;
    }
#elif BP_PS_HAVE_JIT_A64
    if (ri->jit_fn) {
        _Alignas(16) double reg2[64][2];
        _Alignas(16) double out2[BP_PS_SLOT_MAX][2];
        for (int half = 0; half < 2; half++) {
            int l0 = half * 2;
            for (int r = 0; r < ri->R + ri->n_consts; r++) {
                reg2[r][0] = reg[r][l0];
                reg2[r][1] = reg[r][l0 + 1];
            }
            ri->jit_fn(reg2, out2, ri);
            for (int j = 0; j < ri->K; j++) {
                stack4[base - j][l0]     = out2[j][0];
                stack4[base - j][l0 + 1] = out2[j][1];
            }
        }
        for (int j = 0; j < ri->K; j++) {
            uint8_t b = ri->out_is_bool[j] ? 1 : 0;
            for (int l = 0; l < 4; l++) is_bool4[base - j][l] = b;
        }
        return;
    }
#endif

    bool use_brent = (ri->n_cnt > 0 && ri->repeat_count >= 64);
    v4d snap[BP_PS_SLOT_MAX];
    if (use_brent) {
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            snap[s] = reg[s];
        }
    }
    uint64_t brent_power = 1, brent_lam = 0;
    uint64_t rep = ri->repeat_count;
    unsigned active = 0xFu;
    v4d next_nc[BP_PS_SLOT_MAX];

    for (uint64_t it = 0; it < rep; it++) {
        exec_ir4_range(ri->insns, 0, ri->n_cond_insns, reg);
        unsigned cmask = 0;
        for (int l = 0; l < 4; l++) if (reg[ri->cond_reg][l] != 0.0) cmask |= (1u << l);
        unsigned exited = active & ~cmask;
        if (exited) {
            for (int l = 0; l < 4; l++) {
                if (exited & (1u << l)) {
                    for (int j = 0; j < ri->K; j++) out_slots[j][l] = reg[j][l];
                }
            }
            active &= cmask;
            if (!active) break;
        }
        if (ri->n_nc == 0) {
            uint64_t rem = rep - it;
            for (int j = 0; j < ri->n_cnt; j++) {
                double d = (double)rem * ri->cnt_deltas[j];
                reg[ri->cnt_slots[j]] += (v4d){d, d, d, d};
            }
            for (int l = 0; l < 4; l++) {
                if (active & (1u << l)) {
                    for (int j = 0; j < ri->K; j++) out_slots[j][l] = reg[j][l];
                }
            }
            active = 0;
            break;
        }
        exec_ir4_range(ri->insns, ri->n_cond_insns, ri->n_insns, reg);
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            next_nc[s] = reg[ri->out_regs[s]];
        }
        for (int j = 0; j < ri->n_nc; j++) {
            int s = ri->nc_slots[j];
            reg[s] = next_nc[s];
        }
        for (int j = 0; j < ri->n_cnt; j++) {
            double d = ri->cnt_deltas[j];
            reg[ri->cnt_slots[j]] += (v4d){d, d, d, d};
        }
        if (use_brent) {
            brent_lam++;
            if (it >= 16) {
                unsigned bmask = active;
                for (int j = 0; j < ri->n_nc; j++) {
                    int s = ri->nc_slots[j];
                    v4d diff = reg[s] - snap[s];
                    for (int l = 0; l < 4; l++) {
                        if ((bmask & (1u << l)) && fabs(diff[l]) > 1e-15) bmask &= ~(1u << l);
                    }
                    if (!bmask) break;
                }
                if (bmask) {
                    uint64_t rem = rep - 1ULL - it;
                    uint64_t phase = rem % brent_lam;
                    for (int l = 0; l < 4; l++) {
                        if (!(bmask & (1u << l))) continue;
                        double lreg[64];
                        double lnnc[BP_PS_SLOT_MAX];
                        for (int r = 0; r < ri->R + ri->n_consts; r++) lreg[r] = reg[r][l];
                        for (uint64_t p = 0; p < phase; p++) {
                            exec_ir_range(ri->insns, 0, ri->n_insns, lreg);
                            for (int j = 0; j < ri->n_nc; j++) {
                                int s = ri->nc_slots[j];
                                lnnc[s] = lreg[ri->out_regs[s]];
                            }
                            for (int j = 0; j < ri->n_nc; j++) {
                                int s = ri->nc_slots[j];
                                lreg[s] = lnnc[s];
                            }
                        }
                        for (int j = 0; j < ri->n_cnt; j++) {
                            lreg[ri->cnt_slots[j]] += (double)rem * ri->cnt_deltas[j];
                        }
                        for (int j = 0; j < ri->K; j++) out_slots[j][l] = lreg[j];
                    }
                    active &= ~bmask;
                    if (!active) break;
                }
            }
            if (brent_lam == brent_power) {
                for (int j = 0; j < ri->n_nc; j++) {
                    int s = ri->nc_slots[j];
                    snap[s] = reg[s];
                }
                brent_power *= 2;
                brent_lam = 0;
            }
        }
    }
    if (active) {
        for (int l = 0; l < 4; l++) {
            if (active & (1u << l)) {
                for (int j = 0; j < ri->K; j++) out_slots[j][l] = reg[j][l];
            }
        }
    }
    for (int j = 0; j < ri->K; j++) {
        stack4[base - j] = out_slots[j];
        uint8_t b = ri->out_is_bool[j] ? 1 : 0;
        for (int l = 0; l < 4; l++) is_bool4[base - j][l] = b;
    }
}

static void ps_prog_finish_lanes(const bp_ps_prog *prog, const int pc_lane[4], int stop_pc,
                                 v4d *stack4, uint8_t (*is_bool4)[4], int *sp_io,
                                 double out4[][4], int n_out) {
    int sp = *sp_io;
    int out_sp = sp;
    for (int l = 0; l < 4; l++) {
        double ls[BP_PS_STACK_MAX];
        uint8_t lb[BP_PS_STACK_MAX];
        double lout[32];
        double *optr = (out4 && n_out > 0) ? ((n_out <= 32) ? lout : (double *)calloc((size_t)n_out, sizeof(double))) : NULL;
        for (int k = 0; k < sp; k++) {
            ls[k] = stack4[k][l];
            lb[k] = is_bool4[k][l];
        }
        int lsp = sp;
        ps_prog_exec_impl(prog, pc_lane[l], stop_pc, ls, lb, &lsp, optr, optr ? n_out : 0);
        if (out4 && n_out > 0) {
            for (int i = 0; i < n_out; i++) out4[i][l] = optr[i];
            if (optr != lout) free(optr);
        } else {
            if (l == 0) out_sp = lsp;
            else if (lsp != out_sp) out_sp = -1;
            for (int k = 0; k < lsp && k < BP_PS_STACK_MAX; k++) {
                stack4[k][l] = ls[k];
                is_bool4[k][l] = lb[k];
            }
        }
    }
    *sp_io = out_sp;
}

static void ps_prog_exec4_range(const bp_ps_prog *prog, int start_pc, int stop_pc,
                                v4d stack4[BP_PS_STACK_MAX], uint8_t is_bool4[BP_PS_STACK_MAX][4],
                                int *sp_io, double out4[][4], int n_out) {
    int sp = *sp_io;
    int pc = start_pc;
    int len = stop_pc;
    const bc_insn *code = prog->code;

    while (pc < len) {
        const bc_insn *bi = &code[pc++];
        switch (bi->kind) {
            case BC_PUSH_NUM:
                if (sp < BP_PS_STACK_MAX) {
                    double v = bi->u.num;
                    stack4[sp] = (v4d){v, v, v, v};
                    is_bool4[sp][0] = is_bool4[sp][1] = is_bool4[sp][2] = is_bool4[sp][3] = 0;
                    sp++;
                }
                break;
            case BC_PUSH_BOOL:
                if (sp < BP_PS_STACK_MAX) {
                    double v = bi->u.bval ? 1.0 : 0.0;
                    stack4[sp] = (v4d){v, v, v, v};
                    is_bool4[sp][0] = is_bool4[sp][1] = is_bool4[sp][2] = is_bool4[sp][3] = 1;
                    sp++;
                }
                break;
            case BC_JZ:
                if (sp > 0) {
                    v4d cond = stack4[--sp];
                    unsigned tmask = 0;
                    for (int l = 0; l < 4; l++) if (cond[l] != 0.0) tmask |= (1u << l);
                    if (tmask == 0xFu) {
                        /* all true */
                    } else if (tmask == 0u) {
                        pc = bi->u.target;
                    } else {
                        int pcs[4];
                        for (int l = 0; l < 4; l++) pcs[l] = (tmask & (1u << l)) ? pc : bi->u.target;
                        ps_prog_finish_lanes(prog, pcs, len, stack4, is_bool4, &sp, out4, n_out); *sp_io = sp;
                        return;
                    }
                }
                break;
            case BC_JMP:
                pc = bi->u.target;
                break;
            case BC_REPEAT_PAIR: {
                const repeat_if_info *a = &prog->repeats[bi->u.repeat_idx];
                if (sp < a->R) break;
#if defined(__aarch64__)
                if (a->repeat_count > 0 && a->K == 3 && a->cnt_slots[0] == 2 && a[1].R == 2 && a[1].K == 2 && a->R == 5) {
                    int qkind = __atomic_load_n(&((repeat_if_info *)a)->pair_qkind, __ATOMIC_RELAXED);
                    if (qkind == 0) {
                        int computed = pair_quadratic(a);
                        qkind = computed > 0 ? computed : -1;
                        __atomic_store_n(&((repeat_if_info *)a)->pair_qkind, qkind, __ATOMIC_RELAXED);
                    }
                    if (qkind > 0) {
                        exec_pair_quad4(a, stack4, is_bool4, sp, qkind);
                        break;
                    }
                }
#endif
                for (int l = 0; l < 4; l++) {
                    double v[BP_PS_SLOT_MAX];
                    for (int i = 0; i < a->R; i++) v[i] = stack4[sp-a->R+i][l];
                    int written = exec_pair(a, v, NULL, a->R);
                    for (int i = 0; i < written; i++) {
                        stack4[sp-1-i][l] = v[a->R-1-i];
                        is_bool4[sp-1-i][l] = 0;
                    }
                }
                break;
            }
            case BC_REPEAT_IF: {
                bool xy_dead = (pc + 1 < len &&
                                code[pc].kind == BC_OP && code[pc].u.op == PS_OP_POP &&
                                code[pc + 1].kind == BC_OP && code[pc + 1].u.op == PS_OP_POP);
                exec_repeat_if4(&prog->repeats[bi->u.repeat_idx], stack4, is_bool4, sp, xy_dead);
                break;
            }
            case BC_ADD_K:
                if (sp >= 1) {
                    double k = bi->u.num;
                    stack4[sp - 1] += (v4d){k, k, k, k};
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_SUB_K:
                if (sp >= 1) {
                    double k = bi->u.num;
                    stack4[sp - 1] -= (v4d){k, k, k, k};
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_RSUB_K:
                if (sp >= 1) {
                    double k = bi->u.num;
                    stack4[sp - 1] = (v4d){k, k, k, k} - stack4[sp - 1];
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_MUL_K:
                if (sp >= 1) {
                    double k = bi->u.num;
                    stack4[sp - 1] *= (v4d){k, k, k, k};
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_DIV_K:
                if (sp >= 1) {
                    double k = bi->u.num;
                    stack4[sp - 1] /= (v4d){k, k, k, k};
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_DUP_MUL:
                if (sp >= 1) {
                    stack4[sp - 1] *= stack4[sp - 1];
                    is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                }
                break;
            case BC_INDEX_K: {
                int idx = bi->u.target;
                if (idx >= 0 && idx < sp && sp < BP_PS_STACK_MAX) {
                    stack4[sp] = stack4[sp - 1 - idx];
                    memcpy(is_bool4[sp], is_bool4[sp - 1 - idx], 4);
                    sp++;
                }
                break;
            }
            case BC_COPY_K: {
                int n = bi->u.target;
                if (n > 0 && n <= sp && sp + n <= BP_PS_STACK_MAX) {
                    for (int k = 0; k < n; k++) {
                        stack4[sp + k] = stack4[sp - n + k];
                        memcpy(is_bool4[sp + k], is_bool4[sp - n + k], 4);
                    }
                    sp += n;
                }
                break;
            }
            case BC_ROLL_K: {
                int n = bi->u.target >> 8;
                int k = bi->u.target & 0xFF;
                if (n > 1 && n <= sp && k != 0) {
                    v4d tmp[64];
                    uint8_t tmpb[64][4];
                    int start = sp - n;
                    for (int p = 0; p < n; p++) {
                        int dst = p + k;
                        if (dst >= n) dst -= n;
                        tmp[dst] = stack4[start + p];
                        memcpy(tmpb[dst], is_bool4[start + p], 4);
                    }
                    memcpy(stack4 + start, tmp, (size_t)n * sizeof(v4d));
                    memcpy(is_bool4 + start, tmpb, (size_t)n * 4u);
                }
                break;
            }
            case BC_LT_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] < k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_LE_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] <= k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_GT_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] > k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_GE_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] >= k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_EQ_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] == k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_NE_K:
                if (sp >= 1) { double k = bi->u.num; for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (stack4[sp - 1][l] != k) ? 1.0 : 0.0; is_bool4[sp - 1][l] = 1; } }
                break;
            case BC_JZ_LT_K:
            case BC_JZ_LE_K:
            case BC_JZ_GT_K:
            case BC_JZ_GE_K:
                if (sp >= 1) {
                    v4d val = stack4[--sp];
                    double k = bi->u.num;
                    unsigned tmask = 0;
                    if (bi->kind == BC_JZ_LT_K) {
                        for (int l = 0; l < 4; l++) if (val[l] < k) tmask |= (1u << l);
                    } else if (bi->kind == BC_JZ_LE_K) {
                        for (int l = 0; l < 4; l++) if (val[l] <= k) tmask |= (1u << l);
                    } else if (bi->kind == BC_JZ_GT_K) {
                        for (int l = 0; l < 4; l++) if (val[l] > k) tmask |= (1u << l);
                    } else {
                        for (int l = 0; l < 4; l++) if (val[l] >= k) tmask |= (1u << l);
                    }
                    if (tmask == 0xFu) {
                        /* all true */
                    } else if (tmask == 0u) {
                        pc = bi->aux;
                    } else {
                        int pcs[4];
                        for (int l = 0; l < 4; l++) pcs[l] = (tmask & (1u << l)) ? pc : bi->aux;
                        ps_prog_finish_lanes(prog, pcs, len, stack4, is_bool4, &sp, out4, n_out); *sp_io = sp;
                        return;
                    }
                }
                break;
            case BC_OP:
                switch (bi->u.op) {
                    case PS_OP_ABS:
                        if (sp >= 1) {
                            for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = fabs(stack4[sp - 1][l]); is_bool4[sp - 1][l] = 0; }
                        }
                        break;
                    case PS_OP_ADD:
                        if (sp >= 2) {
                            stack4[sp - 2] += stack4[sp - 1];
                            is_bool4[sp - 2][0] = is_bool4[sp - 2][1] = is_bool4[sp - 2][2] = is_bool4[sp - 2][3] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_ATAN:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = ps_atan_deg(stack4[sp - 2][l], stack4[sp - 1][l]); is_bool4[sp - 2][l] = 0; }
                            sp--;
                        }
                        break;
                    case PS_OP_CEILING:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = ceil(stack4[sp - 1][l]); is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_COS:
                        if (sp >= 1) { stack4[sp - 1] = ps_trig_deg4(stack4[sp - 1], true); is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0; }
                        break;
                    case PS_OP_CVI:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = (double)(int64_t)stack4[sp - 1][l]; is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_CVR:
                        if (sp >= 1) { is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0; }
                        break;
                    case PS_OP_DIV:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                double d = stack4[sp - 1][l];
                                stack4[sp - 2][l] = (d != 0.0) ? (stack4[sp - 2][l] / d) : 0.0;
                                is_bool4[sp - 2][l] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_EXP:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = pow(stack4[sp - 2][l], stack4[sp - 1][l]); is_bool4[sp - 2][l] = 0; }
                            sp--;
                        }
                        break;
                    case PS_OP_FLOOR:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = floor(stack4[sp - 1][l]); is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_IDIV:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                int64_t d = (int64_t)stack4[sp - 1][l];
                                stack4[sp - 2][l] = d ? (double)((int64_t)stack4[sp - 2][l] / d) : 0.0;
                                is_bool4[sp - 2][l] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_LN:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { double a = stack4[sp - 1][l]; stack4[sp - 1][l] = (a > 0.0) ? log(a) : 0.0; is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_LOG:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { double a = stack4[sp - 1][l]; stack4[sp - 1][l] = (a > 0.0) ? log10(a) : 0.0; is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_MOD:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                int64_t d = (int64_t)stack4[sp - 1][l];
                                stack4[sp - 2][l] = d ? (double)((int64_t)stack4[sp - 2][l] % d) : 0.0;
                                is_bool4[sp - 2][l] = 0;
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_MUL:
                        if (sp >= 2) {
                            stack4[sp - 2] *= stack4[sp - 1];
                            is_bool4[sp - 2][0] = is_bool4[sp - 2][1] = is_bool4[sp - 2][2] = is_bool4[sp - 2][3] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_NEG:
                        if (sp >= 1) {
                            stack4[sp - 1] = -stack4[sp - 1];
                            is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0;
                        }
                        break;
                    case PS_OP_ROUND:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = ps_round_val(stack4[sp - 1][l]); is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_SIN:
                        if (sp >= 1) { stack4[sp - 1] = ps_trig_deg4(stack4[sp - 1], false); is_bool4[sp - 1][0] = is_bool4[sp - 1][1] = is_bool4[sp - 1][2] = is_bool4[sp - 1][3] = 0; }
                        break;
                    case PS_OP_SQRT:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { double a = stack4[sp - 1][l]; stack4[sp - 1][l] = (a >= 0.0) ? sqrt(a) : 0.0; is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_SUB:
                        if (sp >= 2) {
                            stack4[sp - 2] -= stack4[sp - 1];
                            is_bool4[sp - 2][0] = is_bool4[sp - 2][1] = is_bool4[sp - 2][2] = is_bool4[sp - 2][3] = 0;
                            sp--;
                        }
                        break;
                    case PS_OP_TRUNCATE:
                        if (sp >= 1) { for (int l = 0; l < 4; l++) { stack4[sp - 1][l] = trunc(stack4[sp - 1][l]); is_bool4[sp - 1][l] = 0; } }
                        break;
                    case PS_OP_AND:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                if (is_bool4[sp - 2][l] && is_bool4[sp - 1][l]) {
                                    stack4[sp - 2][l] = (stack4[sp - 2][l] != 0.0 && stack4[sp - 1][l] != 0.0) ? 1.0 : 0.0;
                                    is_bool4[sp - 2][l] = 1;
                                } else {
                                    stack4[sp - 2][l] = (double)((int32_t)stack4[sp - 2][l] & (int32_t)stack4[sp - 1][l]);
                                    is_bool4[sp - 2][l] = 0;
                                }
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_OR:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                if (is_bool4[sp - 2][l] && is_bool4[sp - 1][l]) {
                                    stack4[sp - 2][l] = (stack4[sp - 2][l] != 0.0 || stack4[sp - 1][l] != 0.0) ? 1.0 : 0.0;
                                    is_bool4[sp - 2][l] = 1;
                                } else {
                                    stack4[sp - 2][l] = (double)((int32_t)stack4[sp - 2][l] | (int32_t)stack4[sp - 1][l]);
                                    is_bool4[sp - 2][l] = 0;
                                }
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_XOR:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) {
                                if (is_bool4[sp - 2][l] && is_bool4[sp - 1][l]) {
                                    stack4[sp - 2][l] = ((stack4[sp - 2][l] != 0.0) != (stack4[sp - 1][l] != 0.0)) ? 1.0 : 0.0;
                                    is_bool4[sp - 2][l] = 1;
                                } else {
                                    stack4[sp - 2][l] = (double)((int32_t)stack4[sp - 2][l] ^ (int32_t)stack4[sp - 1][l]);
                                    is_bool4[sp - 2][l] = 0;
                                }
                            }
                            sp--;
                        }
                        break;
                    case PS_OP_NOT:
                        if (sp >= 1) {
                            for (int l = 0; l < 4; l++) {
                                if (is_bool4[sp - 1][l]) {
                                    stack4[sp - 1][l] = (stack4[sp - 1][l] == 0.0) ? 1.0 : 0.0;
                                    is_bool4[sp - 1][l] = 1;
                                } else {
                                    stack4[sp - 1][l] = (double)(~(int32_t)stack4[sp - 1][l]);
                                    is_bool4[sp - 1][l] = 0;
                                }
                            }
                        }
                        break;
                    case PS_OP_BITSHIFT:
                        if (sp >= 2) {
                            for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = ps_bitshift_val(stack4[sp - 2][l], stack4[sp - 1][l]); is_bool4[sp - 2][l] = 0; }
                            sp--;
                        }
                        break;
                    case PS_OP_EQ:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] == stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_NE:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] != stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_LT:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] < stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_LE:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] <= stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_GT:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] > stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_GE:
                        if (sp >= 2) { for (int l = 0; l < 4; l++) { stack4[sp - 2][l] = (stack4[sp - 2][l] >= stack4[sp - 1][l]) ? 1.0 : 0.0; is_bool4[sp - 2][l] = 1; } sp--; }
                        break;
                    case PS_OP_DUP:
                        if (sp >= 1 && sp < BP_PS_STACK_MAX) {
                            stack4[sp] = stack4[sp - 1];
                            memcpy(is_bool4[sp], is_bool4[sp - 1], 4);
                            sp++;
                        }
                        break;
                    case PS_OP_POP:
                        if (sp >= 1) sp--;
                        break;
                    case PS_OP_EXCH:
                        if (sp >= 2) {
                            v4d t = stack4[sp - 1];
                            uint8_t tb[4]; memcpy(tb, is_bool4[sp - 1], 4);
                            stack4[sp - 1] = stack4[sp - 2];
                            memcpy(is_bool4[sp - 1], is_bool4[sp - 2], 4);
                            stack4[sp - 2] = t;
                            memcpy(is_bool4[sp - 2], tb, 4);
                        }
                        break;
                    case PS_OP_INDEX:
                        if (sp >= 1) {
                            int n0 = (int)stack4[sp - 1][0];
                            if (n0 == (int)stack4[sp - 1][1] && n0 == (int)stack4[sp - 1][2] && n0 == (int)stack4[sp - 1][3]) {
                                sp--;
                                if (n0 >= 0 && n0 < sp && sp < BP_PS_STACK_MAX) {
                                    stack4[sp] = stack4[sp - 1 - n0];
                                    memcpy(is_bool4[sp], is_bool4[sp - 1 - n0], 4);
                                    sp++;
                                }
                            } else {
                                int pcs[4] = {pc - 1, pc - 1, pc - 1, pc - 1};
                                ps_prog_finish_lanes(prog, pcs, len, stack4, is_bool4, &sp, out4, n_out); *sp_io = sp;
                                return;
                            }
                        }
                        break;
                    case PS_OP_COPY:
                        if (sp >= 1) {
                            int n0 = (int)stack4[sp - 1][0];
                            if (n0 == (int)stack4[sp - 1][1] && n0 == (int)stack4[sp - 1][2] && n0 == (int)stack4[sp - 1][3]) {
                                sp--;
                                if (n0 > 0 && n0 <= sp && sp + n0 <= BP_PS_STACK_MAX) {
                                    for (int k = 0; k < n0; k++) {
                                        stack4[sp + k] = stack4[sp - n0 + k];
                                        memcpy(is_bool4[sp + k], is_bool4[sp - n0 + k], 4);
                                    }
                                    sp += n0;
                                }
                            } else {
                                int pcs[4] = {pc - 1, pc - 1, pc - 1, pc - 1};
                                ps_prog_finish_lanes(prog, pcs, len, stack4, is_bool4, &sp, out4, n_out); *sp_io = sp;
                                return;
                            }
                        }
                        break;
                    case PS_OP_ROLL:
                        if (sp >= 2) {
                            int j0 = (int)stack4[sp - 1][0], n0 = (int)stack4[sp - 2][0];
                            bool same = (j0 == (int)stack4[sp - 1][1] && j0 == (int)stack4[sp - 1][2] && j0 == (int)stack4[sp - 1][3] &&
                                         n0 == (int)stack4[sp - 2][1] && n0 == (int)stack4[sp - 2][2] && n0 == (int)stack4[sp - 2][3]);
                            if (same) {
                                sp -= 2;
                                if (n0 > 1 && n0 <= sp) {
                                    int k = ((j0 % n0) + n0) % n0;
                                    if (k != 0) {
                                        v4d tmp[BP_PS_STACK_MAX];
                                        uint8_t tmpb[BP_PS_STACK_MAX][4];
                                        int start = sp - n0;
                                        for (int p = 0; p < n0; p++) {
                                            int dst = (p + k) % n0;
                                            tmp[dst] = stack4[start + p];
                                            memcpy(tmpb[dst], is_bool4[start + p], 4);
                                        }
                                        memcpy(stack4 + start, tmp, (size_t)n0 * sizeof(v4d));
                                        memcpy(is_bool4 + start, tmpb, (size_t)n0 * 4);
                                    }
                                }
                            } else {
                                int pcs[4] = {pc - 1, pc - 1, pc - 1, pc - 1};
                                ps_prog_finish_lanes(prog, pcs, len, stack4, is_bool4, &sp, out4, n_out); *sp_io = sp;
                                return;
                            }
                        }
                        break;
                    default:
                        break;
                }
                break;
        }
    }

    *sp_io = sp;
    if (out4 && n_out > 0) {
        int avail = sp;
        int base = (avail >= n_out) ? (avail - n_out) : 0;
        for (int i = 0; i < n_out; i++) {
            if (base + i < avail) {
                for (int l = 0; l < 4; l++) out4[i][l] = stack4[base + i][l];
            } else {
                out4[i][0] = out4[i][1] = out4[i][2] = out4[i][3] = 0.0;
            }
        }
    }
}

static void ps_prog_exec4(const bp_ps_prog *prog, const double in4[][4], int n_in,
                          double out4[][4], int n_out) {
    v4d stack4[BP_PS_STACK_MAX];
    uint8_t is_bool4[BP_PS_STACK_MAX][4];
    int sp = 0;
    for (int i = 0; i < n_in && sp < BP_PS_STACK_MAX; i++) {
        stack4[sp] = (v4d){in4[i][0], in4[i][1], in4[i][2], in4[i][3]};
        is_bool4[sp][0] = is_bool4[sp][1] = is_bool4[sp][2] = is_bool4[sp][3] = 0;
        sp++;
    }
    ps_prog_exec4_range(prog, 0, prog->code_len, stack4, is_bool4, &sp, out4, n_out);
}
#endif /* __GNUC__ || __clang__ */

/* =========================================================================
 * PDF Function Helpers & Compilation (Type 0, 2, 3, 4)
 * ========================================================================= */

static double *read_num_array(bp_doc *doc, bp_arena *arena, bp_val *arr_val, int *out_len) {
    arr_val = bp_resolve(doc, arena, arr_val);
    if (!arr_val || arr_val->type != BP_VAL_ARRAY || arr_val->u.arr.len <= 0) {
        *out_len = 0;
        return NULL;
    }
    int n = arr_val->u.arr.len;
    double *res = (double *)malloc((size_t)n * sizeof(double));
    if (!res) { *out_len = 0; return NULL; }
    for (int i = 0; i < n; i++) {
        bp_val *item = bp_resolve(doc, arena, arr_val->u.arr.items[i]);
        res[i] = bp_val_num(item, 0.0);
    }
    *out_len = n;
    return res;
}

static inline uint32_t read_sample_bits_be(const uint8_t *buf, size_t buf_len, size_t bit_off, int bps) {
    size_t byte_off = bit_off >> 3;
    int bit_in_byte = (int)(bit_off & 7u);
    if (bps == 8 && bit_in_byte == 0) {
        return (byte_off < buf_len) ? (uint32_t)buf[byte_off] : 0u;
    }
    if (bps == 16 && bit_in_byte == 0) {
        return (byte_off + 1 < buf_len) ? (((uint32_t)buf[byte_off] << 8) | (uint32_t)buf[byte_off + 1]) : 0u;
    }
    uint64_t acc = 0;
    int bits_needed = bit_in_byte + bps;
    int bytes_to_read = (bits_needed + 7) >> 3;
    for (int i = 0; i < bytes_to_read; i++) {
        uint8_t b = (byte_off + (size_t)i < buf_len) ? buf[byte_off + (size_t)i] : 0u;
        acc = (acc << 8) | b;
    }
    int shift = bytes_to_read * 8 - bits_needed;
    uint64_t mask = (bps == 32) ? 0xFFFFFFFFULL : ((1ULL << bps) - 1ULL);
    return (uint32_t)((acc >> shift) & mask);
}

static inline double lerp_domain(double x, double d0, double d1, double e0, double e1) {
    double denom = d1 - d0;
    if (fabs(denom) < 1e-300) return e0;
    return e0 + (x - d0) * (e1 - e0) / denom;
}

static bp_ps_func *func_compile_internal(bp_doc *doc, bp_arena *arena, bp_val *func_val, int depth) {
    if (!func_val || depth > 16) return NULL;
    func_val = bp_resolve(doc, arena, func_val);
    if (!func_val) return NULL;

    if (bp_val_is_name(func_val, "Identity")) {
        bp_ps_func *fn = (bp_ps_func *)calloc(1, sizeof(bp_ps_func));
        if (!fn) return NULL;
        fn->kind = BP_FUNC_IDENTITY;
        fn->n_in = 1;
        fn->n_out = 1;
        return fn;
    }

    bp_val *dict = NULL;
    bp_val *stm = NULL;
    if (func_val->type == BP_VAL_DICT) {
        dict = func_val;
    } else if (func_val->type == BP_VAL_STREAM) {
        stm = func_val;
        dict = func_val->u.stream.dict;
    } else {
        return NULL;
    }
    if (!dict || dict->type != BP_VAL_DICT) return NULL;

    bp_val *ftype_v = bp_dict_get_resolved(doc, arena, dict, "FunctionType");
    if (!ftype_v) return NULL;
    int ftype = (int)bp_val_int(ftype_v, -1);

    int dom_len = 0;
    double *domain = read_num_array(doc, arena, bp_dict_get(dict, "Domain"), &dom_len);
    if (!domain || dom_len < 2 || (dom_len & 1) != 0) {
        free(domain);
        return NULL;
    }

    int rng_len = 0;
    double *range = read_num_array(doc, arena, bp_dict_get(dict, "Range"), &rng_len);
    if (range && (rng_len < 2 || (rng_len & 1) != 0)) {
        free(range);
        range = NULL;
        rng_len = 0;
    }

    bp_ps_func *fn = (bp_ps_func *)calloc(1, sizeof(bp_ps_func));
    if (!fn) {
        free(domain);
        free(range);
        return NULL;
    }
    fn->n_in = dom_len / 2;
    fn->domain = domain;
    fn->range = range;

    if (ftype == 2) {
        fn->kind = BP_FUNC_TYPE2;
        fn->u.t2.exponent = bp_val_num(bp_dict_get_resolved(doc, arena, dict, "N"), 1.0);
        int c0_len = 0, c1_len = 0;
        double *c0 = read_num_array(doc, arena, bp_dict_get(dict, "C0"), &c0_len);
        double *c1 = read_num_array(doc, arena, bp_dict_get(dict, "C1"), &c1_len);
        int n_out = 1;
        if (c0_len > 0) n_out = c0_len;
        else if (c1_len > 0) n_out = c1_len;
        else if (rng_len > 0) n_out = rng_len / 2;
        fn->n_out = n_out;

        fn->u.t2.c0 = (double *)calloc((size_t)n_out, sizeof(double));
        fn->u.t2.c1 = (double *)calloc((size_t)n_out, sizeof(double));
        if (!fn->u.t2.c0 || !fn->u.t2.c1) {
            free(c0); free(c1);
            bp_func_free(fn);
            return NULL;
        }
        for (int j = 0; j < n_out; j++) {
            fn->u.t2.c0[j] = (c0 && j < c0_len) ? c0[j] : 0.0;
            fn->u.t2.c1[j] = (c1 && j < c1_len) ? c1[j] : 1.0;
        }
        free(c0);
        free(c1);
        return fn;
    }

    if (ftype == 3) {
        fn->kind = BP_FUNC_TYPE3;
        bp_val *funcs_arr = bp_dict_get_resolved(doc, arena, dict, "Functions");
        if (!funcs_arr || funcs_arr->type != BP_VAL_ARRAY || funcs_arr->u.arr.len <= 0) {
            bp_func_free(fn);
            return NULL;
        }
        int k = funcs_arr->u.arr.len;
        fn->u.t3.k = k;
        fn->u.t3.funcs = (bp_ps_func **)calloc((size_t)k, sizeof(bp_ps_func *));
        if (!fn->u.t3.funcs) {
            bp_func_free(fn);
            return NULL;
        }
        for (int i = 0; i < k; i++) {
            fn->u.t3.funcs[i] = func_compile_internal(doc, arena, funcs_arr->u.arr.items[i], depth + 1);
            if (!fn->u.t3.funcs[i]) {
                bp_func_free(fn);
                return NULL;
            }
        }
        int b_len = 0;
        fn->u.t3.bounds = read_num_array(doc, arena, bp_dict_get(dict, "Bounds"), &b_len);
        if (k > 1 && (!fn->u.t3.bounds || b_len < k - 1)) {
            bp_func_free(fn);
            return NULL;
        }
        int enc_len = 0;
        fn->u.t3.encode = read_num_array(doc, arena, bp_dict_get(dict, "Encode"), &enc_len);
        if (!fn->u.t3.encode || enc_len < 2 * k) {
            bp_func_free(fn);
            return NULL;
        }
        fn->n_out = (rng_len > 0) ? (rng_len / 2) : fn->u.t3.funcs[0]->n_out;
        return fn;
    }

    if (ftype == 0) {
        if (!stm || !range) { bp_func_free(fn); return NULL; }
        fn->kind = BP_FUNC_TYPE0;
        fn->n_out = rng_len / 2;

        int sz_len = 0;
        double *sz_d = read_num_array(doc, arena, bp_dict_get(dict, "Size"), &sz_len);
        if (!sz_d || sz_len < fn->n_in) {
            free(sz_d);
            bp_func_free(fn);
            return NULL;
        }
        fn->u.t0.size = (int *)malloc((size_t)fn->n_in * sizeof(int));
        fn->u.t0.stride = (size_t *)malloc((size_t)fn->n_in * sizeof(size_t));
        if (!fn->u.t0.size || !fn->u.t0.stride) {
            free(sz_d);
            bp_func_free(fn);
            return NULL;
        }
        size_t stride = 1;
        for (int i = 0; i < fn->n_in; i++) {
            int s = (int)sz_d[i];
            if (s < 1) s = 1;
            fn->u.t0.size[i] = s;
            fn->u.t0.stride[i] = stride;
            stride *= (size_t)s;
        }
        free(sz_d);

        int bps = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "BitsPerSample"), 8);
        if (bps != 1 && bps != 2 && bps != 4 && bps != 8 && bps != 12 && bps != 16 && bps != 24 && bps != 32) {
            bp_func_free(fn);
            return NULL;
        }
        fn->u.t0.bits_per_sample = bps;

        int enc_len = 0;
        fn->u.t0.encode = read_num_array(doc, arena, bp_dict_get(dict, "Encode"), &enc_len);
        if (!fn->u.t0.encode || enc_len < 2 * fn->n_in) {
            free(fn->u.t0.encode);
            fn->u.t0.encode = (double *)malloc((size_t)(2 * fn->n_in) * sizeof(double));
            if (!fn->u.t0.encode) { bp_func_free(fn); return NULL; }
            for (int i = 0; i < fn->n_in; i++) {
                fn->u.t0.encode[2 * i] = 0.0;
                fn->u.t0.encode[2 * i + 1] = (double)(fn->u.t0.size[i] - 1);
            }
        }

        int dec_len = 0;
        fn->u.t0.decode = read_num_array(doc, arena, bp_dict_get(dict, "Decode"), &dec_len);
        if (!fn->u.t0.decode || dec_len < 2 * fn->n_out) {
            free(fn->u.t0.decode);
            fn->u.t0.decode = (double *)malloc((size_t)(2 * fn->n_out) * sizeof(double));
            if (!fn->u.t0.decode) { bp_func_free(fn); return NULL; }
            memcpy(fn->u.t0.decode, range, (size_t)(2 * fn->n_out) * sizeof(double));
        }

        size_t raw_len = 0;
        uint8_t *raw = bp_decode_stream(doc, arena, stm, &raw_len);
        if (!raw || raw_len == 0) {
            bp_func_free(fn);
            return NULL;
        }
        fn->u.t0.samples = raw;
        fn->u.t0.samples_len = raw_len;
        return fn;
    }

    if (ftype == 4) {
        if (!stm || !range) { bp_func_free(fn); return NULL; }
        fn->kind = BP_FUNC_TYPE4;
        fn->n_out = rng_len / 2;

        size_t raw_len = 0;
        uint8_t *raw = bp_decode_stream(doc, arena, stm, &raw_len);
        if (!raw || raw_len == 0) {
            free(raw);
            bp_func_free(fn);
            return NULL;
        }
        fn->u.t4.prog = ps_compile_bytes(raw, raw_len);
        free(raw);
        if (!fn->u.t4.prog) {
            bp_func_free(fn);
            return NULL;
        }
        return fn;
    }

    bp_func_free(fn);
    return NULL;
}

bp_ps_func *bp_func_compile(bp_doc *doc, bp_arena *arena, bp_val *func_val) {
    bp_arena local_arena;
    bp_arena *use_arena = arena;
    if (!use_arena) {
        bp_arena_init(&local_arena, 64 * 1024);
        use_arena = &local_arena;
    }
    bp_ps_func *fn = func_compile_internal(doc, use_arena, func_val, 0);
    if (!arena) {
        bp_arena_free(&local_arena);
    }
    return fn;
}

int bp_func_inputs(const bp_ps_func *fn) {
    return fn ? fn->n_in : 0;
}

void bp_func_free(bp_ps_func *fn) {
    if (!fn) return;
    free(fn->domain);
    free(fn->range);
    switch (fn->kind) {
        case BP_FUNC_TYPE0:
            free(fn->u.t0.size);
            free(fn->u.t0.stride);
            free(fn->u.t0.encode);
            free(fn->u.t0.decode);
            free(fn->u.t0.samples);
            break;
        case BP_FUNC_TYPE2:
            free(fn->u.t2.c0);
            free(fn->u.t2.c1);
            break;
        case BP_FUNC_TYPE3:
            if (fn->u.t3.funcs) {
                for (int i = 0; i < fn->u.t3.k; i++) {
                    bp_func_free(fn->u.t3.funcs[i]);
                }
                free(fn->u.t3.funcs);
            }
            free(fn->u.t3.bounds);
            free(fn->u.t3.encode);
            break;
        case BP_FUNC_TYPE4:
            ps_prog_free(fn->u.t4.prog);
            break;
        case BP_FUNC_IDENTITY:
            break;
    }
    free(fn);
}

/* =========================================================================
 * PDF Function Evaluation (Thread-Safe, Stateless)
 * ========================================================================= */

void bp_func_eval(const bp_ps_func *fn, const double *in, int n_in, double *out, int n_out) {
    if (!out || n_out <= 0) return;
    if (!fn) {
        for (int j = 0; j < n_out; j++) out[j] = 0.0;
        return;
    }
    if (fn->kind == BP_FUNC_IDENTITY) {
        for (int j = 0; j < n_out; j++) {
            out[j] = (in && j < n_in) ? in[j] : 0.0;
        }
        return;
    }

    int m = fn->n_in;
    int n = fn->n_out;
    double cin_buf[32];
    double *cin = (m <= 32) ? cin_buf : (double *)malloc((size_t)m * sizeof(double));
    if (!cin) {
        for (int j = 0; j < n_out; j++) out[j] = 0.0;
        return;
    }
    for (int i = 0; i < m; i++) {
        double v = (in && i < n_in) ? in[i] : 0.0;
        double d0 = fn->domain[2 * i];
        double d1 = fn->domain[2 * i + 1];
        cin[i] = (d0 <= d1) ? bp_clampd(v, d0, d1) : bp_clampd(v, d1, d0);
    }

    double cout_buf[32];
    double *cout = (n <= 32) ? cout_buf : (double *)malloc((size_t)n * sizeof(double));
    if (!cout) {
        if (cin != cin_buf) free(cin);
        for (int j = 0; j < n_out; j++) out[j] = 0.0;
        return;
    }
    for (int j = 0; j < n; j++) cout[j] = 0.0;

    switch (fn->kind) {
        case BP_FUNC_TYPE2: {
            double x = cin[0];
            double N = fn->u.t2.exponent;
            double t;
            if (N == 1.0) t = x;
            else if (N == 2.0) t = x * x;
            else if (N == 0.0) t = 1.0;
            else t = pow(x, N);
            if (isnan(t)) t = 0.0;
            for (int j = 0; j < n; j++) {
                cout[j] = fn->u.t2.c0[j] + t * (fn->u.t2.c1[j] - fn->u.t2.c0[j]);
            }
            break;
        }
        case BP_FUNC_TYPE3: {
            double x = cin[0];
            int k = fn->u.t3.k;
            int idx = 0;
            while (idx < k - 1 && x >= fn->u.t3.bounds[idx]) idx++;
            double sub_lo = (idx == 0) ? fn->domain[0] : fn->u.t3.bounds[idx - 1];
            double sub_hi = (idx == k - 1) ? fn->domain[1] : fn->u.t3.bounds[idx];
            double xp = lerp_domain(x, sub_lo, sub_hi, fn->u.t3.encode[2 * idx], fn->u.t3.encode[2 * idx + 1]);
            bp_func_eval(fn->u.t3.funcs[idx], &xp, 1, cout, n);
            break;
        }
        case BP_FUNC_TYPE0: {
            int i0[16], i1[16];
            double frac[16];
            int use_m = (m <= 16) ? m : 16;
            for (int d = 0; d < use_m; d++) {
                double e = lerp_domain(cin[d], fn->domain[2 * d], fn->domain[2 * d + 1],
                                       fn->u.t0.encode[2 * d], fn->u.t0.encode[2 * d + 1]);
                int sz = fn->u.t0.size[d];
                e = bp_clampd(e, 0.0, (double)(sz - 1));
                int lo = (int)floor(e);
                if (lo < 0) lo = 0;
                if (lo >= sz) lo = sz - 1;
                int hi = (lo + 1 < sz) ? (lo + 1) : lo;
                i0[d] = lo;
                i1[d] = hi;
                frac[d] = e - (double)lo;
            }
            int bps = fn->u.t0.bits_per_sample;
            double inv_max = 1.0 / (double)((1ULL << bps) - 1ULL);

            if (use_m <= 12) {
                int corners = 1 << use_m;
                for (int mask = 0; mask < corners; mask++) {
                    double w = 1.0;
                    size_t sidx = 0;
                    for (int d = 0; d < use_m; d++) {
                        if (mask & (1 << d)) {
                            w *= frac[d];
                            sidx += (size_t)i1[d] * fn->u.t0.stride[d];
                        } else {
                            w *= (1.0 - frac[d]);
                            sidx += (size_t)i0[d] * fn->u.t0.stride[d];
                        }
                    }
                    if (w == 0.0) continue;
                    size_t base_bit = sidx * (size_t)n * (size_t)bps;
                    for (int j = 0; j < n; j++) {
                        uint32_t raw = read_sample_bits_be(fn->u.t0.samples, fn->u.t0.samples_len,
                                                           base_bit + (size_t)j * (size_t)bps, bps);
                        cout[j] += w * ((double)raw * inv_max);
                    }
                }
            } else {
                size_t sidx = 0;
                for (int d = 0; d < use_m; d++) {
                    int idx_d = (frac[d] >= 0.5) ? i1[d] : i0[d];
                    sidx += (size_t)idx_d * fn->u.t0.stride[d];
                }
                size_t base_bit = sidx * (size_t)n * (size_t)bps;
                for (int j = 0; j < n; j++) {
                    uint32_t raw = read_sample_bits_be(fn->u.t0.samples, fn->u.t0.samples_len,
                                                       base_bit + (size_t)j * (size_t)bps, bps);
                    cout[j] = (double)raw * inv_max;
                }
            }

            for (int j = 0; j < n; j++) {
                double d0 = fn->u.t0.decode[2 * j];
                double d1 = fn->u.t0.decode[2 * j + 1];
                cout[j] = d0 + cout[j] * (d1 - d0);
            }
            break;
        }
        case BP_FUNC_TYPE4: {
            ps_prog_exec(fn->u.t4.prog, cin, m, cout, n);
            break;
        }
        case BP_FUNC_IDENTITY:
            break;
    }

    if (fn->range) {
        for (int j = 0; j < n; j++) {
            double r0 = fn->range[2 * j];
            double r1 = fn->range[2 * j + 1];
            cout[j] = (r0 <= r1) ? bp_clampd(cout[j], r0, r1) : bp_clampd(cout[j], r1, r0);
        }
    }

    int copy_n = (n < n_out) ? n : n_out;
    for (int j = 0; j < copy_n; j++) out[j] = cout[j];
    for (int j = copy_n; j < n_out; j++) out[j] = 0.0;

    if (cin != cin_buf) free(cin);
    if (cout != cout_buf) free(cout);
}

static void bp_func_eval4(const bp_ps_func *fn, const double in4[][4], int n_in,
                          double out4[][4], int n_out) {
    if (!out4 || n_out <= 0) return;
    if (!fn) {
        for (int j = 0; j < n_out; j++) out4[j][0] = out4[j][1] = out4[j][2] = out4[j][3] = 0.0;
        return;
    }
#if defined(__GNUC__) || defined(__clang__)
    if (fn->kind == BP_FUNC_TYPE4 && fn->n_in <= 16 && fn->n_out <= 16) {
        int m = fn->n_in;
        int n = fn->n_out;
        /* small functions (the common case) avoid the 16x4 stack frames entirely */
        double cin4[16][4];
        double cin4s[4][4];
        double cout4[16][4];
        double cout4s[4][4];
        double *cp = (m <= 4) ? &cin4s[0][0] : &cin4[0][0];
        double *op = (n <= 4) ? &cout4s[0][0] : &cout4[0][0];
        (void)cin4; (void)cout4;
        #define CIN4(i, l) (cp[(size_t)(i) * 4 + (l)])
        #define COUT4(j, l) (op[(size_t)(j) * 4 + (l)])
        for (int i = 0; i < m; i++) {
            double d0 = fn->domain[2 * i];
            double d1 = fn->domain[2 * i + 1];
            double lo = (d0 <= d1) ? d0 : d1;
            double hi = (d0 <= d1) ? d1 : d0;
            for (int l = 0; l < 4; l++) {
                double v = (in4 && i < n_in) ? in4[i][l] : 0.0;
                CIN4(i, l) = bp_clampd(v, lo, hi);
            }
        }
        ps_prog_exec4(fn->u.t4.prog, (const double (*)[4])cp, m, (double (*)[4])op, n);
        if (fn->range) {
            for (int j = 0; j < n; j++) {
                double r0 = fn->range[2 * j];
                double r1 = fn->range[2 * j + 1];
                double lo = (r0 <= r1) ? r0 : r1;
                double hi = (r0 <= r1) ? r1 : r0;
                for (int l = 0; l < 4; l++) COUT4(j, l) = bp_clampd(COUT4(j, l), lo, hi);
            }
        }
        int copy_n = (n < n_out) ? n : n_out;
        for (int j = 0; j < copy_n; j++) memcpy(out4[j], &COUT4(j, 0), 4 * sizeof(double));
        for (int j = copy_n; j < n_out; j++) out4[j][0] = out4[j][1] = out4[j][2] = out4[j][3] = 0.0;
        #undef CIN4
        #undef COUT4
        return;
    }
#endif
    for (int l = 0; l < 4; l++) {
        double lin[16], lout[16];
        double *ip = (n_in <= 16) ? lin : (double *)malloc((size_t)n_in * sizeof(double));
        double *op = (n_out <= 16) ? lout : (double *)malloc((size_t)n_out * sizeof(double));
        for (int i = 0; i < n_in; i++) ip[i] = in4[i][l];
        bp_func_eval(fn, ip, n_in, op, n_out);
        for (int j = 0; j < n_out; j++) out4[j][l] = op[j];
        if (ip != lin) free(ip);
        if (op != lout) free(op);
    }
}

/* =========================================================================
 * Type 1 (Function-Based) Shading Renderer
 * ========================================================================= */

typedef enum sh_cs_kind {
    SH_CS_GRAY = 1,
    SH_CS_RGB  = 3,
    SH_CS_CMYK = 4
} sh_cs_kind;

typedef struct sh_type1_ctx {
    bp_surface *surf;
    const uint8_t *clip_mask;
    int clip_w;
    int clip_h;
    bp_mat inv;
    bp_mat sh_mat;
    bool has_bbox;
    double bbox[4];
    double dom[4];
    sh_cs_kind cs_kind;
    int n_funcs;
    bp_ps_func *funcs[4];
    float alpha;
    bp_blend_mode bm;
    int next_y;
    unsigned long long next_tile;
} sh_type1_ctx;

typedef struct sh_type1_job {
    sh_type1_ctx *ctx;
} sh_type1_job;

static void sh_comp_to_rgb(sh_cs_kind cs, const double *comp, int n_comp, float *r, float *g, float *b) {
    if (cs == SH_CS_GRAY && n_comp >= 1) {
        float v = bp_clampf((float)comp[0], 0.0f, 1.0f);
        *r = *g = *b = v;
    } else if (cs == SH_CS_CMYK && n_comp >= 4) {
        float c = bp_clampf((float)comp[0], 0.0f, 1.0f);
        float m = bp_clampf((float)comp[1], 0.0f, 1.0f);
        float y = bp_clampf((float)comp[2], 0.0f, 1.0f);
        float k = bp_clampf((float)comp[3], 0.0f, 1.0f);
        *r = (1.0f - c) * (1.0f - k);
        *g = (1.0f - m) * (1.0f - k);
        *b = (1.0f - y) * (1.0f - k);
    } else {
        *r = (n_comp >= 1) ? bp_clampf((float)comp[0], 0.0f, 1.0f) : 0.0f;
        *g = (n_comp >= 2) ? bp_clampf((float)comp[1], 0.0f, 1.0f) : *r;
        *b = (n_comp >= 3) ? bp_clampf((float)comp[2], 0.0f, 1.0f) : *r;
    }
}

static inline void sh_write_pixel(bp_surface *surf, int idx, float sr, float sg, float sb,
                                  uint8_t mask_val, bool fast_opaque, float alpha, bp_blend_mode bm) {
    if (fast_opaque && mask_val == 255) {
        if (surf->rgba) {
            if (surf->rgba[(size_t)idx * 4u + 3u] == 1.0f) {
                surf->rgba[(size_t)idx * 4u + 0u] = sr;
                surf->rgba[(size_t)idx * 4u + 1u] = sg;
                surf->rgba[(size_t)idx * 4u + 2u] = sb;
                surf->rgba[(size_t)idx * 4u + 3u] = 1.0f;
                return;
            }
        } else if (surf->rgba8_direct) {
            uint8_t *d = &surf->rgba8_direct[(size_t)idx * 4u];
            if (d[3] == 255u) {
                d[0] = bp_f32_to_u8(sr);
                d[1] = bp_f32_to_u8(sg);
                d[2] = bp_f32_to_u8(sb);
                d[3] = 255u;
                return;
            }
        }
    }
    float eff_a = alpha * ((float)mask_val * (1.0f / 255.0f));
    bp_composite_pixel(surf, idx, sr, sg, sb, eff_a, bm);
}

static void render_sh1_scalar_pixel(const sh_type1_ctx *ctx, int py, int px,
                                    bool clip_y_ok, bool fast_opaque, int n_comp) {
    bp_surface *surf = ctx->surf;
    const uint8_t *cm = ctx->clip_mask;
    uint8_t mask_val = 255;
    if (cm) {
        if (!clip_y_ok || px >= ctx->clip_w) return;
        mask_val = cm[py * ctx->clip_w + px];
        if (mask_val == 0) return;
    }
    double u, v;
    bp_mat_apply(ctx->inv, (double)px + 0.5, (double)py + 0.5, &u, &v);
    if (ctx->has_bbox) {
        double sx, sy;
        bp_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
        if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) return;
    }
    float sr, sg, sb;
    if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) {
        return;
    } else {
        double uv[2] = {u, v};
        double comp[4] = {0.0, 0.0, 0.0, 0.0};
        if (ctx->n_funcs == 1) {
            bp_func_eval(ctx->funcs[0], uv, 2, comp, n_comp);
        } else {
            for (int c = 0; c < ctx->n_funcs && c < 4; c++) {
                bp_func_eval(ctx->funcs[c], uv, 2, &comp[c], 1);
            }
        }
        sh_comp_to_rgb(ctx->cs_kind, comp, n_comp, &sr, &sg, &sb);
    }
    sh_write_pixel(surf, py * surf->w + px, sr, sg, sb, mask_val, fast_opaque, ctx->alpha, ctx->bm);
}

/* Same op sequence as the reference row loop compiles bp_mat_apply to:
 * mul(a*x), fma(c*y, ...), add(e).  Forced explicitly so our helper's
 * inlining context can never change the rounding of pixel coordinates. */
static void psf_mat_apply(const bp_mat m, double x, double y, double *ox, double *oy) {
    double t = bp_exact_mul(m.a, x);
    double u = __builtin_fma(m.c, y, t);
    double s = bp_exact_mul(m.b, x);
    double v = __builtin_fma(m.d, y, s);
    *ox = u + m.e;
    *oy = v + m.f;
}

/* Batched fast path for one span of full 4-pixel groups of a TYPE4 shading. */
static void psf_render_span(const sh_type1_ctx *ctx, psf_plan *pl, int py, int px_a, int px_b,
                            bool fast_opaque, int n_comp, double y_center, int row_off,
                            double du, double dv) {
    const bp_ps_func *fn = ctx->funcs[0];
    bp_surface *surf = ctx->surf;
    double bu[PSF_B], bv[PSF_B], comp[4][PSF_B];
    uint8_t pok[PSF_B];
    for (int base = px_a; base < px_b; base += PSF_B) {
        int cnt = px_b - base;
        if (cnt > PSF_B) cnt = PSF_B;
        for (int p = 0; p < cnt; p++) pok[p] = 0;
        for (int g = 0; g < cnt; g += 4) {
            int px = base + g;
            double u0, v0;
            psf_mat_apply(ctx->inv, (double)px + 0.5, y_center, &u0, &v0);
            double uu[4], vv[4];
            for (int l = 0; l < 4; l++) {
                double ud = bp_exact_mul((double)l, du), vd = bp_exact_mul((double)l, dv);
                uu[l] = u0 + ud; vv[l] = v0 + vd;
            }
            bool allok = true;
            for (int l = 0; l < 4; l++) {
                double u = uu[l], v = vv[l];
                if (ctx->has_bbox) {
                    double sx, sy;
                    psf_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
                    if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) { allok = false; break; }
                }
                if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) { allok = false; break; }
            }
            if (allok) {
                for (int l = 0; l < 4; l++) { bu[g + l] = uu[l]; bv[g + l] = vv[l]; pok[g + l] = 1; }
            }
        }
        (void)psf_eval_type4_batch(fn, pl, cnt, bu, bv, pok, n_comp, comp);
        for (int p = 0; p < cnt; p++) {
            if (pok[p]) {
                double lc[4] = {comp[0][p], comp[1][p], comp[2][p], comp[3][p]};
                float sr, sg, sb;
                sh_comp_to_rgb(ctx->cs_kind, lc, n_comp, &sr, &sg, &sb);
                sh_write_pixel(surf, row_off + base + p, sr, sg, sb, 255, fast_opaque, ctx->alpha, ctx->bm);
            } else {
                render_sh1_scalar_pixel(ctx, py, base + p, true, fast_opaque, n_comp);
            }
        }
    }
}

#include "bp_int_shade.h"
/* Renders one horizontal span [px_a, px_b) of row py. Spans always start on a
 * multiple of 4 columns so that each 4-pixel evaluation group is exactly the
 * one the whole-row loop would form, keeping output bit-identical. */

/* Detect whether the epilogue after after_pc discards all stack slots except
 * stack[2] (cnt) via leading stack ops (e.g. pop pop 3 -2 roll pop pop).
 * When true, epilogue RGB is a pure function of cnt, enabling a per-row LUT. */
static bool sh1_epi_is_cnt_only(const bp_ps_prog *prog, int after_pc) {
    int tag[16];
    double num_st[16];
    int tsp = 5;
    for (int i = 0; i < 5; i++) { tag[i] = i; num_st[i] = 0.0; }
    for (int pc = after_pc + 1; pc < prog->code_len && pc < after_pc + 16; pc++) {
        const bc_insn *in = &prog->code[pc];
        if (in->kind == BC_PUSH_NUM) {
            if (tsp >= 16) break;
            tag[tsp] = -1;
            num_st[tsp] = in->u.num;
            tsp++;
        } else if (in->kind == BC_OP && in->u.op == PS_OP_POP) {
            if (tsp < 1) break;
            tsp--;
        } else if (in->kind == BC_OP && in->u.op == PS_OP_EXCH) {
            if (tsp < 2) break;
            int tt = tag[tsp - 1]; tag[tsp - 1] = tag[tsp - 2]; tag[tsp - 2] = tt;
            double tn = num_st[tsp - 1]; num_st[tsp - 1] = num_st[tsp - 2]; num_st[tsp - 2] = tn;
        } else if (in->kind == BC_ROLL_K) {
            int n = in->u.target >> 8;
            int k = in->u.target & 0xFF;
            if (n < 0 || n > tsp) break;
            if (n > 1 && k != 0) {
                int ttmp[16]; double ntmp[16];
                for (int p = 0; p < n; p++) {
                    int dst = p + k;
                    if (dst >= n) dst -= n;
                    ttmp[dst] = tag[tsp - n + p];
                    ntmp[dst] = num_st[tsp - n + p];
                }
                for (int p = 0; p < n; p++) {
                    tag[tsp - n + p] = ttmp[p];
                    num_st[tsp - n + p] = ntmp[p];
                }
            }
        } else if (in->kind == BC_OP && in->u.op == PS_OP_ROLL) {
            if (tsp < 2 || tag[tsp - 1] != -1 || tag[tsp - 2] != -1) break;
            int j = (int)num_st[tsp - 1];
            int n = (int)num_st[tsp - 2];
            tsp -= 2;
            if (n < 0 || n > tsp) break;
            if (n > 1) {
                int jj = ((j % n) + n) % n;
                int ttmp[16]; double ntmp[16];
                for (int k = 0; k < n; k++) {
                    int dst = (k + jj) % n;
                    ttmp[dst] = tag[tsp - n + k];
                    ntmp[dst] = num_st[tsp - n + k];
                }
                for (int k = 0; k < n; k++) {
                    tag[tsp - n + k] = ttmp[k];
                    num_st[tsp - n + k] = ntmp[k];
                }
            }
        } else {
            break;
        }
        if (tsp == 1 && tag[0] == 2) return true;
    }
    return false;
}

#if defined(__aarch64__)
/* Row-level lane-refilling path for Type 4 programs containing a quadratic
 * BC_REPEAT_PAIR (e.g. firmamento). Evaluates prologue -> row-batched lane-refilled
 * exec_pair_quad_row -> epilogue in chunks of up to 256 pixels. */
static bool sh1_try_pair_row(const sh_type1_ctx *ctx, int py, int px_a, int px_b,
                             bool clip_y_ok, bool fast_opaque, int n_comp, double y_center, int row_off,
                             double du, double dv) {
    const bp_ps_func *fn = ctx->funcs[0];
    if (!fn || fn->kind != BP_FUNC_TYPE4 || !fn->u.t4.prog || fn->n_in != 2 || fn->n_out > 4 || n_comp > 4)
        return false;
    const bp_ps_prog *prog = fn->u.t4.prog;
    int pair_pc = -1;
    for (int i = 0; i < prog->code_len; i++) {
        if (prog->code[i].kind == BC_REPEAT_PAIR) { pair_pc = i; break; }
    }
    if (pair_pc < 0) return false;
    /* Ensure no branch before pair_pc jumps past pair_pc */
    for (int i = 0; i < pair_pc; i++) {
        int k = prog->code[i].kind;
        if (k == BC_JZ || k == BC_JMP) {
            if (prog->code[i].u.target > pair_pc) return false;
        } else if (k == BC_JZ_LT_K || k == BC_JZ_LE_K || k == BC_JZ_GT_K || k == BC_JZ_GE_K) {
            if (prog->code[i].aux > pair_pc) return false;
        }
    }
    const repeat_if_info *a = &prog->repeats[prog->code[pair_pc].u.repeat_idx];
    if (!(a->repeat_count >= 16 && a->K == 3 && a->cnt_slots[0] == 2 &&
          a[1].R == 2 && a[1].K == 2 && a->R == 5)) return false;
    int qkind = __atomic_load_n(&((repeat_if_info *)a)->pair_qkind, __ATOMIC_RELAXED);
    if (qkind == 0) {
        int computed = pair_quadratic(a);
        qkind = computed > 0 ? computed : -1;
        __atomic_store_n(&((repeat_if_info *)a)->pair_qkind, qkind, __ATOMIC_RELAXED);
    }
    if (qkind <= 0) return false;

    bp_surface *surf = ctx->surf;
    const uint8_t *cm = ctx->clip_mask;
    int cw = ctx->clip_w;
    double d0_lo = fn->domain[0] <= fn->domain[1] ? fn->domain[0] : fn->domain[1];
    double d0_hi = fn->domain[0] <= fn->domain[1] ? fn->domain[1] : fn->domain[0];
    double d1_lo = fn->domain[2] <= fn->domain[3] ? fn->domain[2] : fn->domain[3];
    double d1_hi = fn->domain[2] <= fn->domain[3] ? fn->domain[3] : fn->domain[2];

    bool epi_cnt_only = sh1_epi_is_cnt_only(prog, pair_pc);

    struct { double cnt; float r, g, b; uint8_t valid; } epi_cache[64];
    if (epi_cnt_only) memset(epi_cache, 0, sizeof(epi_cache));

    /* Direct fast-path when prologue code[0..pair_pc-1] is 3 constant pushes
     * followed by a quadratic escape BC_REPEAT_IF (e.g. firmamento): bypasses
     * 250k calls to ps_prog_exec4_range and its 8KB stack4/is_bool4 frame. */
    const repeat_if_info *esc_pro_ri = NULL;
    v4d esc_c0 = {0, 0, 0, 0}, esc_y0 = {0, 0, 0, 0}, esc_x0 = {0, 0, 0, 0};
    if (pair_pc == 4 &&
        prog->code[0].kind == BC_PUSH_NUM &&
        prog->code[1].kind == BC_PUSH_NUM &&
        prog->code[2].kind == BC_PUSH_NUM &&
        prog->code[3].kind == BC_REPEAT_IF) {
        const repeat_if_info *eri = &prog->repeats[prog->code[3].u.repeat_idx];
        if (escape_shape(eri) > 0 && eri->R == 5 && eri->K == 3 && eri->cnt_slots[0] == 2) {
            esc_pro_ri = eri;
            double v0 = prog->code[0].u.num, v1 = prog->code[1].u.num, v2 = prog->code[2].u.num;
            esc_c0 = (v4d){v0, v0, v0, v0};
            esc_y0 = (v4d){v1, v1, v1, v1};
            esc_x0 = (v4d){v2, v2, v2, v2};
        }
    }

    enum { PAIR_CHUNK = 256 };
    double rx[PAIR_CHUNK], ry[PAIR_CHUNK], rcnt[PAIR_CHUNK], rcx[PAIR_CHUNK], rcy[PAIR_CHUNK];
    uint8_t gok[PAIR_CHUNK / 4]; /* 0=scalar fallback, 1=valid, 2=fully clipped out */
    uint8_t gm4[PAIR_CHUNK];

    for (int base = px_a; base + 4 <= px_b; base += PAIR_CHUNK) {
        int cnt = px_b - base;
        if (cnt > PAIR_CHUNK) cnt = PAIR_CHUNK;
        cnt &= ~3;
        int ng = cnt >> 2;
        int n_valid = 0;

        for (int g = 0; g < ng; g++) {
            int px = base + (g << 2);
            uint8_t m4[4] = {255, 255, 255, 255};
            if (cm) {
                if (!clip_y_ok || px + 3 >= cw) { gok[g] = 0; continue; }
                const uint8_t *mp = &cm[py * cw + px];
                m4[0] = mp[0]; m4[1] = mp[1]; m4[2] = mp[2]; m4[3] = mp[3];
                if ((m4[0] | m4[1] | m4[2] | m4[3]) == 0) { gok[g] = 2; continue; }
                if (m4[0] == 0 || m4[1] == 0 || m4[2] == 0 || m4[3] == 0) { gok[g] = 0; continue; }
            }
            double u0, v0;
            bp_mat_apply(ctx->inv, (double)px + 0.5, y_center, &u0, &v0);
            double uu[4] = {u0, u0 + du, u0 + 2.0 * du, u0 + 3.0 * du};
            double vv[4] = {v0, v0 + dv, v0 + 2.0 * dv, v0 + 3.0 * dv};
            bool all_ok = true;
            for (int l = 0; l < 4; l++) {
                double u = uu[l], v = vv[l];
                if (ctx->has_bbox) {
                    double sx, sy;
                    bp_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
                    if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) {
                        all_ok = false; break;
                    }
                }
                if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) {
                    all_ok = false; break;
                }
            }
            gok[g] = all_ok ? 1 : 0;
            if (!all_ok) continue;

            if (esc_pro_ri) {
                v4d st5[5];
                st5[0] = (v4d){bp_clampd(uu[0], d0_lo, d0_hi), bp_clampd(uu[1], d0_lo, d0_hi),
                               bp_clampd(uu[2], d0_lo, d0_hi), bp_clampd(uu[3], d0_lo, d0_hi)};
                st5[1] = (v4d){bp_clampd(vv[0], d1_lo, d1_hi), bp_clampd(vv[1], d1_lo, d1_hi),
                               bp_clampd(vv[2], d1_lo, d1_hi), bp_clampd(vv[3], d1_lo, d1_hi)};
                st5[2] = esc_c0;
                st5[3] = esc_y0;
                st5[4] = esc_x0;
                exec_escape4(esc_pro_ri, st5, NULL, 5, false);
                for (int l = 0; l < 4; l++) {
                    rcy[n_valid]  = st5[0][l];
                    rcx[n_valid]  = st5[1][l];
                    rcnt[n_valid] = st5[2][l];
                    ry[n_valid]   = st5[3][l];
                    rx[n_valid]   = st5[4][l];
                    gm4[n_valid]  = m4[l];
                    n_valid++;
                }
            } else {
                v4d stack4[BP_PS_STACK_MAX];
                uint8_t is_bool4[BP_PS_STACK_MAX][4];
                stack4[0] = (v4d){bp_clampd(uu[0], d0_lo, d0_hi), bp_clampd(uu[1], d0_lo, d0_hi),
                                  bp_clampd(uu[2], d0_lo, d0_hi), bp_clampd(uu[3], d0_lo, d0_hi)};
                stack4[1] = (v4d){bp_clampd(vv[0], d1_lo, d1_hi), bp_clampd(vv[1], d1_lo, d1_hi),
                                  bp_clampd(vv[2], d1_lo, d1_hi), bp_clampd(vv[3], d1_lo, d1_hi)};
                memset(is_bool4, 0, 2 * 4);
                int sp = 2;
                ps_prog_exec4_range(prog, 0, pair_pc, stack4, is_bool4, &sp, NULL, 0);
                if (sp != 5) return false;
                for (int l = 0; l < 4; l++) {
                    rcy[n_valid]  = stack4[0][l];
                    rcx[n_valid]  = stack4[1][l];
                    rcnt[n_valid] = stack4[2][l];
                    ry[n_valid]   = stack4[3][l];
                    rx[n_valid]   = stack4[4][l];
                    gm4[n_valid]  = m4[l];
                    n_valid++;
                }
            }
        }

        if (n_valid > 0) {
            exec_pair_quad_row(a, qkind, n_valid, rx, ry, rcnt, rcx, rcy);
        }

        int vi = 0;
        for (int g = 0; g < ng; g++) {
            int px = base + (g << 2);
            if (gok[g] == 2) continue;
            if (gok[g] == 0) {
                for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                continue;
            }
            if (epi_cnt_only) {
                double c0 = rcnt[vi], c1 = rcnt[vi + 1], c2 = rcnt[vi + 2], c3 = rcnt[vi + 3];
                if (c0 == c1 && c0 == c2 && c0 == c3) {
                    uint32_t slot = (uint32_t)((uint64_t)(int64_t)c0 * 2654435761u >> 26) & 63u;
                    if (epi_cache[slot].valid && epi_cache[slot].cnt == c0) {
                        float sr = epi_cache[slot].r, sg = epi_cache[slot].g, sb = epi_cache[slot].b;
                        for (int l = 0; l < 4; l++) {
                            sh_write_pixel(surf, row_off + px + l, sr, sg, sb, gm4[vi + l], fast_opaque, ctx->alpha, ctx->bm);
                        }
                        vi += 4;
                        continue;
                    }
                } else {
                    /* Check if all 4 distinct cnt values are already in epi_cache */
                    uint32_t s0 = (uint32_t)((uint64_t)(int64_t)c0 * 2654435761u >> 26) & 63u;
                    uint32_t s1 = (uint32_t)((uint64_t)(int64_t)c1 * 2654435761u >> 26) & 63u;
                    uint32_t s2 = (uint32_t)((uint64_t)(int64_t)c2 * 2654435761u >> 26) & 63u;
                    uint32_t s3 = (uint32_t)((uint64_t)(int64_t)c3 * 2654435761u >> 26) & 63u;
                    if (epi_cache[s0].valid && epi_cache[s0].cnt == c0 &&
                        epi_cache[s1].valid && epi_cache[s1].cnt == c1 &&
                        epi_cache[s2].valid && epi_cache[s2].cnt == c2 &&
                        epi_cache[s3].valid && epi_cache[s3].cnt == c3) {
                        sh_write_pixel(surf, row_off + px + 0, epi_cache[s0].r, epi_cache[s0].g, epi_cache[s0].b, gm4[vi + 0], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 1, epi_cache[s1].r, epi_cache[s1].g, epi_cache[s1].b, gm4[vi + 1], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 2, epi_cache[s2].r, epi_cache[s2].g, epi_cache[s2].b, gm4[vi + 2], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 3, epi_cache[s3].r, epi_cache[s3].g, epi_cache[s3].b, gm4[vi + 3], fast_opaque, ctx->alpha, ctx->bm);
                        vi += 4;
                        continue;
                    }
                }
            }
            v4d stack4[BP_PS_STACK_MAX];
            uint8_t is_bool4[BP_PS_STACK_MAX][4];
            memset(is_bool4, 0, 5 * 4);
            uint8_t m4[4];
            for (int l = 0; l < 4; l++) {
                stack4[0][l] = rcy[vi + l];
                stack4[1][l] = rcx[vi + l];
                stack4[2][l] = rcnt[vi + l];
                stack4[3][l] = ry[vi + l];
                stack4[4][l] = rx[vi + l];
                m4[l] = gm4[vi + l];
            }
            int sp = 5;
            double comp4[4][4] = {{0}};
            int n_out = fn->n_out;
            ps_prog_exec4_range(prog, pair_pc + 1, prog->code_len, stack4, is_bool4, &sp, comp4, n_out);
            if (fn->range) {
                for (int j = 0; j < n_out; j++) {
                    double r0 = fn->range[2 * j], r1 = fn->range[2 * j + 1];
                    double lo = r0 <= r1 ? r0 : r1, hi = r0 <= r1 ? r1 : r0;
                    for (int l = 0; l < 4; l++) comp4[j][l] = bp_clampd(comp4[j][l], lo, hi);
                }
            }
            for (int l = 0; l < 4; l++) {
                double lc[4] = {comp4[0][l], comp4[1][l], comp4[2][l], comp4[3][l]};
                float sr, sg, sb;
                sh_comp_to_rgb(ctx->cs_kind, lc, n_comp, &sr, &sg, &sb);
                if (epi_cnt_only) {
                    double cl = rcnt[vi + l];
                    uint32_t slot = (uint32_t)((uint64_t)(int64_t)cl * 2654435761u >> 26) & 63u;
                    epi_cache[slot].cnt = cl;
                    epi_cache[slot].r = sr;
                    epi_cache[slot].g = sg;
                    epi_cache[slot].b = sb;
                    epi_cache[slot].valid = 1;
                }
                sh_write_pixel(surf, row_off + px + l, sr, sg, sb, m4[l], fast_opaque, ctx->alpha, ctx->bm);
            }
            vi += 4;
        }
    }
    return true;
}
#endif

#if defined(__aarch64__)
/* Zero-spill 8-lane multi-chunk (32 steps/chunk) speculative inner kernel for
 * x_mode == 2 (!use_abs). Keeps x0..x3, y0..y3, cx0..cx3, cy0..cy3, v_m2, v_rad
 * in NEON registers across chunks. Returns total steps completed (multiple of 32)
 * with (lx8, ly8) updated to the last safe chunk boundary. */
__attribute__((noinline))
static uint32_t esc_step_many_x2_a64(double *lx8, double *ly8,
                                     const double *lcx8, const double *lcy8,
                                     double m2, double rad, uint32_t max_chunks) {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
    float64x2_t x0 = vld1q_f64(lx8 + 0), x1 = vld1q_f64(lx8 + 2), x2 = vld1q_f64(lx8 + 4), x3 = vld1q_f64(lx8 + 6);
    float64x2_t y0 = vld1q_f64(ly8 + 0), y1 = vld1q_f64(ly8 + 2), y2 = vld1q_f64(ly8 + 4), y3 = vld1q_f64(ly8 + 6);
    const float64x2_t cx0 = vld1q_f64(lcx8 + 0), cx1 = vld1q_f64(lcx8 + 2), cx2 = vld1q_f64(lcx8 + 4), cx3 = vld1q_f64(lcx8 + 6);
    const float64x2_t cy0 = vld1q_f64(lcy8 + 0), cy1 = vld1q_f64(lcy8 + 2), cy2 = vld1q_f64(lcy8 + 4), cy3 = vld1q_f64(lcy8 + 6);
    const float64x2_t v_m2 = vdupq_n_f64(m2);
    const float64x2_t v_rad = vdupq_n_f64(rad);
    uint32_t done_chunks = 0u;

    for (uint32_t ch = 0u; ch < max_chunks; ch++) {
        float64x2_t max01 = vdupq_n_f64(0.0);
        float64x2_t max23 = vdupq_n_f64(0.0);
        for (int k = 0; k < 32; k++) {
            float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0)), yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
            float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1)), yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
            max01 = vmaxq_f64(max01, vmaxq_f64(vaddq_f64(xx0, yy0), vaddq_f64(xx1, yy1)));
            x0 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y0, vabsq_f64(x0))), v_m2)), cx0);
            x1 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y1, vabsq_f64(x1))), v_m2)), cx1);
            y0 = vaddq_f64(cy0, bp_exact_f64x2(vsubq_f64(yy0, xx0)));
            y1 = vaddq_f64(cy1, bp_exact_f64x2(vsubq_f64(yy1, xx1)));

            float64x2_t xx2 = bp_exact_f64x2(vmulq_f64(x2, x2)), yy2 = bp_exact_f64x2(vmulq_f64(y2, y2));
            float64x2_t xx3 = bp_exact_f64x2(vmulq_f64(x3, x3)), yy3 = bp_exact_f64x2(vmulq_f64(y3, y3));
            max23 = vmaxq_f64(max23, vmaxq_f64(vaddq_f64(xx2, yy2), vaddq_f64(xx3, yy3)));
            x2 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y2, vabsq_f64(x2))), v_m2)), cx2);
            x3 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y3, vabsq_f64(x3))), v_m2)), cx3);
            y2 = vaddq_f64(cy2, bp_exact_f64x2(vsubq_f64(yy2, xx2)));
            y3 = vaddq_f64(cy3, bp_exact_f64x2(vsubq_f64(yy3, xx3)));
        }
        float64x2_t max_r2 = vmaxq_f64(max01, max23);
        if (__builtin_expect(vminvq_u32(vreinterpretq_u32_u64(vcltq_f64(max_r2, v_rad))) == 0u, 0)) {
            break;
        }
        vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
        vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
        done_chunks++;
    }
    return done_chunks << 5;
}

/* 8-lane NEON row-batched lane-refilling kernel for single-loop escape-time
 * fractals (e.g. oraculo) when (x, y) are dead after the loop. Refills any
 * escaped or Brent-converged lane immediately so all 8 lanes stay busy. */
__attribute__((noinline))
static void exec_escape_row_a64(const repeat_if_info *ri, int x_mode, int n_px,
                                double x_init, double y_init, double cnt_init,
                                const double *rcx, const double *rcy, double *rcnt) {
#if defined(__clang__)
#pragma clang fp contract(off)
#pragma clang fp reassociate(off)
#endif
    if (n_px <= 0) return;
    const uint32_t rep_u32 = (uint32_t)ri->repeat_count;
    const float64x2_t v_rad = vdupq_n_f64(ri->consts[0]);
    const float64x2_t v_m2  = vdupq_n_f64(ri->consts[1]);
    const float64x2_t v_eps = vdupq_n_f64(1e-15);
    const double rad_s = ri->consts[0], m2_s = ri->consts[1];

    /* Compute pixel step for lazy 16x16 forward-invariant tile proving */
    double tile_bw = 0.0;
    if (n_px >= 2 && rep_u32 >= 256u) {
        double step = fabs(rcx[1] - rcx[0]);
        if (step < 1e-9) step = fabs(rcy[1] - rcy[0]);
        if (step > 1e-9 && step < 0.25) tile_bw = step * 16.0;
    }
    esc_region_cache *G = &g_esc_reg;

    int q_stack[1024];
    double qx_stack[1024], qy_stack[1024];
    int *queue = (n_px <= 1024) ? q_stack : (int *)malloc((size_t)n_px * sizeof(int));
    double *qx_init = (n_px <= 1024) ? qx_stack : (double *)malloc((size_t)n_px * sizeof(double));
    double *qy_init = (n_px <= 1024) ? qy_stack : (double *)malloc((size_t)n_px * sizeof(double));
    if (!queue || !qx_init || !qy_init) {
        if (queue && queue != q_stack) free(queue);
        if (qx_init && qx_init != qx_stack) free(qx_init);
        if (qy_init && qy_init != qy_stack) free(qy_init);
        return;
    }
    int q_len = 0;
    uint32_t start_left = rep_u32;
    uint32_t start_bpow = 16u;

    /* Fast Phase-A pre-pass (it = 0..15) for x_mode == 2: retires ~75% exterior
     * pixels and ~13% period-1 interior pixels (via Newton at it=16) without ever
     * touching the Brent lane-refilling loop or interrupting long-running lanes. */
    if (x_mode == 2 && rep_u32 >= 64u) {
        start_left = rep_u32 - 16u;
        start_bpow = 32u;
        const float64x2_t vx_init = vdupq_n_f64(x_init);
        const float64x2_t vy_init = vdupq_n_f64(y_init);
        const double inv_bw = (tile_bw > 0.0) ? (1.0 / tile_bw) : 0.0;
        int i = 0;
        for (; i + 8 <= n_px; i += 8) {
            uint32_t act_p[8] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
            uint32_t alive_mask = 0xFFu;
            if (tile_bw > 0.0 && G->ri == ri) {
                for (int l = 0; l < 8; l++) {
                    double u = rcx[i + l], v = rcy[i + l];
                    if (u > -2.5 && u < 2.5 && v > -2.5 && v < 2.5) {
                        int64_t bx = (int64_t)floor(u * inv_bw);
                        int64_t by = (int64_t)floor(v * inv_bw);
                        uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                        esc_tile_entry *te = &G->tiles[tslot];
                        if (te->res == 1 && te->bx == bx && te->by == by &&
                            u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                            rcnt[i + l] = cnt_init + (double)rep_u32;
                            act_p[l] = 0u;
                            alive_mask &= ~(1u << l);
                        }
                    }
                }
                if (alive_mask == 0u) continue;
            }
            float64x2_t px0 = vx_init, px1 = vx_init, px2 = vx_init, px3 = vx_init;
            float64x2_t py0 = vy_init, py1 = vy_init, py2 = vy_init, py3 = vy_init;
            const float64x2_t pcx0 = vld1q_f64(rcx + i + 0), pcx1 = vld1q_f64(rcx + i + 2);
            const float64x2_t pcx2 = vld1q_f64(rcx + i + 4), pcx3 = vld1q_f64(rcx + i + 6);
            const float64x2_t pcy0 = vld1q_f64(rcy + i + 0), pcy1 = vld1q_f64(rcy + i + 2);
            const float64x2_t pcy2 = vld1q_f64(rcy + i + 4), pcy3 = vld1q_f64(rcy + i + 6);
            uint32x4_t pa01 = vld1q_u32(act_p), pa23 = vld1q_u32(act_p + 4);
            for (int it = 0; it < 16; it++) {
                float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(px0, px0)), yy0 = bp_exact_f64x2(vmulq_f64(py0, py0));
                float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(px1, px1)), yy1 = bp_exact_f64x2(vmulq_f64(py1, py1));
                float64x2_t xx2 = bp_exact_f64x2(vmulq_f64(px2, px2)), yy2 = bp_exact_f64x2(vmulq_f64(py2, py2));
                float64x2_t xx3 = bp_exact_f64x2(vmulq_f64(px3, px3)), yy3 = bp_exact_f64x2(vmulq_f64(py3, py3));
                uint64x2_t r0 = vcltq_f64(vaddq_f64(xx0, yy0), v_rad);
                uint64x2_t r1 = vcltq_f64(vaddq_f64(xx1, yy1), v_rad);
                uint64x2_t r2 = vcltq_f64(vaddq_f64(xx2, yy2), v_rad);
                uint64x2_t r3 = vcltq_f64(vaddq_f64(xx3, yy3), v_rad);
                uint32x4_t r01 = vuzp1q_u32(vreinterpretq_u32_u64(r0), vreinterpretq_u32_u64(r1));
                uint32x4_t r23 = vuzp1q_u32(vreinterpretq_u32_u64(r2), vreinterpretq_u32_u64(r3));
                uint32x4_t esc01 = vbicq_u32(pa01, r01);
                uint32x4_t esc23 = vbicq_u32(pa23, r23);
                if (__builtin_expect(vmaxvq_u32(vorrq_u32(esc01, esc23)) != 0u, 0)) {
                    uint32_t em[8];
                    vst1q_u32(em, esc01); vst1q_u32(em + 4, esc23);
                    for (int l = 0; l < 8; l++) {
                        if (em[l]) {
                            rcnt[i + l] = cnt_init + (double)it;
                            act_p[l] = 0u;
                            alive_mask &= ~(1u << l);
                        }
                    }
                    if (alive_mask == 0u) break;
                    pa01 = vld1q_u32(act_p); pa23 = vld1q_u32(act_p + 4);
                }
                px0 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(py0, vabsq_f64(px0))), v_m2)), pcx0);
                px1 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(py1, vabsq_f64(px1))), v_m2)), pcx1);
                px2 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(py2, vabsq_f64(px2))), v_m2)), pcx2);
                px3 = vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(py3, vabsq_f64(px3))), v_m2)), pcx3);
                py0 = vaddq_f64(pcy0, bp_exact_f64x2(vsubq_f64(yy0, xx0)));
                py1 = vaddq_f64(pcy1, bp_exact_f64x2(vsubq_f64(yy1, xx1)));
                py2 = vaddq_f64(pcy2, bp_exact_f64x2(vsubq_f64(yy2, xx2)));
                py3 = vaddq_f64(pcy3, bp_exact_f64x2(vsubq_f64(yy3, xx3)));
            }
            if (alive_mask != 0u) {
                double sx8[8], sy8[8];
                vst1q_f64(sx8 + 0, px0); vst1q_f64(sx8 + 2, px1); vst1q_f64(sx8 + 4, px2); vst1q_f64(sx8 + 6, px3);
                vst1q_f64(sy8 + 0, py0); vst1q_f64(sy8 + 2, py1); vst1q_f64(sy8 + 4, py2); vst1q_f64(sy8 + 6, py3);
                uint32_t m = alive_mask;
                while (m) {
                    int l = __builtin_ctz(m);
                    m &= m - 1u;
                    int id = i + l;
                    if (esc_newton_fixed_point(2, false, m2_s, rad_s, sx8[l], sy8[l], rcx[id], rcy[id])) {
                        rcnt[id] = cnt_init + (double)rep_u32;
                    } else {
                        queue[q_len] = id;
                        qx_init[q_len] = sx8[l];
                        qy_init[q_len] = sy8[l];
                        q_len++;
                    }
                }
            }
        }
        /* Tail < 8 pixels */
        for (; i < n_px; i++) {
            double sx = x_init, sy = y_init, scx = rcx[i], scy = rcy[i];
            bool esc = false;
            for (int it = 0; it < 16; it++) {
                double xx = bp_exact_mul(sx, sx), yy = bp_exact_mul(sy, sy);
                if (!(bp_exact_step(xx + yy) < rad_s)) {
                    rcnt[i] = cnt_init + (double)it;
                    esc = true;
                    break;
                }
                sx = bp_exact_step(bp_exact_mul(m2_s, bp_exact_mul(sy, fabs(sx))) + scx);
                sy = bp_exact_step(scy + bp_exact_sub(yy, xx));
            }
            if (!esc) {
                if (esc_newton_fixed_point(2, false, m2_s, rad_s, sx, sy, scx, scy)) {
                    rcnt[i] = cnt_init + (double)rep_u32;
                } else {
                    queue[q_len] = i;
                    qx_init[q_len] = sx;
                    qy_init[q_len] = sy;
                    q_len++;
                }
            }
        }
    } else if (tile_bw > 0.0 && G->ri == ri) {
        double inv_bw = 1.0 / tile_bw;
        for (int i = 0; i < n_px; i++) {
            double u = rcx[i], v = rcy[i];
            if (u > -2.5 && u < 2.5 && v > -2.5 && v < 2.5) {
                int64_t bx = (int64_t)floor(u * inv_bw);
                int64_t by = (int64_t)floor(v * inv_bw);
                uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                esc_tile_entry *te = &G->tiles[tslot];
                if (te->res == 1 && te->bx == bx && te->by == by &&
                    u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                    rcnt[i] = cnt_init + (double)rep_u32;
                    continue;
                }
            }
            queue[q_len] = i;
            qx_init[q_len] = x_init;
            qy_init[q_len] = y_init;
            q_len++;
        }
    } else {
        for (int i = 0; i < n_px; i++) {
            queue[q_len] = i;
            qx_init[q_len] = x_init;
            qy_init[q_len] = y_init;
            q_len++;
        }
    }
    if (q_len == 0) {
        if (queue != q_stack) free(queue);
        if (qx_init != qx_stack) free(qx_init);
        if (qy_init != qy_stack) free(qy_init);
        return;
    }

    int pid8[8];
    double lx8[8], ly8[8], lsx8[8], lsy8[8], lcx8[8], lcy8[8];
    uint32_t lleft8[8], lbpow8[8], lbrem8[8], act8[8];
    uint32_t lactive8 = 0u;
    int next_px = 0;

    for (int l = 0; l < 8; l++) {
        if (next_px < q_len) {
            int qi = next_px++;
            int id = queue[qi];
            pid8[l] = id;
            lx8[l] = lsx8[l] = qx_init[qi];
            ly8[l] = lsy8[l] = qy_init[qi];
            lcx8[l] = rcx[id];
            lcy8[l] = rcy[id];
            lleft8[l] = start_left;
            lbpow8[l] = start_bpow;
            lbrem8[l] = start_bpow;
            act8[l] = ~0u;
            lactive8 |= (1u << l);
        } else {
            pid8[l] = -1;
            lx8[l] = lsx8[l] = 0.0;
            ly8[l] = lsy8[l] = 0.0;
            lcx8[l] = 0.0;
            lcy8[l] = 0.0;
            lleft8[l] = 0x7FFFFFFFu;
            lbpow8[l] = 16u;
            lbrem8[l] = 0x7FFFFFFFu;
            act8[l] = 0u;
        }
    }

    float64x2_t x0 = vld1q_f64(lx8 + 0), x1 = vld1q_f64(lx8 + 2), x2 = vld1q_f64(lx8 + 4), x3 = vld1q_f64(lx8 + 6);
    float64x2_t y0 = vld1q_f64(ly8 + 0), y1 = vld1q_f64(ly8 + 2), y2 = vld1q_f64(ly8 + 4), y3 = vld1q_f64(ly8 + 6);
    float64x2_t cx0 = vld1q_f64(lcx8 + 0), cx1 = vld1q_f64(lcx8 + 2), cx2 = vld1q_f64(lcx8 + 4), cx3 = vld1q_f64(lcx8 + 6);
    float64x2_t cy0 = vld1q_f64(lcy8 + 0), cy1 = vld1q_f64(lcy8 + 2), cy2 = vld1q_f64(lcy8 + 4), cy3 = vld1q_f64(lcy8 + 6);
    float64x2_t sx0 = x0, sx1 = x1, sx2 = x2, sx3 = x3;
    float64x2_t sy0 = y0, sy1 = y1, sy2 = y2, sy3 = y3;
    uint32x4_t left01 = vld1q_u32(lleft8), left23 = vld1q_u32(lleft8 + 4);
    uint32x4_t brem01 = vld1q_u32(lbrem8), brem23 = vld1q_u32(lbrem8 + 4);
    uint32x4_t act01  = vld1q_u32(act8),   act23  = vld1q_u32(act8 + 4);

#define ESC_ROW_STEP_X(X, Y, CX) ( \
    x_mode == 2 ? bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64((Y), vabsq_f64((X)))), v_m2)), (CX))) : \
    x_mode == 1 ? bp_exact_f64x2(vaddq_f64(vabsq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64((Y), (X))), v_m2))), (CX))) : \
    x_mode == 0 ? bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64((Y), (X))), v_m2)), (CX))) : \
    x_mode == 3 ? bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(vabsq_f64((Y)), (X))), v_m2)), (CX))) : \
                  bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(vabsq_f64((Y)), vabsq_f64((X)))), v_m2)), (CX))) )

    while (lactive8 != 0u) {
        if (next_px >= q_len && (lactive8 & (lactive8 - 1u)) == 0u) {
            vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
            vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
            vst1q_u32(lleft8, left01); vst1q_u32(lleft8 + 4, left23);
            int l = __builtin_ctz(lactive8);
            double sx = lx8[l], sy = ly8[l], scx = lcx8[l], scy = lcy8[l];
            double snx = lsx8[l], sny = lsy8[l];
            uint32_t left = lleft8[l], bpow = lbpow8[l], brem = lbrem8[l];
            double res_cnt = cnt_init + (double)rep_u32;
            while (left > 0u) {
                double xx = bp_exact_mul(sx, sx), yy = bp_exact_mul(sy, sy);
                if (!(bp_exact_step(xx + yy) < rad_s)) {
                    res_cnt = cnt_init + (double)(rep_u32 - left);
                    break;
                }
                double ax = (x_mode == 2 || x_mode == 4) ? fabs(sx) : sx;
                double ay = (x_mode == 3 || x_mode == 4) ? fabs(sy) : sy;
                double t = bp_exact_mul(m2_s, bp_exact_mul(ay, ax));
                if (x_mode == 1) t = fabs(t);
                sx = bp_exact_step(t + scx);
                sy = bp_exact_step(scy + bp_exact_sub(yy, xx));
                left--;
                brem--;
                if (fabs(sx - snx) <= 1e-15 && fabs(sy - sny) <= 1e-15 && left <= rep_u32 - 16u) break;
                if (brem == 0u) {
                    snx = sx; sny = sy;
                    bpow <<= 1; brem = bpow;
                }
            }
            rcnt[pid8[l]] = res_cnt;
            break;
        }

        uint32_t min_left = vminvq_u32(vminq_u32(left01, left23));
        uint32_t min_brem = vminvq_u32(vminq_u32(brem01, brem23));
        uint32_t min_lb = min_left < min_brem ? min_left : min_brem;
        if (min_left > 32u && min_lb >= 32u) {
            /* Save (x, y) to stack so rewind state costs 0 NEON registers inside the loop */
            vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
            vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
            uint32_t done_steps = 0u;
            if (x_mode == 2) {
                uint32_t max_ch = (min_left - 1u < min_brem ? min_left - 1u : min_brem) >> 5;
                if (max_ch > 32u) max_ch = 32u;
                done_steps = esc_step_many_x2_a64(lx8, ly8, lcx8, lcy8, m2_s, rad_s, max_ch);
                if (done_steps > 0u) {
                    x0 = vld1q_f64(lx8 + 0); x1 = vld1q_f64(lx8 + 2); x2 = vld1q_f64(lx8 + 4); x3 = vld1q_f64(lx8 + 6);
                    y0 = vld1q_f64(ly8 + 0); y1 = vld1q_f64(ly8 + 2); y2 = vld1q_f64(ly8 + 4); y3 = vld1q_f64(ly8 + 6);
                }
            } else {
                float64x2_t max_r2 = vdupq_n_f64(0.0);
                for (int k = 0; k < 32; k++) {
                    float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0)), yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
                    float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1)), yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
                    float64x2_t xx2 = bp_exact_f64x2(vmulq_f64(x2, x2)), yy2 = bp_exact_f64x2(vmulq_f64(y2, y2));
                    float64x2_t xx3 = bp_exact_f64x2(vmulq_f64(x3, x3)), yy3 = bp_exact_f64x2(vmulq_f64(y3, y3));
                    float64x2_t m01 = vmaxq_f64(bp_exact_f64x2(vaddq_f64(xx0, yy0)), bp_exact_f64x2(vaddq_f64(xx1, yy1)));
                    float64x2_t m23 = vmaxq_f64(bp_exact_f64x2(vaddq_f64(xx2, yy2)), bp_exact_f64x2(vaddq_f64(xx3, yy3)));
                    max_r2 = vmaxq_f64(max_r2, vmaxq_f64(m01, m23));
                    x0 = ESC_ROW_STEP_X(x0, y0, cx0);
                    x1 = ESC_ROW_STEP_X(x1, y1, cx1);
                    x2 = ESC_ROW_STEP_X(x2, y2, cx2);
                    x3 = ESC_ROW_STEP_X(x3, y3, cx3);
                    y0 = bp_exact_f64x2(vaddq_f64(cy0, bp_exact_f64x2(vsubq_f64(yy0, xx0))));
                    y1 = bp_exact_f64x2(vaddq_f64(cy1, bp_exact_f64x2(vsubq_f64(yy1, xx1))));
                    y2 = bp_exact_f64x2(vaddq_f64(cy2, bp_exact_f64x2(vsubq_f64(yy2, xx2))));
                    y3 = bp_exact_f64x2(vaddq_f64(cy3, bp_exact_f64x2(vsubq_f64(yy3, xx3))));
                }
                if (vminvq_u32(vreinterpretq_u32_u64(vcltq_f64(max_r2, v_rad))) != 0u) done_steps = 32u;
            }
            if (__builtin_expect(done_steps > 0u, 1)) {
                uint32x4_t vds = vdupq_n_u32(done_steps);
                uint32x4_t d01 = vandq_u32(vds, act01), d23 = vandq_u32(vds, act23);
                left01 = vsubq_u32(left01, d01); left23 = vsubq_u32(left23, d23);
                brem01 = vsubq_u32(brem01, d01); brem23 = vsubq_u32(brem23, d23);
                uint64x2_t e0 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x0, sx0)), v_eps),
                                          vcleq_f64(vabsq_f64(vsubq_f64(y0, sy0)), v_eps));
                uint64x2_t e1 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x1, sx1)), v_eps),
                                          vcleq_f64(vabsq_f64(vsubq_f64(y1, sy1)), v_eps));
                uint64x2_t e2 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x2, sx2)), v_eps),
                                          vcleq_f64(vabsq_f64(vsubq_f64(y2, sy2)), v_eps));
                uint64x2_t e3 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x3, sx3)), v_eps),
                                          vcleq_f64(vabsq_f64(vsubq_f64(y3, sy3)), v_eps));
                uint32x4_t eq01 = vandq_u32(vuzp1q_u32(vreinterpretq_u32_u64(e0), vreinterpretq_u32_u64(e1)), act01);
                uint32x4_t eq23 = vandq_u32(vuzp1q_u32(vreinterpretq_u32_u64(e2), vreinterpretq_u32_u64(e3)), act23);
                uint32x4_t sn01 = vandq_u32(vceqzq_u32(brem01), act01);
                uint32x4_t sn23 = vandq_u32(vceqzq_u32(brem23), act23);
                if (__builtin_expect(vmaxvq_u32(vorrq_u32(vorrq_u32(eq01, eq23), vorrq_u32(sn01, sn23))) == 0u, 1)) {
                    continue;
                }
                /* Handle Brent cycle retirement and/or snapshot at chunk boundary */
                uint32_t eqm[8], snm[8];
                vst1q_u32(eqm, eq01); vst1q_u32(eqm + 4, eq23);
                vst1q_u32(snm, sn01); vst1q_u32(snm + 4, sn23);
                vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
                vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
                vst1q_u32(lleft8, left01); vst1q_u32(lleft8 + 4, left23);
                vst1q_u32(lbrem8, brem01); vst1q_u32(lbrem8 + 4, brem23);
                bool any_upd = false;
                for (int l = 0; l < 8; l++) {
                    bool finished = false;
                    if (eqm[l] && lleft8[l] <= rep_u32 - 16u) {
                        rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                        finished = true;
                    } else if (snm[l]) {
                        lsx8[l] = lx8[l];
                        lsy8[l] = ly8[l];
                        lbpow8[l] <<= 1;
                        lbrem8[l] = lbpow8[l];
                        any_upd = true;
                        if ((lbpow8[l] == 32u || lbpow8[l] == 64u || lbpow8[l] == 256u) && lleft8[l] >= 64u &&
                            esc_newton_fixed_point(x_mode, false, m2_s, rad_s, lx8[l], ly8[l], lcx8[l], lcy8[l])) {
                            rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                            finished = true;
                        } else if (lbpow8[l] == 64u && lleft8[l] >= 128u && tile_bw > 0.0 &&
                                   lcx8[l] > -2.5 && lcx8[l] < 2.5 && lcy8[l] > -2.5 && lcy8[l] < 2.5) {
                            double u = lcx8[l], v = lcy8[l];
                            int64_t bx = (int64_t)floor(u / tile_bw);
                            int64_t by = (int64_t)floor(v / tile_bw);
                            uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                            esc_tile_entry *te = &G->tiles[tslot];
                            bool proved = false;
                            if (G->ri == ri && te->res != 0 && te->bx == bx && te->by == by &&
                                u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                                proved = (te->res == 1);
                            } else {
                                double tu0 = (double)bx * tile_bw, tu1 = tu0 + tile_bw;
                                double tv0 = (double)by * tile_bw, tv1 = tv0 + tile_bw;
                                proved = esc_region_prove(ri, x_mode, false, m2_s, rad_s,
                                                          x_init, y_init, tu0, tu1, tv0, tv1, 1500);
                                te = &G->tiles[tslot];
                                te->bx = bx; te->by = by;
                                te->u0 = tu0; te->u1 = tu1;
                                te->v0 = tv0; te->v1 = tv1;
                                te->res = proved ? 1 : -1;
                            }
                            if (proved) {
                                rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                                finished = true;
                            }
                        }
                    }
                    if (finished) {
                        any_upd = true;
                        int nid = -1, nqi = -1;
                        while (next_px < q_len) {
                            int qi = next_px++;
                            int cand = queue[qi];
                            if (tile_bw > 0.0 && G->ri == ri) {
                                double u = rcx[cand], v = rcy[cand];
                                if (u > -2.5 && u < 2.5 && v > -2.5 && v < 2.5) {
                                    int64_t bx = (int64_t)floor(u / tile_bw);
                                    int64_t by = (int64_t)floor(v / tile_bw);
                                    uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                                    esc_tile_entry *te = &G->tiles[tslot];
                                    if (te->res == 1 && te->bx == bx && te->by == by &&
                                        u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                                        rcnt[cand] = cnt_init + (double)rep_u32;
                                        continue;
                                    }
                                }
                            }
                            nid = cand;
                            nqi = qi;
                            break;
                        }
                        if (nid >= 0) {
                            pid8[l] = nid;
                            lx8[l] = lsx8[l] = qx_init[nqi];
                            ly8[l] = lsy8[l] = qy_init[nqi];
                            lcx8[l] = rcx[nid];
                            lcy8[l] = rcy[nid];
                            lleft8[l] = start_left;
                            lbpow8[l] = start_bpow;
                            lbrem8[l] = start_bpow;
                            act8[l] = ~0u;
                        } else {
                            pid8[l] = -1;
                            lx8[l] = lsx8[l] = 0.0;
                            ly8[l] = lsy8[l] = 0.0;
                            lcx8[l] = 0.0;
                            lcy8[l] = 0.0;
                            act8[l] = 0u;
                            lactive8 &= ~(1u << l);
                            lleft8[l] = 0x7FFFFFFFu;
                            lbrem8[l] = 0x7FFFFFFFu;
                        }
                    }
                }
                if (any_upd) {
                    x0 = vld1q_f64(lx8 + 0); x1 = vld1q_f64(lx8 + 2); x2 = vld1q_f64(lx8 + 4); x3 = vld1q_f64(lx8 + 6);
                    y0 = vld1q_f64(ly8 + 0); y1 = vld1q_f64(ly8 + 2); y2 = vld1q_f64(ly8 + 4); y3 = vld1q_f64(ly8 + 6);
                    sx0 = vld1q_f64(lsx8 + 0); sx1 = vld1q_f64(lsx8 + 2); sx2 = vld1q_f64(lsx8 + 4); sx3 = vld1q_f64(lsx8 + 6);
                    sy0 = vld1q_f64(lsy8 + 0); sy1 = vld1q_f64(lsy8 + 2); sy2 = vld1q_f64(lsy8 + 4); sy3 = vld1q_f64(lsy8 + 6);
                    cx0 = vld1q_f64(lcx8 + 0); cx1 = vld1q_f64(lcx8 + 2); cx2 = vld1q_f64(lcx8 + 4); cx3 = vld1q_f64(lcx8 + 6);
                    cy0 = vld1q_f64(lcy8 + 0); cy1 = vld1q_f64(lcy8 + 2); cy2 = vld1q_f64(lcy8 + 4); cy3 = vld1q_f64(lcy8 + 6);
                    left01 = vld1q_u32(lleft8); left23 = vld1q_u32(lleft8 + 4);
                    brem01 = vld1q_u32(lbrem8); brem23 = vld1q_u32(lbrem8 + 4);
                    act01  = vld1q_u32(act8);   act23  = vld1q_u32(act8 + 4);
                }
                continue;
            }
            /* At least one lane escaped within the 32-step block: rewind from stack and run 1-by-1 */
            x0 = vld1q_f64(lx8 + 0); x1 = vld1q_f64(lx8 + 2); x2 = vld1q_f64(lx8 + 4); x3 = vld1q_f64(lx8 + 6);
            y0 = vld1q_f64(ly8 + 0); y1 = vld1q_f64(ly8 + 2); y2 = vld1q_f64(ly8 + 4); y3 = vld1q_f64(ly8 + 6);
        }

        float64x2_t xx0 = bp_exact_f64x2(vmulq_f64(x0, x0)), yy0 = bp_exact_f64x2(vmulq_f64(y0, y0));
        float64x2_t xx1 = bp_exact_f64x2(vmulq_f64(x1, x1)), yy1 = bp_exact_f64x2(vmulq_f64(y1, y1));
        float64x2_t xx2 = bp_exact_f64x2(vmulq_f64(x2, x2)), yy2 = bp_exact_f64x2(vmulq_f64(y2, y2));
        float64x2_t xx3 = bp_exact_f64x2(vmulq_f64(x3, x3)), yy3 = bp_exact_f64x2(vmulq_f64(y3, y3));

        uint64x2_t r0 = vcltq_f64(bp_exact_f64x2(vaddq_f64(xx0, yy0)), v_rad);
        uint64x2_t r1 = vcltq_f64(bp_exact_f64x2(vaddq_f64(xx1, yy1)), v_rad);
        uint64x2_t r2 = vcltq_f64(bp_exact_f64x2(vaddq_f64(xx2, yy2)), v_rad);
        uint64x2_t r3 = vcltq_f64(bp_exact_f64x2(vaddq_f64(xx3, yy3)), v_rad);
        uint32x4_t r01 = vuzp1q_u32(vreinterpretq_u32_u64(r0), vreinterpretq_u32_u64(r1));
        uint32x4_t r23 = vuzp1q_u32(vreinterpretq_u32_u64(r2), vreinterpretq_u32_u64(r3));

        if (x_mode == 2) {
            x0 = bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y0, vabsq_f64(x0))), v_m2)), cx0));
            x1 = bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y1, vabsq_f64(x1))), v_m2)), cx1));
            x2 = bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y2, vabsq_f64(x2))), v_m2)), cx2));
            x3 = bp_exact_f64x2(vaddq_f64(bp_exact_f64x2(vmulq_f64(bp_exact_f64x2(vmulq_f64(y3, vabsq_f64(x3))), v_m2)), cx3));
        } else {
            x0 = ESC_ROW_STEP_X(x0, y0, cx0);
            x1 = ESC_ROW_STEP_X(x1, y1, cx1);
            x2 = ESC_ROW_STEP_X(x2, y2, cx2);
            x3 = ESC_ROW_STEP_X(x3, y3, cx3);
        }
        y0 = bp_exact_f64x2(vaddq_f64(cy0, bp_exact_f64x2(vsubq_f64(yy0, xx0))));
        y1 = bp_exact_f64x2(vaddq_f64(cy1, bp_exact_f64x2(vsubq_f64(yy1, xx1))));
        y2 = bp_exact_f64x2(vaddq_f64(cy2, bp_exact_f64x2(vsubq_f64(yy2, xx2))));
        y3 = bp_exact_f64x2(vaddq_f64(cy3, bp_exact_f64x2(vsubq_f64(yy3, xx3))));

        left01 = vaddq_u32(left01, act01); left23 = vaddq_u32(left23, act23);
        brem01 = vaddq_u32(brem01, act01); brem23 = vaddq_u32(brem23, act23);

        uint64x2_t e0 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x0, sx0)), v_eps),
                                  vcleq_f64(vabsq_f64(vsubq_f64(y0, sy0)), v_eps));
        uint64x2_t e1 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x1, sx1)), v_eps),
                                  vcleq_f64(vabsq_f64(vsubq_f64(y1, sy1)), v_eps));
        uint64x2_t e2 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x2, sx2)), v_eps),
                                  vcleq_f64(vabsq_f64(vsubq_f64(y2, sy2)), v_eps));
        uint64x2_t e3 = vandq_u64(vcleq_f64(vabsq_f64(vsubq_f64(x3, sx3)), v_eps),
                                  vcleq_f64(vabsq_f64(vsubq_f64(y3, sy3)), v_eps));
        uint32x4_t eq01 = vuzp1q_u32(vreinterpretq_u32_u64(e0), vreinterpretq_u32_u64(e1));
        uint32x4_t eq23 = vuzp1q_u32(vreinterpretq_u32_u64(e2), vreinterpretq_u32_u64(e3));
        uint32x4_t done01 = vceqzq_u32(left01), done23 = vceqzq_u32(left23);
        uint32x4_t snap01 = vceqzq_u32(brem01), snap23 = vceqzq_u32(brem23);

        uint32x4_t rare01 = vandq_u32(act01, vornq_u32(vorrq_u32(vorrq_u32(eq01, done01), snap01), r01));
        uint32x4_t rare23 = vandq_u32(act23, vornq_u32(vorrq_u32(vorrq_u32(eq23, done23), snap23), r23));
        if (__builtin_expect(vmaxvq_u32(vorrq_u32(rare01, rare23)) != 0u, 0)) {
            uint32_t sm[8], eqm[8], dm[8], snm[8];
            vst1q_u32(sm,  vbicq_u32(act01, r01));      vst1q_u32(sm + 4,  vbicq_u32(act23, r23));
            vst1q_u32(eqm, vandq_u32(eq01, act01));     vst1q_u32(eqm + 4, vandq_u32(eq23, act23));
            vst1q_u32(dm,  vandq_u32(done01, act01));   vst1q_u32(dm + 4,  vandq_u32(done23, act23));
            vst1q_u32(snm, vandq_u32(snap01, act01));   vst1q_u32(snm + 4, vandq_u32(snap23, act23));
            vst1q_f64(lx8 + 0, x0); vst1q_f64(lx8 + 2, x1); vst1q_f64(lx8 + 4, x2); vst1q_f64(lx8 + 6, x3);
            vst1q_f64(ly8 + 0, y0); vst1q_f64(ly8 + 2, y1); vst1q_f64(ly8 + 4, y2); vst1q_f64(ly8 + 6, y3);
            vst1q_u32(lleft8, left01); vst1q_u32(lleft8 + 4, left23);
            vst1q_u32(lbrem8, brem01); vst1q_u32(lbrem8 + 4, brem23);

            for (int l = 0; l < 8; l++) {
                if (!act8[l]) continue;
                bool finished = false;
                if (sm[l]) {
                    rcnt[pid8[l]] = cnt_init + (double)((rep_u32 - 1u) - lleft8[l]);
                    finished = true;
                } else if (dm[l] || (eqm[l] && lleft8[l] <= rep_u32 - 16u)) {
                    rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                    finished = true;
                } else if (snm[l]) {
                    lsx8[l] = lx8[l];
                    lsy8[l] = ly8[l];
                    lbpow8[l] <<= 1;
                    lbrem8[l] = lbpow8[l];
                    if ((lbpow8[l] == 32u || lbpow8[l] == 64u || lbpow8[l] == 256u) && lleft8[l] >= 64u &&
                        esc_newton_fixed_point(x_mode, false, m2_s, rad_s, lx8[l], ly8[l], lcx8[l], lcy8[l])) {
                        rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                        finished = true;
                    } else if (lbpow8[l] == 64u && lleft8[l] >= 128u && tile_bw > 0.0 &&
                               lcx8[l] > -2.5 && lcx8[l] < 2.5 && lcy8[l] > -2.5 && lcy8[l] < 2.5) {
                        double u = lcx8[l], v = lcy8[l];
                        int64_t bx = (int64_t)floor(u / tile_bw);
                        int64_t by = (int64_t)floor(v / tile_bw);
                        uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                        esc_tile_entry *te = &G->tiles[tslot];
                        bool proved = false;
                        if (G->ri == ri && te->res != 0 && te->bx == bx && te->by == by &&
                            u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                            proved = (te->res == 1);
                        } else {
                            double tu0 = (double)bx * tile_bw, tu1 = tu0 + tile_bw;
                            double tv0 = (double)by * tile_bw, tv1 = tv0 + tile_bw;
                            proved = esc_region_prove(ri, x_mode, false, m2_s, rad_s,
                                                      x_init, y_init, tu0, tu1, tv0, tv1, 1500);
                            te = &G->tiles[tslot];
                            te->bx = bx; te->by = by;
                            te->u0 = tu0; te->u1 = tu1;
                            te->v0 = tv0; te->v1 = tv1;
                            te->res = proved ? 1 : -1;
                        }
                        if (proved) {
                            rcnt[pid8[l]] = cnt_init + (double)rep_u32;
                            finished = true;
                        }
                    }
                }
                if (finished) {
                    int nid = -1, nqi = -1;
                    while (next_px < q_len) {
                        int qi = next_px++;
                        int cand = queue[qi];
                        if (tile_bw > 0.0 && G->ri == ri) {
                            double u = rcx[cand], v = rcy[cand];
                            if (u > -2.5 && u < 2.5 && v > -2.5 && v < 2.5) {
                                int64_t bx = (int64_t)floor(u / tile_bw);
                                int64_t by = (int64_t)floor(v / tile_bw);
                                uint32_t tslot = (uint32_t)((uint64_t)bx + (uint64_t)by * 7u) & 63u;
                                esc_tile_entry *te = &G->tiles[tslot];
                                if (te->res == 1 && te->bx == bx && te->by == by &&
                                    u >= te->u0 && u <= te->u1 && v >= te->v0 && v <= te->v1) {
                                    rcnt[cand] = cnt_init + (double)rep_u32;
                                    continue;
                                }
                            }
                        }
                        nid = cand;
                        nqi = qi;
                        break;
                    }
                    if (nid >= 0) {
                        pid8[l] = nid;
                        lx8[l] = lsx8[l] = qx_init[nqi];
                        ly8[l] = lsy8[l] = qy_init[nqi];
                        lcx8[l] = rcx[nid];
                        lcy8[l] = rcy[nid];
                        lleft8[l] = start_left;
                        lbpow8[l] = start_bpow;
                        lbrem8[l] = start_bpow;
                        act8[l] = ~0u;
                    } else {
                        pid8[l] = -1;
                        lx8[l] = lsx8[l] = 0.0;
                        ly8[l] = lsy8[l] = 0.0;
                        lcx8[l] = 0.0;
                        lcy8[l] = 0.0;
                        act8[l] = 0u;
                        lactive8 &= ~(1u << l);
                        lleft8[l] = 0x7FFFFFFFu;
                        lbrem8[l] = 0x7FFFFFFFu;
                    }
                }
            }
            x0 = vld1q_f64(lx8 + 0); x1 = vld1q_f64(lx8 + 2); x2 = vld1q_f64(lx8 + 4); x3 = vld1q_f64(lx8 + 6);
            y0 = vld1q_f64(ly8 + 0); y1 = vld1q_f64(ly8 + 2); y2 = vld1q_f64(ly8 + 4); y3 = vld1q_f64(ly8 + 6);
            sx0 = vld1q_f64(lsx8 + 0); sx1 = vld1q_f64(lsx8 + 2); sx2 = vld1q_f64(lsx8 + 4); sx3 = vld1q_f64(lsx8 + 6);
            sy0 = vld1q_f64(lsy8 + 0); sy1 = vld1q_f64(lsy8 + 2); sy2 = vld1q_f64(lsy8 + 4); sy3 = vld1q_f64(lsy8 + 6);
            cx0 = vld1q_f64(lcx8 + 0); cx1 = vld1q_f64(lcx8 + 2); cx2 = vld1q_f64(lcx8 + 4); cx3 = vld1q_f64(lcx8 + 6);
            cy0 = vld1q_f64(lcy8 + 0); cy1 = vld1q_f64(lcy8 + 2); cy2 = vld1q_f64(lcy8 + 4); cy3 = vld1q_f64(lcy8 + 6);
            left01 = vld1q_u32(lleft8); left23 = vld1q_u32(lleft8 + 4);
            brem01 = vld1q_u32(lbrem8); brem23 = vld1q_u32(lbrem8 + 4);
            act01  = vld1q_u32(act8);   act23  = vld1q_u32(act8 + 4);
        }
    }
#undef ESC_ROW_STEP_X
    if (queue != q_stack) free(queue);
    if (qx_init != qx_stack) free(qx_init);
    if (qy_init != qy_stack) free(qy_init);
}
#endif

/* Row-level fast path for single-loop BC_REPEAT_IF Type 4 shadings (e.g. oraculo):
 * code[0..2] = 3 constant pushes, code[3] = BC_REPEAT_IF (R=5, K=3, cnt at slot 2),
 * followed by a cnt-only epilogue. Bypasses bp_func_eval4/ps_prog_exec4, invokes
 * the ARM64 JIT directly when applicable, and caches epilogue RGB in a 256-entry LUT. */
static bool sh1_try_repeat_if_row(const sh_type1_ctx *ctx, int py, int px_a, int px_b,
                                  bool clip_y_ok, bool fast_opaque, int n_comp, double y_center, int row_off,
                                  double du, double dv) {
    const bp_ps_func *fn = ctx->funcs[0];
    if (!fn || fn->kind != BP_FUNC_TYPE4 || !fn->u.t4.prog || fn->n_in != 2 || fn->n_out > 4 || n_comp > 4)
        return false;
    const bp_ps_prog *prog = fn->u.t4.prog;
    if (prog->code_len <= 4 ||
        prog->code[0].kind != BC_PUSH_NUM ||
        prog->code[1].kind != BC_PUSH_NUM ||
        prog->code[2].kind != BC_PUSH_NUM ||
        prog->code[3].kind != BC_REPEAT_IF)
        return false;
    const repeat_if_info *ri = &prog->repeats[prog->code[3].u.repeat_idx];
    if (!(ri->R == 5 && ri->K == 3 && ri->n_cnt > 0 && ri->cnt_slots[0] == 2))
        return false;
    if (!sh1_epi_is_cnt_only(prog, 3))
        return false;

    bp_surface *surf = ctx->surf;
    const uint8_t *cm = ctx->clip_mask;
    int cw = ctx->clip_w;
    double d0_lo = fn->domain[0] <= fn->domain[1] ? fn->domain[0] : fn->domain[1];
    double d0_hi = fn->domain[0] <= fn->domain[1] ? fn->domain[1] : fn->domain[0];
    double d1_lo = fn->domain[2] <= fn->domain[3] ? fn->domain[2] : fn->domain[3];
    double d1_hi = fn->domain[2] <= fn->domain[3] ? fn->domain[3] : fn->domain[2];

    double v0 = prog->code[0].u.num, v1 = prog->code[1].u.num, v2 = prog->code[2].u.num;
    v4d esc_c0 = (v4d){v0, v0, v0, v0};
    v4d esc_y0 = (v4d){v1, v1, v1, v1};
    v4d esc_x0 = (v4d){v2, v2, v2, v2};

#if BP_PS_HAVE_JIT_A64
    bool direct_a64_jit = (!escape_shape(ri) && ri->jit_fn != NULL && ri->total_regs <= 64);
    _Alignas(16) double reg2[64][2];
    _Alignas(16) double out2[BP_PS_SLOT_MAX][2];
    if (direct_a64_jit) {
        for (int j = 0; j < ri->n_consts; j++) {
            reg2[5 + j][0] = ri->consts[j];
            reg2[5 + j][1] = ri->consts[j];
        }
    }
#endif

    struct { double cnt; float r, g, b; uint8_t valid; } epi_cache[256];
    memset(epi_cache, 0, sizeof(epi_cache));

#if defined(__aarch64__)
    int esc_qk = escape_shape_check_ex(ri, true);
    if (esc_qk > 0 && (esc_qk >> 4) == 0 && ri->repeat_count >= 64 && ri->repeat_count <= 0x7FFFFFFFu) {
        int x_mode = (esc_qk & 0xF) - 1;
        enum { ESC_CHUNK = 1024 };
        double rcx[ESC_CHUNK], rcy[ESC_CHUNK], rcnt[ESC_CHUNK];
        uint8_t gok[ESC_CHUNK / 4];
        uint8_t gm4[ESC_CHUNK];
        for (int base = px_a; base + 4 <= px_b; base += ESC_CHUNK) {
            int cnt = px_b - base;
            if (cnt > ESC_CHUNK) cnt = ESC_CHUNK;
            cnt &= ~3;
            int ng = cnt >> 2;
            int n_valid = 0;
            for (int g = 0; g < ng; g++) {
                int px = base + (g << 2);
                uint8_t m4[4] = {255, 255, 255, 255};
                if (cm) {
                    if (!clip_y_ok || px + 3 >= cw) { gok[g] = 0; continue; }
                    const uint8_t *mp = &cm[py * cw + px];
                    m4[0] = mp[0]; m4[1] = mp[1]; m4[2] = mp[2]; m4[3] = mp[3];
                    if ((m4[0] | m4[1] | m4[2] | m4[3]) == 0) { gok[g] = 2; continue; }
                    if (m4[0] == 0 || m4[1] == 0 || m4[2] == 0 || m4[3] == 0) { gok[g] = 0; continue; }
                }
                double u0, v0_coord;
                bp_mat_apply(ctx->inv, (double)px + 0.5, y_center, &u0, &v0_coord);
                double uu[4] = {u0, u0 + du, u0 + 2.0 * du, u0 + 3.0 * du};
                double vv[4] = {v0_coord, v0_coord + dv, v0_coord + 2.0 * dv, v0_coord + 3.0 * dv};
                bool all_ok = true;
                for (int l = 0; l < 4; l++) {
                    double u = uu[l], v = vv[l];
                    if (ctx->has_bbox) {
                        double sx, sy;
                        bp_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
                        if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) {
                            all_ok = false; break;
                        }
                    }
                    if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) {
                        all_ok = false; break;
                    }
                }
                gok[g] = all_ok ? 1 : 0;
                if (!all_ok) continue;
                for (int l = 0; l < 4; l++) {
                    rcy[n_valid] = bp_clampd(uu[l], d0_lo, d0_hi);
                    rcx[n_valid] = bp_clampd(vv[l], d1_lo, d1_hi);
                    gm4[n_valid] = m4[l];
                    n_valid++;
                }
            }
            if (n_valid > 0) {
                exec_escape_row_a64(ri, x_mode, n_valid, v2, v1, v0, rcx, rcy, rcnt);
            }
            int vi = 0;
            for (int g = 0; g < ng; g++) {
                int px = base + (g << 2);
                if (gok[g] == 2) continue;
                if (gok[g] == 0) {
                    for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                    continue;
                }
                double c0 = rcnt[vi], c1 = rcnt[vi + 1], c2 = rcnt[vi + 2], c3 = rcnt[vi + 3];
                if (c0 == c1 && c0 == c2 && c0 == c3) {
                    uint32_t slot = (uint32_t)(int64_t)c0 & 255u;
                    if (epi_cache[slot].valid && epi_cache[slot].cnt == c0) {
                        float sr = epi_cache[slot].r, sg = epi_cache[slot].g, sb = epi_cache[slot].b;
                        for (int l = 0; l < 4; l++) {
                            sh_write_pixel(surf, row_off + px + l, sr, sg, sb, gm4[vi + l], fast_opaque, ctx->alpha, ctx->bm);
                        }
                        vi += 4;
                        continue;
                    }
                } else {
                    uint32_t s0 = (uint32_t)(int64_t)c0 & 255u;
                    uint32_t s1 = (uint32_t)(int64_t)c1 & 255u;
                    uint32_t s2 = (uint32_t)(int64_t)c2 & 255u;
                    uint32_t s3 = (uint32_t)(int64_t)c3 & 255u;
                    if (epi_cache[s0].valid && epi_cache[s0].cnt == c0 &&
                        epi_cache[s1].valid && epi_cache[s1].cnt == c1 &&
                        epi_cache[s2].valid && epi_cache[s2].cnt == c2 &&
                        epi_cache[s3].valid && epi_cache[s3].cnt == c3) {
                        sh_write_pixel(surf, row_off + px + 0, epi_cache[s0].r, epi_cache[s0].g, epi_cache[s0].b, gm4[vi + 0], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 1, epi_cache[s1].r, epi_cache[s1].g, epi_cache[s1].b, gm4[vi + 1], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 2, epi_cache[s2].r, epi_cache[s2].g, epi_cache[s2].b, gm4[vi + 2], fast_opaque, ctx->alpha, ctx->bm);
                        sh_write_pixel(surf, row_off + px + 3, epi_cache[s3].r, epi_cache[s3].g, epi_cache[s3].b, gm4[vi + 3], fast_opaque, ctx->alpha, ctx->bm);
                        vi += 4;
                        continue;
                    }
                }
                v4d stack4[BP_PS_STACK_MAX];
                uint8_t is_bool4[BP_PS_STACK_MAX][4];
                memset(is_bool4, 0, 5 * 4);
                stack4[0] = (v4d){0, 0, 0, 0};
                stack4[1] = (v4d){0, 0, 0, 0};
                stack4[2] = (v4d){c0, c1, c2, c3};
                stack4[3] = (v4d){0, 0, 0, 0};
                stack4[4] = (v4d){0, 0, 0, 0};
                int sp = 5;
                double comp4[4][4] = {{0}};
                int n_out = fn->n_out;
                ps_prog_exec4_range(prog, 4, prog->code_len, stack4, is_bool4, &sp, comp4, n_out);
                if (fn->range) {
                    for (int j = 0; j < n_out; j++) {
                        double r0 = fn->range[2 * j], r1 = fn->range[2 * j + 1];
                        double lo = r0 <= r1 ? r0 : r1, hi = r0 <= r1 ? r1 : r0;
                        for (int l = 0; l < 4; l++) comp4[j][l] = bp_clampd(comp4[j][l], lo, hi);
                    }
                }
                for (int l = 0; l < 4; l++) {
                    double lc[4] = {comp4[0][l], comp4[1][l], comp4[2][l], comp4[3][l]};
                    float sr, sg, sb;
                    sh_comp_to_rgb(ctx->cs_kind, lc, n_comp, &sr, &sg, &sb);
                    double cl = rcnt[vi + l];
                    uint32_t slot = (uint32_t)(int64_t)cl & 255u;
                    epi_cache[slot].cnt = cl;
                    epi_cache[slot].r = sr;
                    epi_cache[slot].g = sg;
                    epi_cache[slot].b = sb;
                    epi_cache[slot].valid = 1;
                    sh_write_pixel(surf, row_off + px + l, sr, sg, sb, gm4[vi + l], fast_opaque, ctx->alpha, ctx->bm);
                }
                vi += 4;
            }
        }
        return true;
    }
#endif

    for (int px = px_a; px + 4 <= px_b; px += 4) {
        uint8_t m4[4] = {255, 255, 255, 255};
        if (cm) {
            if (!clip_y_ok || px + 3 >= cw) {
                for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                continue;
            }
            const uint8_t *mp = &cm[py * cw + px];
            m4[0] = mp[0]; m4[1] = mp[1]; m4[2] = mp[2]; m4[3] = mp[3];
            if ((m4[0] | m4[1] | m4[2] | m4[3]) == 0) continue;
            if (m4[0] == 0 || m4[1] == 0 || m4[2] == 0 || m4[3] == 0) {
                for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                continue;
            }
        }

        double u0, v0_coord;
        bp_mat_apply(ctx->inv, (double)px + 0.5, y_center, &u0, &v0_coord);
        double uu[4] = {u0, u0 + du, u0 + 2.0 * du, u0 + 3.0 * du};
        double vv[4] = {v0_coord, v0_coord + dv, v0_coord + 2.0 * dv, v0_coord + 3.0 * dv};

        bool all_ok = true;
        for (int l = 0; l < 4; l++) {
            double u = uu[l], v = vv[l];
            if (ctx->has_bbox) {
                double sx, sy;
                bp_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
                if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) {
                    all_ok = false; break;
                }
            }
            if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) {
                all_ok = false; break;
            }
        }
        if (!all_ok) {
            for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
            continue;
        }

        double cu[4] = {
            bp_clampd(uu[0], d0_lo, d0_hi), bp_clampd(uu[1], d0_lo, d0_hi),
            bp_clampd(uu[2], d0_lo, d0_hi), bp_clampd(uu[3], d0_lo, d0_hi)
        };
        double cv[4] = {
            bp_clampd(vv[0], d1_lo, d1_hi), bp_clampd(vv[1], d1_lo, d1_hi),
            bp_clampd(vv[2], d1_lo, d1_hi), bp_clampd(vv[3], d1_lo, d1_hi)
        };

        double cnt4[4];
#if BP_PS_HAVE_JIT_A64
        if (direct_a64_jit) {
            for (int half = 0; half < 2; half++) {
                int l0 = half * 2;
                reg2[0][0] = v2; reg2[0][1] = v2;
                reg2[1][0] = v1; reg2[1][1] = v1;
                reg2[2][0] = v0; reg2[2][1] = v0;
                reg2[3][0] = cv[l0]; reg2[3][1] = cv[l0 + 1];
                reg2[4][0] = cu[l0]; reg2[4][1] = cu[l0 + 1];
                ri->jit_fn(reg2, out2, ri);
                cnt4[l0]     = out2[2][0];
                cnt4[l0 + 1] = out2[2][1];
            }
        } else
#endif
        {
            v4d st5[5];
            uint8_t ib5[5][4];
            memset(ib5, 0, sizeof(ib5));
            st5[0] = (v4d){cu[0], cu[1], cu[2], cu[3]};
            st5[1] = (v4d){cv[0], cv[1], cv[2], cv[3]};
            st5[2] = esc_c0;
            st5[3] = esc_y0;
            st5[4] = esc_x0;
            exec_repeat_if4(ri, st5, ib5, 5, true);
            cnt4[0] = st5[2][0]; cnt4[1] = st5[2][1];
            cnt4[2] = st5[2][2]; cnt4[3] = st5[2][3];
        }

        double c0 = cnt4[0], c1 = cnt4[1], c2 = cnt4[2], c3 = cnt4[3];
        if (c0 == c1 && c0 == c2 && c0 == c3) {
            uint32_t slot = (uint32_t)(int64_t)c0 & 255u;
            if (epi_cache[slot].valid && epi_cache[slot].cnt == c0) {
                float sr = epi_cache[slot].r, sg = epi_cache[slot].g, sb = epi_cache[slot].b;
                for (int l = 0; l < 4; l++) {
                    sh_write_pixel(surf, row_off + px + l, sr, sg, sb, m4[l], fast_opaque, ctx->alpha, ctx->bm);
                }
                continue;
            }
        } else {
            uint32_t s0 = (uint32_t)(int64_t)c0 & 255u;
            uint32_t s1 = (uint32_t)(int64_t)c1 & 255u;
            uint32_t s2 = (uint32_t)(int64_t)c2 & 255u;
            uint32_t s3 = (uint32_t)(int64_t)c3 & 255u;
            if (epi_cache[s0].valid && epi_cache[s0].cnt == c0 &&
                epi_cache[s1].valid && epi_cache[s1].cnt == c1 &&
                epi_cache[s2].valid && epi_cache[s2].cnt == c2 &&
                epi_cache[s3].valid && epi_cache[s3].cnt == c3) {
                sh_write_pixel(surf, row_off + px + 0, epi_cache[s0].r, epi_cache[s0].g, epi_cache[s0].b, m4[0], fast_opaque, ctx->alpha, ctx->bm);
                sh_write_pixel(surf, row_off + px + 1, epi_cache[s1].r, epi_cache[s1].g, epi_cache[s1].b, m4[1], fast_opaque, ctx->alpha, ctx->bm);
                sh_write_pixel(surf, row_off + px + 2, epi_cache[s2].r, epi_cache[s2].g, epi_cache[s2].b, m4[2], fast_opaque, ctx->alpha, ctx->bm);
                sh_write_pixel(surf, row_off + px + 3, epi_cache[s3].r, epi_cache[s3].g, epi_cache[s3].b, m4[3], fast_opaque, ctx->alpha, ctx->bm);
                continue;
            }
        }

        v4d stack4[BP_PS_STACK_MAX];
        uint8_t is_bool4[BP_PS_STACK_MAX][4];
        memset(is_bool4, 0, 5 * 4);
        stack4[0] = (v4d){0, 0, 0, 0};
        stack4[1] = (v4d){0, 0, 0, 0};
        stack4[2] = (v4d){c0, c1, c2, c3};
        stack4[3] = (v4d){0, 0, 0, 0};
        stack4[4] = (v4d){0, 0, 0, 0};
        int sp = 5;
        double comp4[4][4] = {{0}};
        int n_out = fn->n_out;
        ps_prog_exec4_range(prog, 4, prog->code_len, stack4, is_bool4, &sp, comp4, n_out);
        if (fn->range) {
            for (int j = 0; j < n_out; j++) {
                double r0 = fn->range[2 * j], r1 = fn->range[2 * j + 1];
                double lo = r0 <= r1 ? r0 : r1, hi = r0 <= r1 ? r1 : r0;
                for (int l = 0; l < 4; l++) comp4[j][l] = bp_clampd(comp4[j][l], lo, hi);
            }
        }
        for (int l = 0; l < 4; l++) {
            double lc[4] = {comp4[0][l], comp4[1][l], comp4[2][l], comp4[3][l]};
            float sr, sg, sb;
            sh_comp_to_rgb(ctx->cs_kind, lc, n_comp, &sr, &sg, &sb);
            double cl = cnt4[l];
            uint32_t slot = (uint32_t)(int64_t)cl & 255u;
            epi_cache[slot].cnt = cl;
            epi_cache[slot].r = sr;
            epi_cache[slot].g = sg;
            epi_cache[slot].b = sb;
            epi_cache[slot].valid = 1;
            sh_write_pixel(surf, row_off + px + l, sr, sg, sb, m4[l], fast_opaque, ctx->alpha, ctx->bm);
        }
    }
    return true;
}

static void render_sh1_row_span(const sh_type1_ctx *ctx, int py, int px_a, int px_b) {
    bp_surface *surf = ctx->surf;
    int w = surf->w;
    const uint8_t *cm = ctx->clip_mask;
    int cw = ctx->clip_w;
    int ch = ctx->clip_h;
    bool fast_opaque = (ctx->alpha == 1.0f && ctx->bm == BP_BM_NORMAL);
    int n_comp = (int)ctx->cs_kind;
    double du = ctx->inv.a;
    double dv = ctx->inv.b;

    {
        double y_center = (double)py + 0.5;
        int row_off = py * w;
        bool clip_y_ok = (!cm || py < ch);
        int px = px_a;
        if (px_a == 0 && (!cm || (cw >= w && ch >= ctx->surf->h)) && !ctx->has_bbox &&
            ctx->n_funcs == 1 && ctx->funcs[0] &&
            ctx->funcs[0]->kind == BP_FUNC_TYPE4 && ctx->funcs[0]->u.t4.prog &&
            ctx->funcs[0]->u.t4.prog->bias)
            px = ps_int_shade_row(ctx, py, fast_opaque, n_comp);

        if (!cm && px + 4 <= px_b && ctx->n_funcs == 1 && ctx->funcs[0] &&
            ctx->funcs[0]->kind == BP_FUNC_TYPE4 && ctx->funcs[0]->u.t4.prog &&
            ctx->funcs[0]->n_in <= 16 && ctx->funcs[0]->n_out <= 16 && n_comp <= 4) {
            psf_plan *pl = psf_get_plan(ctx->funcs[0]->u.t4.prog);
            if (pl) {
                int endg = px + (((px_b - px) >> 2) << 2);
                psf_render_span(ctx, pl, py, px, endg, fast_opaque, n_comp, y_center, row_off, du, dv);
                px = endg;
            }
        }
#if defined(__aarch64__)
        if (px + 4 <= px_b && ctx->n_funcs == 1 && ctx->funcs[0] &&
            ctx->funcs[0]->kind == BP_FUNC_TYPE4 && ctx->funcs[0]->u.t4.prog &&
            sh1_try_pair_row(ctx, py, px, px_b, clip_y_ok, fast_opaque, n_comp, y_center, row_off, du, dv)) {
            px = px + (((px_b - px) >> 2) << 2);
        }
#endif
        if (px + 4 <= px_b && ctx->n_funcs == 1 && ctx->funcs[0] &&
            ctx->funcs[0]->kind == BP_FUNC_TYPE4 && ctx->funcs[0]->u.t4.prog &&
            sh1_try_repeat_if_row(ctx, py, px, px_b, clip_y_ok, fast_opaque, n_comp, y_center, row_off, du, dv)) {
            px = px + (((px_b - px) >> 2) << 2);
        }
        for (; px + 4 <= px_b; px += 4) {
            uint8_t m4[4] = {255, 255, 255, 255};
            if (cm) {
                if (!clip_y_ok || px + 3 >= cw) {
                    for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                    continue;
                }
                const uint8_t *mp = &cm[py * cw + px];
                m4[0] = mp[0]; m4[1] = mp[1]; m4[2] = mp[2]; m4[3] = mp[3];
                if ((m4[0] | m4[1] | m4[2] | m4[3]) == 0) continue;
                if (m4[0] == 0 || m4[1] == 0 || m4[2] == 0 || m4[3] == 0) {
                    for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                    continue;
                }
            }

            double u0, v0;
            bp_mat_apply(ctx->inv, (double)px + 0.5, y_center, &u0, &v0);
            double uv4[2][4] = {
                {u0, u0 + du, u0 + 2.0 * du, u0 + 3.0 * du},
                {v0, v0 + dv, v0 + 2.0 * dv, v0 + 3.0 * dv}
            };

            bool all_ok = true;
            for (int l = 0; l < 4; l++) {
                double u = uv4[0][l], v = uv4[1][l];
                if (ctx->has_bbox) {
                    double sx, sy;
                    bp_mat_apply(ctx->sh_mat, u, v, &sx, &sy);
                    if (sx < ctx->bbox[0] || sx > ctx->bbox[2] || sy < ctx->bbox[1] || sy > ctx->bbox[3]) {
                        all_ok = false; break;
                    }
                }
                if (u < ctx->dom[0] || u > ctx->dom[1] || v < ctx->dom[2] || v > ctx->dom[3]) {
                    all_ok = false; break;
                }
            }
            if (!all_ok) {
                for (int l = 0; l < 4; l++) render_sh1_scalar_pixel(ctx, py, px + l, clip_y_ok, fast_opaque, n_comp);
                continue;
            }

            double comp4[4][4] = {{0}};
            if (ctx->n_funcs == 1) {
                bp_func_eval4(ctx->funcs[0], uv4, 2, comp4, n_comp);
            } else {
                for (int c = 0; c < ctx->n_funcs && c < 4; c++) {
                    bp_func_eval4(ctx->funcs[c], uv4, 2, &comp4[c], 1);
                }
            }

            for (int l = 0; l < 4; l++) {
                double lc[4] = {comp4[0][l], comp4[1][l], comp4[2][l], comp4[3][l]};
                float sr, sg, sb;
                sh_comp_to_rgb(ctx->cs_kind, lc, n_comp, &sr, &sg, &sb);
                sh_write_pixel(surf, row_off + px + l, sr, sg, sb, m4[l], fast_opaque, ctx->alpha, ctx->bm);
            }
        }

        for (; px < px_b; px++) {
            render_sh1_scalar_pixel(ctx, py, px, clip_y_ok, fast_opaque, n_comp);
        }
    }
}

/* Work-stealing unit: 64 four-pixel groups (256 pixels) of one row. Finer
 * than whole rows so the slow tail of an uneven shading stays small. */
#define SH1_TILE_GROUPS 64

static void *sh1_worker(void *arg) {
    sh_type1_ctx *ctx = ((sh_type1_job *)arg)->ctx;
    const bp_surface *surf = ctx->surf;
    int h = surf->h;
    int w = surf->w;
    /* The integrated integer recurrence in bp_int_shade.h always paints a
     * whole row, so that path keeps row-granular tasks. */
    bool whole_row = (w > 0) && !ctx->clip_mask && !ctx->has_bbox && ctx->n_funcs == 1 &&
                     ctx->funcs[0] && ctx->funcs[0]->kind == BP_FUNC_TYPE4 &&
                     ctx->funcs[0]->u.t4.prog && ctx->funcs[0]->u.t4.prog->bias;
    if (whole_row) {
        for (;;) {
            int py = __atomic_fetch_add(&ctx->next_y, 1, __ATOMIC_RELAXED);
            if (py >= h) break;
            render_sh1_row_span(ctx, py, 0, w);
        }
        return NULL;
    }
    int ngroups = (w + 3) / 4;
    int ntiles = (ngroups > 0) ? ((ngroups + SH1_TILE_GROUPS - 1) / SH1_TILE_GROUPS) : 1;
    unsigned long long total = (unsigned long long)h * (unsigned long long)ntiles;
    for (;;) {
        unsigned long long t = __atomic_fetch_add(&ctx->next_tile, 1ULL, __ATOMIC_RELAXED);
        if (t >= total) break;
        int py = (int)(t / (unsigned long long)ntiles);
        int tg = (int)(t % (unsigned long long)ntiles);
        int g0 = tg * SH1_TILE_GROUPS;
        int g1 = g0 + SH1_TILE_GROUPS;
        if (g1 > ngroups) g1 = ngroups;
        int px0 = g0 * 4;
        int px1 = g1 * 4;
        if (px1 > w) px1 = w;
        if (px0 < px1) render_sh1_row_span(ctx, py, px0, px1);
    }
    return NULL;
}

static sh_cs_kind parse_shading_colorspace(bp_doc *doc, bp_arena *arena, bp_val *cs_val) {
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) return SH_CS_RGB;
    if (cs_val->type == BP_VAL_NAME) {
        if (strcmp(cs_val->u.str.s, "DeviceGray") == 0 || strcmp(cs_val->u.str.s, "CalGray") == 0) {
            return SH_CS_GRAY;
        }
        if (strcmp(cs_val->u.str.s, "DeviceCMYK") == 0) {
            return SH_CS_CMYK;
        }
        return SH_CS_RGB;
    }
    if (cs_val->type == BP_VAL_ARRAY && cs_val->u.arr.len >= 1) {
        bp_val *cs0 = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
        if (bp_val_is_name(cs0, "DeviceGray") || bp_val_is_name(cs0, "CalGray")) return SH_CS_GRAY;
        if (bp_val_is_name(cs0, "DeviceCMYK")) return SH_CS_CMYK;
        if (bp_val_is_name(cs0, "ICCBased") && cs_val->u.arr.len >= 2) {
            bp_val *icc = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
            if (icc && icc->type == BP_VAL_STREAM) {
                int n = (int)bp_val_int(bp_dict_get_resolved(doc, arena, icc->u.stream.dict, "N"), 3);
                if (n == 1) return SH_CS_GRAY;
                if (n == 4) return SH_CS_CMYK;
            }
        }
    }
    return SH_CS_RGB;
}

#ifdef __APPLE__
typedef struct bp_metal_int_ctx bp_metal_int_ctx;
typedef struct bp_metal_int_job bp_metal_int_job;
extern bp_metal_int_ctx *bp_metal_int_create(const int *bias, const int *coef, const uint8_t *sxor,
                                             int steps, int p2, int d1, int d2);
extern uint32_t *bp_metal_int_slot_ptr(bp_metal_int_ctx *mctx, int slot, int max_npx);
extern bp_metal_int_job *bp_metal_int_submit_slot(bp_metal_int_ctx *mctx, int slot, int npx);
extern bp_metal_int_job *bp_metal_int_submit(bp_metal_int_ctx *mctx, uint32_t *ab_pairs, int npx);
extern bool bp_metal_int_wait(bp_metal_int_job *job);
extern void bp_metal_int_destroy(bp_metal_int_ctx *mctx);

static void sh1_metal_shade_rows(const sh_type1_ctx *ctx, const uint32_t *ab, int y0, int y1) {
    const bp_ps_func *fn = ctx->funcs[0];
    const bp_ps_prog *p = fn->u.t4.prog;
    int w = ctx->surf->w;
    int nc = (int)ctx->cs_kind;
    bool opaque = (ctx->alpha == 1.0f && ctx->bm == BP_BM_NORMAL);
    bool use_aff = (p->ep_affine && p->ep_nout == nc);
    for (int py = y0; py < y1; py++) {
        size_t sbase = (size_t)py * (size_t)w;
        size_t bbase = (size_t)(py - y0) * (size_t)w;
        for (int px = 0; px < w; px++) {
            size_t sidx = sbase + (size_t)px;
            uint8_t cov = ctx->clip_mask ? ctx->clip_mask[sidx] : 255u;
            if (cov == 0) continue;
            size_t bidx = bbase + (size_t)px;
            double comp[4] = {0};
            if (use_aff) {
                double da = (double)ab[bidx * 2u + 0u];
                double db = (double)ab[bidx * 2u + 1u];
                for (int k = 0; k < nc; k++) {
                    comp[k] = p->ep_a[k] * da + p->ep_b[k] * db + p->ep_c[k];
                }
            } else {
                double stack[BP_PS_STACK_MAX];
                uint8_t types[BP_PS_STACK_MAX];
                stack[0] = (double)ab[bidx * 2u + 0u];
                stack[1] = (double)ab[bidx * 2u + 1u];
                types[0] = types[1] = 0;
                ps_prog_exec_from(p, p->resume, stack, types, 2, comp, nc);
            }
            if (fn->range) {
                for (int k = 0; k < nc; k++) {
                    double l = fn->range[k * 2], h = fn->range[k * 2 + 1];
                    comp[k] = bp_clampd(comp[k], fmin(l, h), fmax(l, h));
                }
            }
            float r, g, bl;
            sh_comp_to_rgb(ctx->cs_kind, comp, nc, &r, &g, &bl);
            sh_write_pixel(ctx->surf, (int)sidx, r, g, bl, cov, opaque && cov == 255u, ctx->alpha, ctx->bm);
        }
    }
}

static bool sh1_try_metal_int(const sh_type1_ctx *ctx, int nt) {
    (void)nt;
    if (ctx->has_bbox || ctx->n_funcs != 1) return false;
    const bp_ps_func *fn = ctx->funcs[0];
    if (!fn || fn->kind != BP_FUNC_TYPE4 || !fn->u.t4.prog || !fn->u.t4.prog->bias) return false;
    const bp_ps_prog *p = fn->u.t4.prog;
    int nc = (int)ctx->cs_kind;
    if (fn->n_in != 2 || fn->n_out != nc || nc > 4) return false;
    int w = ctx->surf->w, h = ctx->surf->h;
    if (ctx->clip_mask && (ctx->clip_w < w || ctx->clip_h < h)) return false;
    int64_t npx64 = (int64_t)w * (int64_t)h;
    if (npx64 < 65536 || npx64 > 16777216 || p->steps < 1000) return false;
    if (p->divisor < 2 || p->divisor > 32768 || p->divisor2 < 2 || p->divisor2 > 32768) return false;
    if (p->steps_bmin < 0) return false;

    /* Run integer recurrence shading purely on the Metal GPU using double-buffered
     * large row batches. On Apple Silicon unified SoCs, racing all CPU cores against
     * the GPU steals power/memory bandwidth (slowing wall time) and burns >15x CPU. */
    bp_metal_int_ctx *mctx = bp_metal_int_create(p->bias, p->coef, p->step_xor,
                                                 p->steps, p->phase2_start, p->divisor, p->divisor2);
    if (!mctx) return false;

    int batch_rows = (h + 1) / 2;
    int max_rows_cap = (w > 0) ? (524288 / w) : 512;
    if (max_rows_cap < 32) max_rows_cap = 32;
    if (batch_rows > max_rows_cap) batch_rows = max_rows_cap;
    if (batch_rows < 1) batch_rows = 1;
    int max_npx = batch_rows * w;
    uint32_t *ab[2];
    ab[0] = bp_metal_int_slot_ptr(mctx, 0, max_npx);
    ab[1] = bp_metal_int_slot_ptr(mctx, 1, max_npx);
    if (!ab[0] || !ab[1]) {
        bp_metal_int_destroy(mctx);
        return false;
    }

    bp_metal_int_job *inflight = NULL;
    int inf_slot = 0, inf_y0 = 0, inf_y1 = 0;
    int cur_slot = 0;
    for (int y0 = 0; y0 < h; y0 += batch_rows) {
        int y1 = y0 + batch_rows;
        if (y1 > h) y1 = h;
        bool ok = true;
        for (int py = y0; py < y1 && ok; py++) {
            double u0, v0;
            bp_mat_apply(ctx->inv, 0.5, (double)py + 0.5, &u0, &v0);
            size_t base = (size_t)(py - y0) * (size_t)w;
            for (int px = 0; px < w; px++) {
                double r = u0 + (double)px * ctx->inv.a;
                double s = v0 + (double)px * ctx->inv.b;
                if (!(r >= ctx->dom[0] && r <= ctx->dom[1] && s >= ctx->dom[2] && s <= ctx->dom[3] &&
                      r >= fn->domain[0] && r <= fn->domain[1] && s >= fn->domain[2] && s <= fn->domain[3] &&
                      r >= 0.0 && r < 32768.0 && s >= 0.0 && s < 32768.0)) {
                    ok = false;
                    break;
                }
                ab[cur_slot][(base + (size_t)px) * 2u + 0u] = (uint32_t)(int)r;
                ab[cur_slot][(base + (size_t)px) * 2u + 1u] = (uint32_t)(int)s;
            }
        }
        bp_metal_int_job *next_job = ok ? bp_metal_int_submit_slot(mctx, cur_slot, (y1 - y0) * w) : NULL;
        if (inflight) {
            if (bp_metal_int_wait(inflight)) {
                sh1_metal_shade_rows(ctx, ab[inf_slot], inf_y0, inf_y1);
            } else {
                for (int r = inf_y0; r < inf_y1; r++) render_sh1_row_span(ctx, r, 0, w);
            }
            inflight = NULL;
        }
        if (next_job) {
            inflight = next_job;
            inf_slot = cur_slot;
            inf_y0 = y0;
            inf_y1 = y1;
            cur_slot ^= 1;
        } else {
            for (int r = y0; r < y1; r++) render_sh1_row_span(ctx, r, 0, w);
        }
    }
    if (inflight) {
        if (bp_metal_int_wait(inflight)) {
            sh1_metal_shade_rows(ctx, ab[inf_slot], inf_y0, inf_y1);
        } else {
            for (int r = inf_y0; r < inf_y1; r++) render_sh1_row_span(ctx, r, 0, w);
        }
    }
    bp_metal_int_destroy(mctx);
    return true;
}
#endif

int bp_render_shading_type1(bp_doc *doc, bp_arena *arena, const bp_val *sh_dict,
                            bp_mat ctm, const uint8_t *clip_mask, int clip_w, int clip_h,
                            float alpha, bp_blend_mode bm, bp_surface *surf, int num_threads) {
    if (!sh_dict || !surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0) return -1;
    sh_dict = bp_resolve(doc, arena, (bp_val *)sh_dict);
    if (!sh_dict) return -1;
    if (sh_dict->type == BP_VAL_STREAM) sh_dict = sh_dict->u.stream.dict;
    if (!sh_dict || sh_dict->type != BP_VAL_DICT) return -1;

    sh_type1_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.surf = surf;
    ctx.clip_mask = clip_mask;
    ctx.clip_w = (clip_w > 0) ? clip_w : surf->w;
    ctx.clip_h = (clip_h > 0) ? clip_h : surf->h;
    ctx.alpha = bp_clampf(alpha, 0.0f, 1.0f);
    ctx.bm = bm;

    ctx.cs_kind = parse_shading_colorspace(doc, arena, bp_dict_get(sh_dict, "ColorSpace"));

    ctx.dom[0] = 0.0; ctx.dom[1] = 1.0;
    ctx.dom[2] = 0.0; ctx.dom[3] = 1.0;
    int dom_len = 0;
    double *dom_arr = read_num_array(doc, arena, bp_dict_get(sh_dict, "Domain"), &dom_len);
    if (dom_arr && dom_len >= 4) {
        ctx.dom[0] = dom_arr[0]; ctx.dom[1] = dom_arr[1];
        ctx.dom[2] = dom_arr[2]; ctx.dom[3] = dom_arr[3];
    }
    free(dom_arr);
    if (ctx.dom[0] > ctx.dom[1]) { double t = ctx.dom[0]; ctx.dom[0] = ctx.dom[1]; ctx.dom[1] = t; }
    if (ctx.dom[2] > ctx.dom[3]) { double t = ctx.dom[2]; ctx.dom[2] = ctx.dom[3]; ctx.dom[3] = t; }

    ctx.sh_mat = bp_mat_identity();
    bp_val *mat_val = bp_dict_get_resolved(doc, arena, sh_dict, "Matrix");
    if (mat_val) {
        bp_read_matrix(doc, arena, mat_val, &ctx.sh_mat);
    }

    bp_mat full_mat = bp_mat_mul(ctx.sh_mat, ctm);
    if (!bp_mat_invert(full_mat, &ctx.inv)) {
        return 0;
    }

    bp_val *bbox_val = bp_dict_get_resolved(doc, arena, sh_dict, "BBox");
    if (bbox_val) {
        int b_len = 0;
        double *bb = read_num_array(doc, arena, bbox_val, &b_len);
        if (bb && b_len >= 4) {
            ctx.has_bbox = true;
            ctx.bbox[0] = bb[0] < bb[2] ? bb[0] : bb[2];
            ctx.bbox[1] = bb[1] < bb[3] ? bb[1] : bb[3];
            ctx.bbox[2] = bb[0] < bb[2] ? bb[2] : bb[0];
            ctx.bbox[3] = bb[1] < bb[3] ? bb[3] : bb[1];
        }
        free(bb);
    }

    bp_val *fn_val = bp_dict_get_resolved(doc, arena, sh_dict, "Function");
    if (!fn_val) return -1;
    if (fn_val->type == BP_VAL_ARRAY) {
        int nf = fn_val->u.arr.len;
        if (nf <= 0 || nf > 4) return -1;
        ctx.n_funcs = nf;
        for (int i = 0; i < nf; i++) {
            ctx.funcs[i] = bp_func_compile(doc, arena, fn_val->u.arr.items[i]);
            if (!ctx.funcs[i]) {
                for (int k = 0; k < i; k++) bp_func_free(ctx.funcs[k]);
                return -1;
            }
        }
    } else {
        ctx.n_funcs = 1;
        ctx.funcs[0] = bp_func_compile(doc, arena, fn_val);
        if (!ctx.funcs[0]) return -1;
    }

    int nt = (num_threads > 0) ? num_threads : 1;
    if (nt > surf->h) nt = surf->h;
    if (nt > 64) nt = 64;

#ifdef __APPLE__
    if (sh1_try_metal_int(&ctx, nt)) {
        for (int i = 0; i < ctx.n_funcs; i++) bp_func_free(ctx.funcs[i]);
        return 0;
    }
#endif

    if (nt <= 1 || surf->h < 32) {
        for (int py = 0; py < surf->h; py++) {
            render_sh1_row_span(&ctx, py, 0, surf->w);
        }
    } else if (nt <= BP_POOL_MAX_WORKERS + 1 && !bp_pool_is_busy()) {
        sh_type1_job job = { &ctx };
        void *argp[BP_POOL_MAX_WORKERS + 1];
        for (int t = 0; t < nt; t++) argp[t] = &job;
        ctx.next_y = 0;
        ctx.next_tile = 0ULL;
        bp_pool_run(nt, sh1_worker, argp);
    } else {
        pthread_t threads[64];
        sh_type1_job job = { &ctx };
        ctx.next_y = 0;
        ctx.next_tile = 0ULL;
        int spawned = 0;
        for (int t = 0; t < nt - 1; t++) {
            if (pthread_create(&threads[t], NULL, sh1_worker, &job) == 0) {
                spawned++;
            }
        }
        sh1_worker(&job);
        for (int t = 0; t < spawned; t++) {
            pthread_join(threads[t], NULL);
        }
    }

    for (int i = 0; i < ctx.n_funcs; i++) {
        bp_func_free(ctx.funcs[i]);
    }
    return 0;
}
