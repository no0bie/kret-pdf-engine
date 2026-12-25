/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bp_par_flate.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <sched.h>
#include <unistd.h>
#endif

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifdef BP_USE_ZLIB_NG
#include <zlib-ng.h>
typedef zng_stream bp_pf_zstream;
#define pf_inflateInit2(s, w)      zng_inflateInit2((s), (w))
#define pf_inflate(s, f)           zng_inflate((s), (f))
#define pf_inflateEnd(s)           zng_inflateEnd(s)
#define pf_inflatePrime(s, b, v)   zng_inflatePrime((s), (b), (v))
#define pf_inflateSetDict(s, d, l) zng_inflateSetDictionary((s), (d), (l))
#else
#include <zlib.h>
typedef z_stream bp_pf_zstream;
#define pf_inflateInit2(s, w)      inflateInit2((s), (w))
#define pf_inflate(s, f)           inflate((s), (f))
#define pf_inflateEnd(s)           inflateEnd(s)
#define pf_inflatePrime(s, b, v)   inflatePrime((s), (b), (v))
#define pf_inflateSetDict(s, d, l) inflateSetDictionary((s), (d), (l))
#endif

#define PF_MAX_THREADS        32
#define PF_MAX_CHUNKS         64
#define PF_DEFAULT_CHUNK_COMP (512u * 1024u)
#define PF_SEARCH_BITS        (256u * 1024u * 8u)
#define PF_TAIL_BYTES         (512u * 1024u)
#define PF_WIN_SIZE           32768u
#define PF_LIT_BITS           10
#define PF_LIT_SIZE           (1u << PF_LIT_BITS)
#define PF_LIT_MASK           (PF_LIT_SIZE - 1u)
#define PF_LIT_MAX            (PF_LIT_SIZE + 2048u)
#define PF_DIST_BITS          8
#define PF_DIST_SIZE          (1u << PF_DIST_BITS)
#define PF_DIST_MASK          (PF_DIST_SIZE - 1u)
#define PF_DIST_MAX           (PF_DIST_SIZE + 1024u)
#define PF_MARKER_BIT         0x8000u

#define PF_ENTRY_LIT          0x80000000u
#define PF_ENTRY_EXCEPT       0x40000000u
#define PF_ENTRY_SUB          0x40000000u
#define PF_ENTRY_EOB          0x60000000u
#define PF_ENTRY_ERR          0x60000000u
#define PF_DIST_ERR           0xC0000000u

#if defined(__GNUC__) || defined(__clang__)
#define PF_LIKELY(x)   __builtin_expect(!!(x), 1)
#define PF_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define PF_NOINLINE    __attribute__((noinline))
#else
#define PF_LIKELY(x)   (x)
#define PF_UNLIKELY(x) (x)
#define PF_NOINLINE
#endif

/* ==================== RFC 1951 Tables ==================== */

static const uint8_t pf_cl_order[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static const uint16_t pf_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

static const uint8_t pf_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

static const uint16_t pf_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

static const uint8_t pf_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* ==================== Low-Level Bitstream Helpers ==================== */

static ssize_t pf_pread_exact(int fd, uint8_t *dst, size_t want, size_t off) {
#ifdef _WIN32
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t done = 0;
    while (done < want) {
        size_t rem = want - done;
        DWORD chunk = rem > 0x40000000u ? 0x40000000u : (DWORD)rem;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t cur = (uint64_t)off + (uint64_t)done;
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
    return (ssize_t)done;
#else
    size_t done = 0;
    while (done < want) {
        ssize_t n = pread(fd, dst + done, want - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    return (ssize_t)done;
#endif
}

static inline uint64_t pf_load_le64(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t w;
    memcpy(&w, p, 8);
    return w;
#else
    return (uint64_t)p[0] | ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) | ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
#endif
}

static inline uint64_t pf_peek57(const uint8_t *buf, size_t buf_len, size_t bit_pos) {
    size_t byte_pos = bit_pos >> 3;
    unsigned shift = (unsigned)(bit_pos & 7u);
    if (byte_pos + 8u <= buf_len) {
        return pf_load_le64(buf + byte_pos) >> shift;
    }
    uint64_t w = 0;
    size_t rem = (byte_pos < buf_len) ? (buf_len - byte_pos) : 0;
    for (size_t i = 0; i < rem && i < 8u; i++) {
        w |= (uint64_t)buf[byte_pos + i] << (i * 8u);
    }
    return w >> shift;
}

static inline uint32_t pf_read_bits(const uint8_t *buf, size_t buf_len,
                                    size_t *bit_pos, size_t bit_limit, unsigned n) {
    if (n == 0) return 0;
    if (*bit_pos + n > bit_limit) return UINT32_MAX;
    uint64_t w = pf_peek57(buf, buf_len, *bit_pos);
    *bit_pos += n;
    return (uint32_t)(w & ((1ULL << n) - 1ULL));
}

/* ==================== Packed 2-Level Huffman Tables ==================== */

typedef struct pf_cl_huff {
    uint16_t table[128];
} pf_cl_huff;

static int pf_cl_huff_build(pf_cl_huff *h, const uint8_t *lens, int num_syms) {
    uint16_t bl_count[8] = {0};
    for (int i = 0; i < num_syms; i++) {
        if (lens[i] > 7u) return -1;
        bl_count[lens[i]]++;
    }
    bl_count[0] = 0;
    int left = 1, non_zero = 0;
    for (int l = 1; l <= 7; l++) {
        non_zero += bl_count[l];
        left = (left << 1) - bl_count[l];
        if (left < 0) return -1;
    }
    if (non_zero == 0 || left != 0) return -1;

    uint32_t nc[8] = {0};
    uint32_t code = 0;
    for (int b = 1; b <= 7; b++) {
        code = (code + bl_count[b - 1]) << 1;
        nc[b] = code;
    }
    for (int sym = 0; sym < num_syms; sym++) {
        int len = lens[sym];
        if (len == 0) continue;
        uint32_t c = nc[len]++;
#if defined(__has_builtin)
#if __has_builtin(__builtin_bitreverse32)
        uint32_t rev = __builtin_bitreverse32(c) >> (32 - len);
#else
        uint32_t rev = 0;
        for (int k = 0; k < len; k++) rev = (rev << 1) | ((c >> k) & 1u);
#endif
#else
        uint32_t rev = 0;
        for (int k = 0; k < len; k++) rev = (rev << 1) | ((c >> k) & 1u);
#endif
        uint16_t entry = (uint16_t)(((uint32_t)sym << 4) | (uint32_t)len);
        uint32_t step = 1u << len;
        for (uint32_t idx = rev; idx < 128u; idx += step) {
            h->table[idx] = entry;
        }
    }
    return 0;
}

typedef struct pf_huff_pair {
    uint32_t ltab[PF_LIT_MAX];
    uint32_t dtab[PF_DIST_MAX];
    int      lit_nz;
    int      dist_nz;
    uint8_t  lit_min_len;
} pf_huff_pair;

#if defined(__has_builtin)
#if __has_builtin(__builtin_bitreverse32)
#define PF_HAVE_BITREV32 1
#endif
#endif

#ifndef PF_HAVE_BITREV32
static const uint8_t pf_rev8[256] = {
    0x00,0x80,0x40,0xC0,0x20,0xA0,0x60,0xE0,0x10,0x90,0x50,0xD0,0x30,0xB0,0x70,0xF0,
    0x08,0x88,0x48,0xC8,0x28,0xA8,0x68,0xE8,0x18,0x98,0x58,0xD8,0x38,0xB8,0x78,0xF8,
    0x04,0x84,0x44,0xC4,0x24,0xA4,0x64,0xE4,0x14,0x94,0x54,0xD4,0x34,0xB4,0x74,0xF4,
    0x0C,0x8C,0x4C,0xCC,0x2C,0xAC,0x6C,0xEC,0x1C,0x9C,0x5C,0xDC,0x3C,0xBC,0x7C,0xFC,
    0x02,0x82,0x42,0xC2,0x22,0xA2,0x62,0xE2,0x12,0x92,0x52,0xD2,0x32,0xB2,0x72,0xF2,
    0x0A,0x8A,0x4A,0xCA,0x2A,0xAA,0x6A,0xEA,0x1A,0x9A,0x5A,0xDA,0x3A,0xBA,0x7A,0xFA,
    0x06,0x86,0x46,0xC6,0x26,0xA6,0x66,0xE6,0x16,0x96,0x56,0xD6,0x36,0xB6,0x76,0xF6,
    0x0E,0x8E,0x4E,0xCE,0x2E,0xAE,0x6E,0xEE,0x1E,0x9E,0x5E,0xDE,0x3E,0xBE,0x7E,0xFE,
    0x01,0x81,0x41,0xC1,0x21,0xA1,0x61,0xE1,0x11,0x91,0x51,0xD1,0x31,0xB1,0x71,0xF1,
    0x09,0x89,0x49,0xC9,0x29,0xA9,0x69,0xE9,0x19,0x99,0x59,0xD9,0x39,0xB9,0x79,0xF9,
    0x05,0x85,0x45,0xC5,0x25,0xA5,0x65,0xE5,0x15,0x95,0x55,0xD5,0x35,0xB5,0x75,0xF5,
    0x0D,0x8D,0x4D,0xCD,0x2D,0xAD,0x6D,0xED,0x1D,0x9D,0x5D,0xDD,0x3D,0xBD,0x7D,0xFD,
    0x03,0x83,0x43,0xC3,0x23,0xA3,0x63,0xE3,0x13,0x93,0x53,0xD3,0x33,0xB3,0x73,0xF3,
    0x0B,0x8B,0x4B,0xCB,0x2B,0xAB,0x6B,0xEB,0x1B,0x9B,0x5B,0xDB,0x3B,0xBB,0x7B,0xFB,
    0x07,0x87,0x47,0xC7,0x27,0xA7,0x67,0xE7,0x17,0x97,0x57,0xD7,0x37,0xB7,0x77,0xF7,
    0x0F,0x8F,0x4F,0xCF,0x2F,0xAF,0x6F,0xEF,0x1F,0x9F,0x5F,0xDF,0x3F,0xBF,0x7F,0xFF
};
#endif

static inline uint32_t pf_bitrev(uint32_t c, int len) {
#ifdef PF_HAVE_BITREV32
    return __builtin_bitreverse32(c) >> (32 - len);
#else
    uint32_t r = ((uint32_t)pf_rev8[c & 255u] << 8) | (uint32_t)pf_rev8[(c >> 8) & 255u];
    return r >> (16 - len);
#endif
}

static inline uint32_t pf_encode_litlen(int sym, int len) {
    if (sym < 256) {
        return PF_ENTRY_LIT | (1u << 24) | ((uint32_t)sym << 8) | (uint32_t)len;
    }
    if (sym == 256) {
        return PF_ENTRY_EOB | (uint32_t)len;
    }
    if (sym <= 285) {
        int lidx = sym - 257;
        /* Byte 0 = ltot (len + extra, 1..20), Byte 1 = len (1..15), High 16 = base (3..258) */
        return ((uint32_t)pf_len_base[lidx] << 16) |
               ((uint32_t)len << 8) | (uint32_t)(len + pf_len_extra[lidx]);
    }
    return PF_ENTRY_ERR;
}

static inline uint32_t pf_encode_dist(int dsym, int len) {
    if (dsym <= 29) {
        /* Byte 0 = dtot (len + extra, 1..28), Byte 1 = len (1..15), High 16 = base (1..24577) */
        return ((uint32_t)pf_dist_base[dsym] << 16) |
               ((uint32_t)len << 8) | (uint32_t)(len + pf_dist_extra[dsym]);
    }
    return PF_DIST_ERR;
}

static inline int pf_huff_build_common(uint32_t * restrict table, size_t max_entries, int fast_bits,
                                       const uint8_t * restrict lens, int num_syms,
                                       int mode, bool is_dist, int *non_zero_out,
                                       uint8_t *min_len_out) {
    uint16_t bl_count[16] = {0};
    for (int i = 0; i < num_syms; i++) {
        uint8_t l = lens[i];
        if (l > 15u) return -1;
        bl_count[l]++;
    }
    bl_count[0] = 0;

    int left = 1, min_len = 16, max_len = 0, non_zero = 0;
    for (int l = 1; l <= 15; l++) {
        if (bl_count[l] > 0) {
            if (min_len == 16) min_len = l;
            max_len = l;
        }
        non_zero += bl_count[l];
        left = (left << 1) - bl_count[l];
        if (left < 0) return -1;
    }
    if (min_len_out) *min_len_out = (uint8_t)min_len;

    if (mode == 1) {
        if (non_zero == 0) {
        } else if (non_zero == 1 && max_len == 1) {
        } else if (left != 0) {
            return -1;
        }
    } else {
        if (non_zero == 0) return -1;
        if (!(left == 0 || (non_zero == 1 && max_len == 1))) return -1;
    }

    *non_zero_out = non_zero;
    uint32_t fast_size = 1u << fast_bits;
    uint32_t fast_mask = fast_size - 1u;
    uint32_t err_val = is_dist ? PF_DIST_ERR : PF_ENTRY_ERR;
    if (non_zero == 0 || (non_zero == 1 && max_len == 1)) {
        for (uint32_t i = 0; i < fast_size; i++) table[i] = err_val;
    }
    if (non_zero == 0) return 0;

    uint32_t nc[16] = {0};
    uint32_t code = 0;
    for (int b = 1; b <= 15; b++) {
        code = (code + bl_count[b - 1]) << 1;
        nc[b] = code;
    }

    uint8_t sub_max_len[PF_LIT_SIZE];
    uint16_t sub_pfx[288];
    uint16_t long_syms[288];
    uint32_t long_revs[288];
    int n_sub = 0, n_long = 0;
    if (max_len > fast_bits) {
        memset(sub_max_len, 0, fast_size);
    }

    for (int sym = 0; sym < num_syms; sym++) {
        int len = lens[sym];
        if (len == 0) continue;
        uint32_t c = nc[len]++;
        uint32_t rev = pf_bitrev(c, len);
        if (len <= fast_bits) {
            uint32_t entry = is_dist ? pf_encode_dist(sym, len) : pf_encode_litlen(sym, len);
            uint32_t step = 1u << len;
            for (uint32_t idx = rev; idx < fast_size; idx += step) {
                table[idx] = entry;
            }
        } else {
            uint32_t pfx = rev & fast_mask;
            if (sub_max_len[pfx] == 0) sub_pfx[n_sub++] = (uint16_t)pfx;
            if ((uint8_t)len > sub_max_len[pfx]) sub_max_len[pfx] = (uint8_t)len;
            long_syms[n_long] = (uint16_t)sym;
            long_revs[n_long] = rev;
            n_long++;
        }
    }

    if (n_long > 0) {
        uint32_t next_sub = fast_size;
        uint32_t sub_flag = is_dist ? PF_ENTRY_LIT : PF_ENTRY_SUB;
        for (int s = 0; s < n_sub; s++) {
            uint32_t pfx = sub_pfx[s];
            uint32_t sb = (uint32_t)(sub_max_len[pfx] - fast_bits);
            uint32_t sz = 1u << sb;
            if (next_sub + sz > max_entries) return -1;
            table[pfx] = sub_flag | (next_sub << 16) | sb;
            if (PF_UNLIKELY(left != 0)) {
                for (uint32_t q = 0; q < sz; q++) table[next_sub + q] = err_val;
            }
            next_sub += sz;
        }
        for (int k = 0; k < n_long; k++) {
            int sym = long_syms[k];
            int len = lens[sym];
            uint32_t rev = long_revs[k];
            uint32_t pfx = rev & fast_mask;
            uint32_t sub_hdr = table[pfx];
            uint32_t sb = sub_hdr & 15u;
            uint32_t soff = (sub_hdr >> 16) & 0x3FFFu;
            uint32_t sub_sz = 1u << sb;
            uint32_t entry = is_dist ? pf_encode_dist(sym, len) : pf_encode_litlen(sym, len);
            uint32_t srev = rev >> fast_bits;
            uint32_t step = 1u << (len - fast_bits);
            for (uint32_t idx = srev; idx < sub_sz; idx += step) {
                table[soff + idx] = entry;
            }
        }
    }
    return 0;
}

static pf_huff_pair pf_fixed_huff;
static pf_huff_pair pf_fixed_huff_lit2;
static uint16_t     pf_kraft4[4096];
static pthread_once_t pf_fixed_once = PTHREAD_ONCE_INIT;

static void pf_pack_lit_pairs(uint32_t * restrict ltab, uint8_t min_len) {
    /* If even two shortest codes cannot fit in PF_LIT_BITS (e.g. min_len >= 6
     * on high-entropy blocks), no 2-literal entry is possible and pf_encode_litlen
     * already set (1u << 24) on every single-literal entry. */
    if ((uint32_t)min_len * 2u > PF_LIT_BITS) return;
    const uint32_t max_l1 = PF_LIT_BITS - (uint32_t)min_len;
    /* Iterate backward in-place: for every i > 0 and l1 >= 1, (i >> l1) < i,
     * so ltab[i >> l1] still holds its unmodified 1-symbol entry (no 8 KB copy). */
    for (uint32_t i = PF_LIT_SIZE - 1u; i > 0u; i--) {
        uint32_t e1 = ltab[i];
        if ((int32_t)e1 < 0) {
            uint32_t l1 = (uint8_t)e1;
            if (l1 <= max_l1) {
                uint32_t e2 = ltab[i >> l1];
                uint32_t l2 = (uint8_t)e2;
                if ((int32_t)e2 < 0 && l1 + l2 <= PF_LIT_BITS) {
                    ltab[i] = PF_ENTRY_LIT | (2u << 24) | ((e2 & 0xFF00u) << 8) | (e1 & 0xFF00u) | (l1 + l2);
                }
            }
        }
    }
    uint32_t e0 = ltab[0];
    if ((int32_t)e0 < 0) {
        uint32_t l0 = (uint8_t)e0;
        if (l0 * 2u <= PF_LIT_BITS) {
            ltab[0] = PF_ENTRY_LIT | (2u << 24) | ((e0 & 0xFF00u) << 8) | (e0 & 0xFF00u) | (l0 * 2u);
        }
    }
}

static void pf_init_fixed_trees(void) {
    static const uint8_t k7[8] = { 0, 64, 32, 16, 8, 4, 2, 1 };
    for (unsigned v = 0; v < 4096u; v++) {
        unsigned l0 = v & 7u, l1 = (v >> 3) & 7u, l2 = (v >> 6) & 7u, l3 = (v >> 9) & 7u;
        unsigned ks = (unsigned)k7[l0] + (unsigned)k7[l1] + (unsigned)k7[l2] + (unsigned)k7[l3];
        unsigned nz = (l0 != 0u) + (l1 != 0u) + (l2 != 0u) + (l3 != 0u);
        pf_kraft4[v] = (uint16_t)((nz << 11) | ks);
    }
    uint8_t lit_lens[288];
    uint8_t dist_lens[32];
    for (int i = 0; i <= 143; i++) lit_lens[i] = 8;
    for (int i = 144; i <= 255; i++) lit_lens[i] = 9;
    for (int i = 256; i <= 279; i++) lit_lens[i] = 7;
    for (int i = 280; i <= 287; i++) lit_lens[i] = 8;
    for (int i = 0; i < 32; i++) dist_lens[i] = 5;
    pf_huff_build_common(pf_fixed_huff.ltab, PF_LIT_MAX, PF_LIT_BITS,
                         lit_lens, 288, 2, false, &pf_fixed_huff.lit_nz, &pf_fixed_huff.lit_min_len);
    pf_huff_build_common(pf_fixed_huff.dtab, PF_DIST_MAX, PF_DIST_BITS,
                         dist_lens, 32, 1, true, &pf_fixed_huff.dist_nz, NULL);
    pf_fixed_huff_lit2 = pf_fixed_huff;
    pf_pack_lit_pairs(pf_fixed_huff_lit2.ltab, pf_fixed_huff_lit2.lit_min_len);
}

static bool pf_huff_lens_valid(const uint8_t *lens, int num_syms, int mode) {
    uint16_t bl_count[16] = {0};
    for (int i = 0; i < num_syms; i++) {
        if (lens[i] > 15u) return false;
        bl_count[lens[i]]++;
    }
    bl_count[0] = 0;
    int left = 1, max_len = 0, non_zero = 0;
    for (int l = 1; l <= 15; l++) {
        if (bl_count[l] > 0) max_len = l;
        non_zero += bl_count[l];
        left = (left << 1) - bl_count[l];
        if (left < 0) return false;
    }
    if (mode == 1)
        return non_zero == 0 || (non_zero == 1 && max_len == 1) || left == 0;
    return non_zero > 0 && (left == 0 || (non_zero == 1 && max_len == 1));
}

static int pf_parse_dynamic_trees_ex(const uint8_t *buf, size_t buf_len,
                                     size_t *bit_pos, size_t bit_limit,
                                     pf_huff_pair *hp, bool build_tables) {
    if (*bit_pos + 14u > bit_limit) return -1;
    uint64_t hdr = pf_peek57(buf, buf_len, *bit_pos);
    *bit_pos += 14u;

    int hlit  = 257 + (int)(hdr & 31u);
    int hdist = 1 + (int)((hdr >> 5) & 31u);
    int hclen = 4 + (int)((hdr >> 10) & 15u);
    if (hlit > 286 || hdist > 30) return -1;
    if (*bit_pos + (size_t)hclen * 3u > bit_limit) return -1;

    uint8_t cl_lens[19];
    memset(cl_lens, 0, sizeof(cl_lens));
    uint64_t cl_bits = pf_peek57(buf, buf_len, *bit_pos);
    *bit_pos += (size_t)hclen * 3u;
    for (int i = 0; i < hclen; i++) {
        cl_lens[pf_cl_order[i]] = (uint8_t)((cl_bits >> (i * 3)) & 7u);
    }

    pf_cl_huff cl_h;
    if (pf_cl_huff_build(&cl_h, cl_lens, 19) != 0) return -1;

    uint8_t lens[286 + 30];
    int total = hlit + hdist;
    int idx = 0;
    size_t bp = *bit_pos;
    const uint8_t *in_p = buf + (bp >> 3);
    const uint8_t *in_end = buf + buf_len;
    const uint8_t *in_safe = (buf_len >= 16u) ? (in_end - 16u) : buf;
    if (PF_LIKELY(in_p <= in_safe)) {
        unsigned rem = (unsigned)(bp & 7u);
        uint64_t bb = pf_load_le64(in_p) >> rem;
        int cnt = 64 - (int)rem;
        in_p += 8;
        while (idx < total) {
            if (cnt < 24) {
                if (PF_LIKELY(in_p <= in_safe)) {
                    bb |= pf_load_le64(in_p) << cnt;
                    in_p += (63 - cnt) >> 3;
                    cnt |= 56;
                } else {
                    *bit_pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
                    goto slow_cl_loop;
                }
            }
            uint16_t e = cl_h.table[bb & 127u];
            unsigned clen = e & 0xFu;
            if (PF_UNLIKELY(clen == 0)) return -1;
            bb >>= clen;
            cnt -= (int)clen;
            int sym = (int)(e >> 4);
            if (sym < 16) {
                lens[idx++] = (uint8_t)sym;
            } else {
                int rep;
                uint8_t val;
                if (sym == 16) {
                    if (PF_UNLIKELY(idx == 0)) return -1;
                    rep = 3 + (int)(bb & 3u);
                    bb >>= 2; cnt -= 2;
                    val = lens[idx - 1];
                } else if (sym == 17) {
                    rep = 3 + (int)(bb & 7u);
                    bb >>= 3; cnt -= 3;
                    val = 0;
                } else {
                    rep = 11 + (int)(bb & 127u);
                    bb >>= 7; cnt -= 7;
                    val = 0;
                }
                if (PF_UNLIKELY(idx + rep > total)) return -1;
                for (int k = 0; k < rep; k++) lens[idx++] = val;
            }
        }
        *bit_pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
    } else {
slow_cl_loop:
        while (idx < total) {
            if (*bit_pos >= bit_limit) return -1;
            uint64_t w = pf_peek57(buf, buf_len, *bit_pos);
            uint16_t e = cl_h.table[w & 127u];
            unsigned clen = e & 0xFu;
            if (clen == 0 || *bit_pos + clen > bit_limit) return -1;
            *bit_pos += clen;
            int sym = (int)(e >> 4);
            if (sym < 16) {
                lens[idx++] = (uint8_t)sym;
            } else {
                int rep = 0;
                uint8_t val = 0;
                if (sym == 16) {
                    if (idx == 0) return -1;
                    uint32_t ex = pf_read_bits(buf, buf_len, bit_pos, bit_limit, 2);
                    if (ex == UINT32_MAX) return -1;
                    rep = 3 + (int)ex;
                    val = lens[idx - 1];
                } else if (sym == 17) {
                    uint32_t ex = pf_read_bits(buf, buf_len, bit_pos, bit_limit, 3);
                    if (ex == UINT32_MAX) return -1;
                    rep = 3 + (int)ex;
                    val = 0;
                } else {
                    uint32_t ex = pf_read_bits(buf, buf_len, bit_pos, bit_limit, 7);
                    if (ex == UINT32_MAX) return -1;
                    rep = 11 + (int)ex;
                    val = 0;
                }
                if (idx + rep > total) return -1;
                for (int k = 0; k < rep; k++) lens[idx++] = val;
            }
        }
    }

    if (lens[256] == 0) return -1;
    if (!build_tables) {
        /* A candidate header is only worth a full decode when both trees pass
         * the same completeness rules that pf_huff_build_common enforces. */
        if (!pf_huff_lens_valid(lens, hlit, 2)) return -1;
        if (!pf_huff_lens_valid(lens + hlit, hdist, 1)) return -1;
        return 0;
    }
    if (pf_huff_build_common(hp->ltab, PF_LIT_MAX, PF_LIT_BITS,
                             lens, hlit, 2, false, &hp->lit_nz, &hp->lit_min_len) != 0) return -1;
    if (pf_huff_build_common(hp->dtab, PF_DIST_MAX, PF_DIST_BITS,
                             lens + hlit, hdist, 1, true, &hp->dist_nz, NULL) != 0) return -1;
    return 0;
}

static int pf_parse_dynamic_trees(const uint8_t *buf, size_t buf_len,
                                  size_t *bit_pos, size_t bit_limit,
                                  pf_huff_pair *hp) {
    return pf_parse_dynamic_trees_ex(buf, buf_len, bit_pos, bit_limit, hp, true);
}

/* ==================== RFC 1951 Block Finder ==================== */

static inline uint32_t pf_lookup_lit(const uint32_t *tab, uint64_t bb) {
    uint32_t e = tab[bb & PF_LIT_MASK];
    if (PF_UNLIKELY((e & 0x60000000u) == 0x40000000u)) {
        uint32_t sb = e & 15u;
        uint32_t soff = (e >> 16) & 0x1FFFu;
        e = tab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
    }
    return (e == PF_ENTRY_ERR) ? 0u : e;
}

static inline uint32_t pf_lookup_dist(const uint32_t *tab, uint64_t bb) {
    uint32_t e = tab[bb & PF_DIST_MASK];
    if (PF_UNLIKELY((int32_t)e < 0)) {
        if (PF_UNLIKELY(e & 0x40000000u)) return 0u;
        uint32_t sb = e & 15u;
        uint32_t soff = (e >> 16) & 0x3FFFu;
        e = tab[soff + ((bb >> PF_DIST_BITS) & ((1u << sb) - 1u))];
        if (PF_UNLIKELY((int32_t)e < 0)) return 0u;
    }
    return e;
}

static bool pf_verify_block(const uint8_t *buf, size_t buf_len, size_t pos, size_t bit_limit,
                            int max_blocks, size_t max_verify_bytes,
                            pf_huff_pair *hp_tmp) {
    size_t out_bytes = 0;

    for (int blk = 0; blk < max_blocks; blk++) {
        if (pos + 3u > bit_limit) return blk > 0;
        uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
        if (hdr == UINT32_MAX) return false;
        unsigned bfinal = hdr & 1u;
        unsigned btype  = (hdr >> 1) & 3u;
        if (btype == 3u) return false;

        if (btype == 0u) {
            size_t byte_p = (pos + 7u) >> 3;
            if (byte_p + 4u > buf_len) return false;
            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
            if (slen != (uint16_t)(~snlen)) return false;
            if (byte_p + 4u + (size_t)slen > buf_len) return blk > 0;
            pos = (byte_p + 4u + (size_t)slen) * 8u;
            out_bytes += slen;
            if (bfinal) return true;
            if (out_bytes >= max_verify_bytes) return true;
            continue;
        }

        const pf_huff_pair *hp = &pf_fixed_huff;
        if (btype == 2u) {
            if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, hp_tmp) != 0) {
                return false;
            }
            hp = hp_tmp;
        }

        const uint8_t *in_p = buf + (pos >> 3);
        const uint8_t *in_end = buf + buf_len;
        unsigned bit_rem = (unsigned)(pos & 7u);
        uint64_t bb = 0;
        int cnt = 0;
        if (in_p + 8 <= in_end) {
            bb = pf_load_le64(in_p) >> bit_rem;
            in_p += 8;
            cnt = 64 - (int)bit_rem;
        } else {
            size_t rem = (in_p < in_end) ? (size_t)(in_end - in_p) : 0;
            uint64_t w = 0;
            for (size_t i = 0; i < rem; i++) w |= (uint64_t)in_p[i] << (i * 8u);
            bb = w >> bit_rem;
            in_p += rem;
            cnt = (int)(rem * 8u) - (int)bit_rem;
            if (cnt < 0) cnt = 0;
        }

        size_t syms = 0;
        for (;;) {
            if (cnt < 56) {
                if (in_p + 8 <= in_end) {
                    bb |= pf_load_le64(in_p) << cnt;
                    in_p += (63 - cnt) >> 3;
                    cnt |= 56;
                } else {
                    while (cnt <= 56 && in_p < in_end) {
                        bb |= (uint64_t)(*in_p++) << cnt;
                        cnt += 8;
                    }
                }
            }
            uint32_t e = pf_lookup_lit(hp->ltab, bb);
            if (e == 0) return false;
            syms++;
            if (e & PF_ENTRY_LIT) {
                int len = (int)(uint8_t)e;
                if (cnt < len) return false;
                bb >>= len;
                cnt -= len;
                out_bytes++;
            } else if (e & PF_ENTRY_EOB) {
                int len = (int)(uint8_t)e;
                if (cnt < len) return false;
                bb >>= len;
                cnt -= len;
                break;
            } else {
                uint32_t ltot = (uint8_t)e;
                uint32_t llen = (uint8_t)(e >> 8);
                uint32_t lex = ltot - llen;
                uint32_t lbase = e >> 16;
                if (cnt < (int)ltot) return false;
                uint32_t ex = (uint32_t)((bb >> llen) & ((1ULL << lex) - 1ULL));
                bb >>= ltot;
                cnt -= (int)ltot;
                if (hp->dist_nz == 0) return false;
                if (cnt < 28) {
                    if (in_p + 8 <= in_end) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    } else {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                }
                uint32_t de = pf_lookup_dist(hp->dtab, bb);
                if (de == 0) return false;
                uint32_t dtot = (uint8_t)de;
                if (cnt < (int)dtot) return false;
                bb >>= dtot;
                cnt -= (int)dtot;
                out_bytes += lbase + ex;
            }
            if (out_bytes >= max_verify_bytes && syms >= 256u) return true;
        }
        pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
        if (bfinal) return true;
    }
    return true;
}

static bool pf_find_deflate_block(const uint8_t *buf, size_t buf_len,
                                  size_t b_start, size_t b_end, size_t *found_bit,
                                  pf_huff_pair *hp_tmp) {
    static const uint8_t pf_kraft7[8] = { 0, 64, 32, 16, 8, 4, 2, 1 };
    static const uint64_t pf_cl_mask[20] = {
        0ULL,
        (1ULL << 3) - 1ULL,  (1ULL << 6) - 1ULL,  (1ULL << 9) - 1ULL,  (1ULL << 12) - 1ULL,
        (1ULL << 15) - 1ULL, (1ULL << 18) - 1ULL, (1ULL << 21) - 1ULL, (1ULL << 24) - 1ULL,
        (1ULL << 27) - 1ULL, (1ULL << 30) - 1ULL, (1ULL << 33) - 1ULL, (1ULL << 36) - 1ULL,
        (1ULL << 39) - 1ULL, (1ULL << 42) - 1ULL, (1ULL << 45) - 1ULL, (1ULL << 48) - 1ULL,
        (1ULL << 51) - 1ULL, (1ULL << 54) - 1ULL, (1ULL << 57) - 1ULL
    };
    size_t bit_limit = buf_len * 8u;
    if (b_end > bit_limit) b_end = bit_limit;
    if (b_start >= b_end) return false;

    size_t b = b_start;
    size_t safe_byte_lim = (buf_len >= 16u) ? (buf_len - 16u) : 0u;
    while (b < b_end) {
        size_t byte_idx = b >> 3;
        if (PF_LIKELY(byte_idx < safe_byte_lim && (b & 7u) == 0 && b + 48u <= b_end)) {
            uint64_t w0 = pf_load_le64(buf + byte_idx);
            uint64_t w1 = pf_load_le64(buf + byte_idx + 8u);
            /* Scan 48 bits (6 bytes) at once for bfinal=0, btype=2 (bits ...100 -> hdr==4) */
            uint64_t m_dyn = (~w0) & (~(w0 >> 1)) & (w0 >> 2) & ((1ULL << 48) - 1ULL);
            /* SWAR stored-block prefilter: checks sp[0]^sp[2]==0xFF && sp[1]^sp[3]==0xFF for k=1..6 */
            uint64_t st_a = (w0 >> 8)  | (w1 << 56);
            uint64_t st_c = (w0 >> 24) | (w1 << 40);
            uint64_t st_d = ~(st_a ^ st_c);
            uint64_t st_z = (st_d - 0x0101010101010101ULL) & (~st_d) & 0x8080808080808080ULL;
            bool maybe_stored = ((st_z & (st_z >> 8)) & 0x0000808080808080ULL) != 0ULL;
            if (PF_UNLIKELY(maybe_stored)) {
                for (unsigned sh = 0; sh < 48u; sh++) {
                    uint64_t w = (sh < 64u) ? (w0 >> sh) : 0u;
                    if ((w & 7u) == 0u) {
                        size_t bb = b + sh;
                        size_t byte_p = (bb + 10u) >> 3;
                        unsigned pad_bits = (unsigned)(byte_p * 8u - (bb + 3u));
                        if (((w >> 3) & ((1ULL << pad_bits) - 1ULL)) == 0 && byte_p + 4u <= buf_len) {
                            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
                            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
                            if (slen == (uint16_t)(~snlen) && slen >= 128u &&
                                byte_p + 4u + (size_t)slen + 4u <= buf_len &&
                                pf_verify_block(buf, buf_len, (byte_p + 4u + (size_t)slen) * 8u,
                                                bit_limit, 2, 4096u, hp_tmp)) {
                                *found_bit = bb;
                                return true;
                            }
                        }
                    }
                }
            }
            while (m_dyn != 0ULL) {
                unsigned sh = (unsigned)__builtin_ctzll(m_dyn);
                m_dyn &= m_dyn - 1ULL;
                uint64_t w = (sh == 0u) ? w0 : ((w0 >> sh) | (w1 << (64u - sh)));
                unsigned hclen = 4u + (unsigned)((w >> 13) & 15u);
                unsigned sh17 = sh + 17u;
                uint64_t cl_bits = (sh17 < 64u)
                    ? ((w0 >> sh17) | (w1 << (64u - sh17)))
                    : (w1 >> (sh17 - 64u));
                /* Branchless full-hclen Kraft sum: 5 L1 lookups, 0 intermediate branches */
                uint64_t mcl = cl_bits & pf_cl_mask[hclen];
                uint32_t acc = (uint32_t)pf_kraft4[mcl & 4095u]
                             + (uint32_t)pf_kraft4[(mcl >> 12) & 4095u]
                             + (uint32_t)pf_kraft4[(mcl >> 24) & 4095u]
                             + (uint32_t)pf_kraft4[(mcl >> 36) & 4095u]
                             + (uint32_t)pf_kraft4[(mcl >> 48) & 511u];
                if (PF_UNLIKELY((acc & 2047u) == 128u)) {
                    uint32_t hlit_raw  = (uint32_t)((w >> 3) & 31u);
                    uint32_t hdist_raw = (uint32_t)((w >> 8) & 31u);
                    if (hlit_raw <= 29u && hdist_raw <= 29u) {
                        size_t tp = b + sh + 3u;
                        if (pf_parse_dynamic_trees_ex(buf, buf_len, &tp, bit_limit,
                                                      hp_tmp, false) == 0 &&
                            pf_verify_block(buf, buf_len, b + sh, bit_limit, 2,
                                            4096u, hp_tmp)) {
                            *found_bit = b + sh;
                            return true;
                        }
                    }
                }
            }
            b += 48u;
            continue;
        }
        uint64_t w = pf_peek57(buf, buf_len, b);
        uint32_t hdr = (uint32_t)(w & 7u);
        if (hdr == 4u) {
            uint32_t hlit_raw  = (uint32_t)((w >> 3) & 31u);
            uint32_t hdist_raw = (uint32_t)((w >> 8) & 31u);
            if (hlit_raw <= 29u && hdist_raw <= 29u && b + 17u < bit_limit) {
                unsigned hclen = 4u + (unsigned)((w >> 13) & 15u);
                if (b + 17u + (size_t)hclen * 3u <= bit_limit) {
                    uint64_t cl_bits = pf_peek57(buf, buf_len, b + 17u);
                    unsigned kraft = 0, nz = 0;
                    for (unsigned i = 0; i < hclen; i++) {
                        unsigned l = (unsigned)((cl_bits >> (i * 3u)) & 7u);
                        if (l) {
                            nz++;
                            kraft += pf_kraft7[l];
                            if (kraft > 128u) break;
                        }
                    }
                    if ((kraft == 128u || (kraft == 64u && nz == 1u)) &&
                        pf_verify_block(buf, buf_len, b, bit_limit, 2, 16384u, hp_tmp)) {
                        *found_bit = b;
                        return true;
                    }
                }
            }
        } else if (hdr == 0u) {
            size_t byte_p = (b + 10u) >> 3;
            unsigned pad_bits = (unsigned)(byte_p * 8u - (b + 3u));
            if (((w >> 3) & ((1ULL << pad_bits) - 1ULL)) == 0 && byte_p + 4u <= buf_len) {
                uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
                uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
                if (slen == (uint16_t)(~snlen) && slen >= 128u &&
                    byte_p + 4u + (size_t)slen + 4u <= buf_len) {
                    if (pf_verify_block(buf, buf_len, (byte_p + 4u + (size_t)slen) * 8u,
                                        bit_limit, 2, 4096u, hp_tmp)) {
                        *found_bit = b;
                        return true;
                    }
                }
            }
        }
        b++;
    }
    return false;
}

/* ==================== Chunk Buffers & Worker State ==================== */

typedef struct pf_chunk_state {
    int      thread_idx;
    size_t   target_bit;
    bool     cand_found;
    size_t   cand_bit;

    bool     absorbed;
    bool     hit_stream_end;
    bool     used_zng;
    int      err;
    size_t   end_bit;

    uint16_t *spec_raw;
    uint16_t *spec_buf;
    size_t    spec_cap;
    size_t    spec_prefix_len;

    uint8_t  *out_raw;
    uint8_t  *out_buf;
    size_t    out_cap;
    size_t    out_len;

    pf_huff_pair huff;
    uint8_t      dict_tmp[PF_WIN_SIZE];

    uint8_t   prev_win_copy[PF_WIN_SIZE];
    size_t    prev_win_copy_len;
    uint8_t  *resolve_map;
    uint64_t  global_off;
} pf_chunk_state;

static int pf_ensure_spec_cap(pf_chunk_state *c, size_t need) {
    if (need <= c->spec_cap) return 0;
    size_t ncap = c->spec_cap ? c->spec_cap : (64u * 1024u);
    while (ncap < need) {
        size_t step = (ncap >= 512u * 1024u) ? (ncap >> 2) : ncap;
        if (step < 64u * 1024u) step = 64u * 1024u;
        if (ncap > SIZE_MAX - step) { ncap = need; break; }
        ncap += step;
    }
    bool was_null = (c->spec_raw == NULL);
    uint16_t *nb = (uint16_t *)realloc(c->spec_raw, (PF_WIN_SIZE + ncap + 32u) * sizeof(uint16_t));
    if (!nb) return -1;
    if (was_null) {
        for (uint32_t i = 0; i < PF_WIN_SIZE; i++) {
            nb[i] = (uint16_t)(PF_MARKER_BIT | i);
        }
    }
    c->spec_raw = nb;
    c->spec_buf = nb + PF_WIN_SIZE;
    c->spec_cap = ncap;
    return 0;
}

static int pf_ensure_out_cap(pf_chunk_state *c, size_t need) {
    if (need <= c->out_cap) return 0;
    size_t ncap = c->out_cap ? c->out_cap : (256u * 1024u);
    while (ncap < need) {
        size_t step = (ncap >= 1024u * 1024u) ? (ncap >> 2) : ncap;
        if (step < 256u * 1024u) step = 256u * 1024u;
        if (ncap > SIZE_MAX - step) { ncap = need; break; }
        ncap += step;
    }
    uint8_t *nb = (uint8_t *)realloc(c->out_raw, PF_WIN_SIZE + ncap + 32u);
    if (!nb) return -1;
    c->out_raw = nb;
    c->out_buf = nb + PF_WIN_SIZE;
    c->out_cap = ncap;
    return 0;
}

/* ==================== Zlib-NG / Zlib Block-Mode Decoder ==================== */

typedef void (*pf_wait_stops_fn)(void *ctx, size_t *stops_out, int *stop_idx_out, bool *is_last_out);

static int pf_zng_decode_from(pf_chunk_state *c,
                              const uint8_t *buf, size_t buf_len,
                              size_t start_bit, size_t out_start_pos,
                              const uint8_t *dict, size_t dict_len,
                              const size_t *stop_bits, int stop_start_idx, int n_stops,
                              bool is_last_thread, size_t wave_target_bit,
                              int fd, size_t file_buf_base_off, size_t file_end_off,
                              pf_wait_stops_fn wait_stops, void *wait_ctx, size_t fast_hint_bit) {
    bp_pf_zstream zs;
    memset(&zs, 0, sizeof(zs));
    if (pf_inflateInit2(&zs, -15) != Z_OK) return -1;

    size_t start_byte = start_bit >> 3;
    int b_rem = (int)(start_bit & 7u);
    if (start_byte > buf_len) {
        pf_inflateEnd(&zs);
        return -1;
    }

    size_t bytes_consumed = start_byte;
    if (b_rem != 0) {
        if (start_byte >= buf_len) {
            pf_inflateEnd(&zs);
            return -1;
        }
        int nbits = 8 - b_rem;
        int val = (int)(buf[start_byte] >> b_rem);
        if (pf_inflatePrime(&zs, nbits, val) != Z_OK) {
            pf_inflateEnd(&zs);
            return -1;
        }
        bytes_consumed = start_byte + 1u;
    }

    if (dict && dict_len > 0) {
        if (pf_inflateSetDict(&zs, dict, (uInt)dict_len) != Z_OK) {
            pf_inflateEnd(&zs);
            return -1;
        }
    }

    size_t out_pos = out_start_pos;
    int stop_idx = stop_start_idx;
    int err = 0;

    /* Fast-forward with Z_NO_FLUSH until within 64 KiB of first stop boundary */
    size_t fast_target_byte = 0;
    if (wait_stops && fast_hint_bit > 0) {
        size_t sbyte = fast_hint_bit >> 3;
        if (sbyte <= buf_len && sbyte > bytes_consumed + 128u * 1024u) {
            fast_target_byte = sbyte - 65536u;
        }
    } else if (!is_last_thread && stop_idx < n_stops && stop_bits[stop_idx] > 0) {
        size_t sbyte = stop_bits[stop_idx] >> 3;
        if (sbyte > bytes_consumed + 128u * 1024u) {
            fast_target_byte = sbyte - 65536u;
        }
    } else if (is_last_thread) {
        size_t wbyte = wave_target_bit >> 3;
        if (wbyte <= buf_len && wbyte > bytes_consumed + 128u * 1024u) {
            fast_target_byte = wbyte - 65536u;
        }
    }

    if (fast_target_byte > bytes_consumed) {
        zs.next_in = (Bytef *)(uintptr_t)(buf + bytes_consumed);
        size_t fast_in = fast_target_byte - bytes_consumed;
        zs.avail_in = fast_in > 0x40000000u ? 0x40000000u : (uInt)fast_in;
        while (zs.avail_in > 0) {
            if (pf_ensure_out_cap(c, out_pos + 256u * 1024u) != 0) {
                pf_inflateEnd(&zs);
                return -1;
            }
            size_t out_avail = c->out_cap - out_pos;
            uInt out_chunk = out_avail > 0x40000000u ? 0x40000000u : (uInt)out_avail;
            zs.next_out = (Bytef *)(c->out_buf + out_pos);
            zs.avail_out = out_chunk;
            const Bytef *in_before = zs.next_in;
            int rc = pf_inflate(&zs, Z_NO_FLUSH);
            bytes_consumed += (size_t)(zs.next_in - in_before);
            out_pos += (size_t)(out_chunk - zs.avail_out);
            if (rc == Z_STREAM_END) {
                c->hit_stream_end = true;
                c->end_bit = bytes_consumed * 8u;
                pf_inflateEnd(&zs);
                c->used_zng = true;
                c->out_len = out_pos;
                return 0;
            }
            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                pf_inflateEnd(&zs);
                return -1;
            }
        }
    }

    size_t deferred_stops[PF_MAX_CHUNKS] = {0};
    if (wait_stops) {
        wait_stops(wait_ctx, deferred_stops, &stop_idx, &is_last_thread);
        stop_bits = deferred_stops;
    }

    zs.next_in = (Bytef *)(uintptr_t)(buf + bytes_consumed);
    size_t avail_in_sz = buf_len - bytes_consumed;
    zs.avail_in = avail_in_sz > 0x40000000u ? 0x40000000u : (uInt)avail_in_sz;

    uint8_t *ext_buf = NULL;
    size_t ext_cap = 0;
    size_t file_cursor = file_buf_base_off + bytes_consumed + zs.avail_in;

    for (;;) {
        if (zs.avail_in == 0) {
            size_t rem_buf = (bytes_consumed < buf_len) ? (buf_len - bytes_consumed) : 0;
            if (rem_buf > 0 && zs.next_in >= buf && zs.next_in < buf + buf_len) {
                zs.avail_in = rem_buf > 0x40000000u ? 0x40000000u : (uInt)rem_buf;
            } else if (is_last_thread && fd >= 0 && file_cursor < file_end_off) {
                if (!ext_buf) {
                    ext_cap = 256u * 1024u;
                    ext_buf = (uint8_t *)malloc(ext_cap);
                    if (!ext_buf) { err = -1; break; }
                }
                size_t want = file_end_off - file_cursor;
                if (want > ext_cap) want = ext_cap;
                ssize_t got = pf_pread_exact(fd, ext_buf, want, file_cursor);
                if (got <= 0) { err = -1; break; }
                file_cursor += (size_t)got;
                zs.next_in = ext_buf;
                zs.avail_in = (uInt)got;
            }
        }

        if (pf_ensure_out_cap(c, out_pos + 128u * 1024u) != 0) {
            err = -1;
            break;
        }
        size_t out_avail = c->out_cap - out_pos;
        uInt out_chunk = out_avail > 0x40000000u ? 0x40000000u : (uInt)out_avail;
        zs.next_out = (Bytef *)(c->out_buf + out_pos);
        zs.avail_out = out_chunk;

        const Bytef *in_before = zs.next_in;
        int rc = pf_inflate(&zs, Z_BLOCK);
        bytes_consumed += (size_t)(zs.next_in - in_before);
        out_pos += (size_t)(out_chunk - zs.avail_out);

        size_t cur_bit = bytes_consumed * 8u - (size_t)(zs.data_type & 7u);
        bool blk_end = (zs.data_type & 0x80) != 0;
        bool bfinal_done = (rc == Z_STREAM_END) || ((zs.data_type & 0x40) && blk_end);

        if (bfinal_done) {
            c->hit_stream_end = true;
            c->end_bit = cur_bit;
            break;
        }
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            err = -1;
            break;
        }
        if (rc == Z_BUF_ERROR && zs.avail_in == 0) {
            err = -1;
            break;
        }

        if (blk_end) {
            if (!is_last_thread) {
                while (stop_idx < n_stops &&
                       (stop_bits[stop_idx] == 0 || cur_bit > stop_bits[stop_idx])) {
                    stop_idx++;
                }
                if ((stop_idx < n_stops && cur_bit == stop_bits[stop_idx]) ||
                    (stop_idx >= n_stops && cur_bit >= wave_target_bit)) {
                    c->end_bit = cur_bit;
                    break;
                }
            } else {
                if (cur_bit >= wave_target_bit) {
                    c->end_bit = cur_bit;
                    break;
                }
            }
        }
    }

    free(ext_buf);
    pf_inflateEnd(&zs);
    if (err != 0) return -1;
    c->used_zng = true;
    c->out_len = out_pos;
    return 0;
}

/* Compact noinline hot loops: keeps register pressure low (zero spills in hot loop)
 * and keeps the inner decode kernel small enough to stay resident in L1I / op-cache.
 * Returns: 1 = EOB reached, 0 = safe input/output boundary hit, -1 = invalid code. */
static PF_NOINLINE int pf_u8_fast_block(const pf_huff_pair * restrict hp,
                                        const uint8_t **in_pp,
                                        const uint8_t *in_safe_end,
                                        uint8_t **out_pp,
                                        uint8_t *out_safe_end,
                                        uint64_t *bbp,
                                        int *cntp) {
    const uint32_t * restrict ltab = hp->ltab;
    const uint32_t * restrict dtab = hp->dtab;
    const uint8_t *in_p = *in_pp;
    uint8_t *out_p = *out_pp;
    uint64_t bb = *bbp;
    unsigned cnt = (unsigned)*cntp;
    if (in_p > in_safe_end || out_p >= out_safe_end) return 0;

    uint32_t e = ltab[bb & PF_LIT_MASK];
    while (in_p <= in_safe_end && out_p < out_safe_end) {
        if ((int32_t)e < 0) {
            unsigned len = (uint8_t)e;
            bb >>= len;
            cnt -= len;
            *out_p++ = (uint8_t)(e >> 8);
            e = ltab[bb & PF_LIT_MASK];
            if ((int32_t)e < 0) {
                len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                *out_p++ = (uint8_t)(e >> 8);
                e = ltab[bb & PF_LIT_MASK];
                if ((int32_t)e < 0) {
                    len = (uint8_t)e;
                    bb >>= len;
                    cnt -= len;
                    *out_p++ = (uint8_t)(e >> 8);
                    e = ltab[bb & PF_LIT_MASK];
                    if ((int32_t)e < 0) {
                        len = (uint8_t)e;
                        bb >>= len;
                        cnt -= len;
                        *out_p++ = (uint8_t)(e >> 8);
                        e = ltab[bb & PF_LIT_MASK];
                        if ((int32_t)e < 0) {
                            len = (uint8_t)e;
                            bb >>= len;
                            cnt -= len;
                            *out_p++ = (uint8_t)(e >> 8);
                            bb |= pf_load_le64(in_p) << cnt;
                            in_p += (63u - cnt) >> 3;
                            cnt |= 56u;
                            e = ltab[bb & PF_LIT_MASK];
                            continue;
                        }
                    }
                }
            }
            bb |= pf_load_le64(in_p) << cnt;
            in_p += (63u - cnt) >> 3;
            cnt |= 56u;
        }
        if (PF_UNLIKELY(e & PF_ENTRY_EXCEPT)) {
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
            uint32_t sb = (uint8_t)e;
            uint32_t soff = (e >> 16) & 0x1FFFu;
            e = ltab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
            if ((int32_t)e < 0) {
                unsigned len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                *out_p++ = (uint8_t)(e >> 8);
                bb |= pf_load_le64(in_p) << cnt;
                in_p += (63u - cnt) >> 3;
                cnt |= 56u;
                e = ltab[bb & PF_LIT_MASK];
                continue;
            }
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
        }
        uint32_t ltot = (uint8_t)e;
        uint32_t llen = (uint8_t)(e >> 8);
        uint32_t mlen = e >> 16;
        uint64_t bb_d = bb >> (e & 63u);
        uint32_t de = dtab[bb_d & PF_DIST_MASK];
        uint32_t lex = ltot - llen;
#ifdef __BMI2__
        mlen += (uint32_t)_bzhi_u64(bb >> llen, lex);
#else
        mlen += (uint32_t)(bb >> llen) & ((1u << (lex & 15u)) - 1u);
#endif
        cnt -= ltot;
#if defined(__GNUC__) || defined(__clang__)
        __asm__("" : "+r"(cnt));
#endif
        if (PF_UNLIKELY((int32_t)de < 0)) {
            if (PF_UNLIKELY(de & 0x40000000u)) return -1;
            uint32_t sb = (uint8_t)de;
            uint32_t soff = (de >> 16) & 0x3FFFu;
            de = dtab[soff + ((bb_d >> PF_DIST_BITS) & ((1u << sb) - 1u))];
            if (PF_UNLIKELY((int32_t)de < 0)) return -1;
        }
        uint32_t dtot = (uint8_t)de;
        uint32_t dlen = (uint8_t)(de >> 8);
        uint32_t dbase = de >> 16;
        bb = bb_d >> (de & 63u);
        cnt -= dtot;

        bb |= pf_load_le64(in_p) << cnt;
        in_p += (63u - cnt) >> 3;
        cnt |= 56u;
        e = ltab[bb & PF_LIT_MASK];

        uint32_t dex = dtot - dlen;
#ifdef __BMI2__
        uint32_t dist = dbase + (uint32_t)_bzhi_u64(bb_d >> dlen, dex);
#else
        uint32_t dist = dbase + ((uint32_t)(bb_d >> dlen) & ((1u << (dex & 15u)) - 1u));
#endif

        const uint8_t *src_p = out_p - dist;
#if defined(__AVX2__)
        if (PF_LIKELY(dist >= 32u)) {
            _mm256_storeu_si256((__m256i *)out_p, _mm256_loadu_si256((const __m256i *)src_p));
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do {
                    _mm256_storeu_si256((__m256i *)(out_p + k), _mm256_loadu_si256((const __m256i *)(src_p + k)));
                    k += 32u;
                } while (k < mlen);
            }
        } else if (dist >= 16u) {
            _mm_storeu_si128((__m128i *)out_p, _mm_loadu_si128((const __m128i *)src_p));
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), _mm_loadu_si128((const __m128i *)(src_p + k)));
                    k += 16u;
                } while (k < mlen);
            }
        } else if (dist == 1u) {
            __m256i v = _mm256_set1_epi8((char)src_p[0]);
            _mm256_storeu_si256((__m256i *)out_p, v);
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do {
                    _mm256_storeu_si256((__m256i *)(out_p + k), v);
                    k += 32u;
                } while (k < mlen);
            }
        } else {
            static const uint8_t repeat[16][16] = {
#define PF_REP(i) (16-(i)), (16-(i)+1%(i)), (16-(i)+2%(i)), (16-(i)+3%(i)), \
                  (16-(i)+4%(i)), (16-(i)+5%(i)), (16-(i)+6%(i)), (16-(i)+7%(i)), \
                  (16-(i)+8%(i)), (16-(i)+9%(i)), (16-(i)+10%(i)), (16-(i)+11%(i)), \
                  (16-(i)+12%(i)), (16-(i)+13%(i)), (16-(i)+14%(i)), (16-(i)+15%(i))
                {0}, {PF_REP(1)}, {PF_REP(2)}, {PF_REP(3)}, {PF_REP(4)}, {PF_REP(5)},
                {PF_REP(6)}, {PF_REP(7)}, {PF_REP(8)}, {PF_REP(9)}, {PF_REP(10)},
                {PF_REP(11)}, {PF_REP(12)}, {PF_REP(13)}, {PF_REP(14)}, {PF_REP(15)}
#undef PF_REP
            };
            static const uint8_t step_tbl[16] = {
                0, 16, 16, 15, 16, 15, 12, 14, 16, 9, 10, 11, 12, 13, 14, 15
            };
            __m128i mask = _mm_loadu_si128((const __m128i *)repeat[dist]);
            __m128i word = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(out_p - 16)), mask);
            uint32_t step = step_tbl[dist];
            uint32_t k = 0;
            do {
                _mm_storeu_si128((__m128i *)(out_p + k), word);
                k += step;
            } while (k < mlen);
        }
#elif defined(__SSE2__)
        if (PF_LIKELY(dist >= 32u)) {
            _mm_storeu_si128((__m128i *)out_p, _mm_loadu_si128((const __m128i *)src_p));
            _mm_storeu_si128((__m128i *)(out_p + 16), _mm_loadu_si128((const __m128i *)(src_p + 16)));
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), _mm_loadu_si128((const __m128i *)(src_p + k)));
                    _mm_storeu_si128((__m128i *)(out_p + k + 16), _mm_loadu_si128((const __m128i *)(src_p + k + 16)));
                    k += 32u;
                } while (k < mlen);
            }
        } else if (dist >= 16u) {
            _mm_storeu_si128((__m128i *)out_p, _mm_loadu_si128((const __m128i *)src_p));
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), _mm_loadu_si128((const __m128i *)(src_p + k)));
                    k += 16u;
                } while (k < mlen);
            }
        } else if (dist == 1u) {
            __m128i v = _mm_set1_epi8((char)src_p[0]);
            _mm_storeu_si128((__m128i *)out_p, v);
            _mm_storeu_si128((__m128i *)(out_p + 16), v);
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), v);
                    _mm_storeu_si128((__m128i *)(out_p + k + 16), v);
                    k += 32u;
                } while (k < mlen);
            }
        } else if (dist == 3u) {
            char v0 = (char)src_p[0], v1 = (char)src_p[1], v2 = (char)src_p[2];
            __m128i w = _mm_setr_epi8(v0, v1, v2, v0, v1, v2, v0, v1, v2, v0, v1, v2, v0, v1, v2, v0);
            uint32_t k = 0;
            do {
                _mm_storeu_si128((__m128i *)(out_p + k), w);
                k += 15u;
            } while (k < mlen);
        } else if (dist >= 8u) {
            uint64_t w;
            memcpy(&w, src_p, 8u); memcpy(out_p, &w, 8u);
            if (mlen > 8u) {
                uint32_t k = 8u;
                do { memcpy(&w, src_p + k, 8u); memcpy(out_p + k, &w, 8u); k += 8u; } while (k < mlen);
            }
        } else {
            for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        if (PF_LIKELY(dist >= 16u)) {
            vst1q_u8(out_p, vld1q_u8(src_p));
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                if (dist >= 32u) {
                    vst1q_u8(out_p + 16u, vld1q_u8(src_p + 16u));
                    k = 32u;
                    while (k < mlen) {
                        uint8x16_t v0 = vld1q_u8(src_p + k);
                        uint8x16_t v1 = vld1q_u8(src_p + k + 16u);
                        vst1q_u8(out_p + k, v0);
                        vst1q_u8(out_p + k + 16u, v1);
                        k += 32u;
                    }
                } else {
                    do {
                        vst1q_u8(out_p + k, vld1q_u8(src_p + k));
                        k += 16u;
                    } while (k < mlen);
                }
            }
        } else if (dist == 1u) {
            uint8x16_t v = vdupq_n_u8(src_p[0]);
            vst1q_u8(out_p, v);
            if (PF_UNLIKELY(mlen > 16u)) {
                vst1q_u8(out_p + 16u, v);
                uint32_t k = 32u;
                while (k < mlen) {
                    vst1q_u8(out_p + k, v);
                    vst1q_u8(out_p + k + 16u, v);
                    k += 32u;
                }
            }
        } else {
            static const uint8_t pfn_rep[16][16] = {
#define PF_REP(i) (16-(i)), (16-(i)+1%(i)), (16-(i)+2%(i)), (16-(i)+3%(i)), \
                  (16-(i)+4%(i)), (16-(i)+5%(i)), (16-(i)+6%(i)), (16-(i)+7%(i)), \
                  (16-(i)+8%(i)), (16-(i)+9%(i)), (16-(i)+10%(i)), (16-(i)+11%(i)), \
                  (16-(i)+12%(i)), (16-(i)+13%(i)), (16-(i)+14%(i)), (16-(i)+15%(i))
                {PF_REP(1)}, {PF_REP(2)}, {PF_REP(3)}, {PF_REP(4)}, {PF_REP(5)},
                {PF_REP(6)}, {PF_REP(7)}, {PF_REP(8)}, {PF_REP(9)}, {PF_REP(10)},
                {PF_REP(11)}, {PF_REP(12)}, {PF_REP(13)}, {PF_REP(14)}, {PF_REP(15)}
#undef PF_REP
            };
            static const uint8_t pfn_step[16] = {
                0, 16, 16, 15, 16, 15, 12, 14, 16, 9, 10, 11, 12, 13, 14, 15
            };
            uint8x16_t pmask = vld1q_u8(pfn_rep[dist - 1u]);
            uint8x16_t word = vqtbl1q_u8(vld1q_u8(out_p - 16), pmask);
            uint32_t step = pfn_step[dist];
            vst1q_u8(out_p, word);
            if (PF_UNLIKELY(mlen > step)) {
                uint32_t k = step;
                do {
                    vst1q_u8(out_p + k, word);
                    k += step;
                } while (k < mlen);
            }
        }
#else
        if (PF_LIKELY(dist >= 32u)) {
            memcpy(out_p, src_p, 32u);
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do { memcpy(out_p + k, src_p + k, 32u); k += 32u; } while (k < mlen);
            }
        } else if (dist >= 16u) {
            memcpy(out_p, src_p, 16u);
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do { memcpy(out_p + k, src_p + k, 16u); k += 16u; } while (k < mlen);
            }
        } else if (dist >= 8u) {
            memcpy(out_p, src_p, 8u);
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do { memcpy(out_p + k, src_p + k, 8u); k += 8u; } while (k < mlen);
            }
        } else if (dist == 3u) {
            uint8_t v0 = src_p[0], v1 = src_p[1], v2 = src_p[2];
            uint64_t p0 = (uint64_t)v0 | ((uint64_t)v1 << 8) | ((uint64_t)v2 << 16) | ((uint64_t)v0 << 24)
                        | ((uint64_t)v1 << 32) | ((uint64_t)v2 << 40) | ((uint64_t)v0 << 48) | ((uint64_t)v1 << 56);
            uint64_t p1 = (uint64_t)v2 | ((uint64_t)v0 << 8) | ((uint64_t)v1 << 16) | ((uint64_t)v2 << 24)
                        | ((uint64_t)v0 << 32) | ((uint64_t)v1 << 40) | ((uint64_t)v2 << 48) | ((uint64_t)v0 << 56);
            uint64_t p2 = (uint64_t)v1 | ((uint64_t)v2 << 8) | ((uint64_t)v0 << 16) | ((uint64_t)v1 << 24)
                        | ((uint64_t)v2 << 32) | ((uint64_t)v0 << 40) | ((uint64_t)v1 << 48) | ((uint64_t)v2 << 56);
            uint32_t k = 0;
            do {
                memcpy(out_p + k + 0u,  &p0, 8u);
                memcpy(out_p + k + 8u,  &p1, 8u);
                memcpy(out_p + k + 16u, &p2, 8u);
                k += 24u;
            } while (k < mlen);
        } else if (dist >= 4u) {
            uint32_t k = 0;
            do { memcpy(out_p + k, src_p + k, 4u); k += 4u; } while (k < mlen);
        } else if (dist == 1u) {
            memset(out_p, src_p[0], mlen);
        } else {
            for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
        }
#endif
        out_p += mlen;
    }
    *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
    return 0;
}

static inline void pf_copy_match_u8(uint8_t *out_p, uint32_t dist, uint32_t mlen) {
    const uint8_t *src_p = out_p - dist;
#if defined(__ARM_NEON) || defined(__aarch64__)
    static const uint8_t pfn_rep[16][16] = {
#define PF_REP2(i) (16-(i)), (16-(i)+1%(i)), (16-(i)+2%(i)), (16-(i)+3%(i)), \
                   (16-(i)+4%(i)), (16-(i)+5%(i)), (16-(i)+6%(i)), (16-(i)+7%(i)), \
                   (16-(i)+8%(i)), (16-(i)+9%(i)), (16-(i)+10%(i)), (16-(i)+11%(i)), \
                   (16-(i)+12%(i)), (16-(i)+13%(i)), (16-(i)+14%(i)), (16-(i)+15%(i))
        {PF_REP2(1)}, {PF_REP2(2)}, {PF_REP2(3)}, {PF_REP2(4)}, {PF_REP2(5)},
        {PF_REP2(6)}, {PF_REP2(7)}, {PF_REP2(8)}, {PF_REP2(9)}, {PF_REP2(10)},
        {PF_REP2(11)}, {PF_REP2(12)}, {PF_REP2(13)}, {PF_REP2(14)}, {PF_REP2(15)}
#undef PF_REP2
    };
    static const uint8_t pfn_step[16] = {
        0, 16, 16, 15, 16, 15, 12, 14, 16, 9, 10, 11, 12, 13, 14, 15
    };
    if (PF_LIKELY(dist >= 16u)) {
        vst1q_u8(out_p, vld1q_u8(src_p));
        if (PF_UNLIKELY(mlen > 16u)) {
            uint32_t k = 16u;
            if (dist >= 32u) {
                vst1q_u8(out_p + 16u, vld1q_u8(src_p + 16u));
                k = 32u;
                while (k < mlen) {
                    uint8x16_t v0 = vld1q_u8(src_p + k);
                    uint8x16_t v1 = vld1q_u8(src_p + k + 16u);
                    vst1q_u8(out_p + k, v0);
                    vst1q_u8(out_p + k + 16u, v1);
                    k += 32u;
                }
            } else {
                do {
                    vst1q_u8(out_p + k, vld1q_u8(src_p + k));
                    k += 16u;
                } while (k < mlen);
            }
        }
    } else if (dist == 1u) {
        uint8x16_t v = vdupq_n_u8(src_p[0]);
        vst1q_u8(out_p, v);
        if (PF_UNLIKELY(mlen > 16u)) {
            vst1q_u8(out_p + 16u, v);
            uint32_t k = 32u;
            while (k < mlen) {
                vst1q_u8(out_p + k, v);
                vst1q_u8(out_p + k + 16u, v);
                k += 32u;
            }
        }
    } else {
        uint8x16_t pmask = vld1q_u8(pfn_rep[dist - 1u]);
        uint8x16_t word = vqtbl1q_u8(vld1q_u8(out_p - 16), pmask);
        uint32_t step = pfn_step[dist];
        vst1q_u8(out_p, word);
        if (PF_UNLIKELY(mlen > step)) {
            uint32_t k = step;
            do {
                vst1q_u8(out_p + k, word);
                k += step;
            } while (k < mlen);
        }
    }
#else
    if (PF_LIKELY(dist >= 16u)) {
        memcpy(out_p, src_p, 16u);
        if (PF_UNLIKELY(mlen > 16u)) {
            uint32_t k = 16u;
            do { memcpy(out_p + k, src_p + k, 16u); k += 16u; } while (k < mlen);
        }
    } else if (dist == 1u) {
        memset(out_p, src_p[0], mlen);
    } else {
        for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
    }
#endif
}

/* Two-lane interleaved DEFLATE u8 block decoder: runs two independent chunks
 * simultaneously so out-of-order cores (especially ARM64 Apple Silicon) hide
 * the 4-cycle L1 Huffman table lookup latency across the two dependency chains.
 * Returns: 0 = boundary hit, 1 = lane 0 EOB, 2 = lane 1 EOB, -1/-2 = error. */
static PF_NOINLINE int pf_u8_fast_block_2x(
    const pf_huff_pair * restrict hp0, const uint8_t **in_pp0, const uint8_t *in_safe0,
    uint8_t **out_pp0, uint8_t *out_safe0, uint64_t *bbp0, int *cntp0,
    const pf_huff_pair * restrict hp1, const uint8_t **in_pp1, const uint8_t *in_safe1,
    uint8_t **out_pp1, uint8_t *out_safe1, uint64_t *bbp1, int *cntp1) {
    const uint32_t * restrict ltab0 = hp0->ltab;
    const uint32_t * restrict dtab0 = hp0->dtab;
    const uint8_t *in0 = *in_pp0;
    uint8_t *out0 = *out_pp0;
    uint64_t bb0 = *bbp0;
    unsigned cnt0 = (unsigned)*cntp0;

    const uint32_t * restrict ltab1 = hp1->ltab;
    const uint32_t * restrict dtab1 = hp1->dtab;
    const uint8_t *in1 = *in_pp1;
    uint8_t *out1 = *out_pp1;
    uint64_t bb1 = *bbp1;
    unsigned cnt1 = (unsigned)*cntp1;

    if (in0 > in_safe0 || out0 >= out_safe0 || in1 > in_safe1 || out1 >= out_safe1) return 0;

    uint32_t e0 = ltab0[bb0 & PF_LIT_MASK];
    uint32_t e1 = ltab1[bb1 & PF_LIT_MASK];
    int rc = 0;

    while (in0 <= in_safe0 && out0 < out_safe0 && in1 <= in_safe1 && out1 < out_safe1) {
        /* Fast dual-literal path: both lanes emit 1-2 packed literals in lockstep */
        if (((int32_t)e0 < 0) & ((int32_t)e1 < 0)) {
            unsigned l0 = (uint8_t)e0, l1 = (uint8_t)e1;
            uint16_t p0 = (uint16_t)(e0 >> 8), p1 = (uint16_t)(e1 >> 8);
            bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
            bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
            e0 = ltab0[bb0 & PF_LIT_MASK];
            e1 = ltab1[bb1 & PF_LIT_MASK];
            if (((int32_t)e0 < 0) & ((int32_t)e1 < 0)) {
                l0 = (uint8_t)e0; l1 = (uint8_t)e1;
                p0 = (uint16_t)(e0 >> 8); p1 = (uint16_t)(e1 >> 8);
                bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
                bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
                e0 = ltab0[bb0 & PF_LIT_MASK];
                e1 = ltab1[bb1 & PF_LIT_MASK];
                if (((int32_t)e0 < 0) & ((int32_t)e1 < 0)) {
                    l0 = (uint8_t)e0; l1 = (uint8_t)e1;
                    p0 = (uint16_t)(e0 >> 8); p1 = (uint16_t)(e1 >> 8);
                    bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
                    bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
                    e0 = ltab0[bb0 & PF_LIT_MASK];
                    e1 = ltab1[bb1 & PF_LIT_MASK];
                    if (((int32_t)e0 < 0) & ((int32_t)e1 < 0)) {
                        l0 = (uint8_t)e0; l1 = (uint8_t)e1;
                        p0 = (uint16_t)(e0 >> 8); p1 = (uint16_t)(e1 >> 8);
                        bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
                        bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
                        e0 = ltab0[bb0 & PF_LIT_MASK];
                        e1 = ltab1[bb1 & PF_LIT_MASK];
                        if (((int32_t)e0 < 0) & ((int32_t)e1 < 0)) {
                            l0 = (uint8_t)e0; l1 = (uint8_t)e1;
                            p0 = (uint16_t)(e0 >> 8); p1 = (uint16_t)(e1 >> 8);
                            bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
                            bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
                            bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
                            bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
                            e0 = ltab0[bb0 & PF_LIT_MASK];
                            e1 = ltab1[bb1 & PF_LIT_MASK];
                            continue;
                        }
                    }
                }
            }
            bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
            bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
        }

        /* Fast dual-match path: both lanes are normal matches — overlap dtab & ltab loads! */
        if ((((e0 | e1) & (0x80000000u | PF_ENTRY_EXCEPT)) == 0u)) {
            uint32_t ltot0 = (uint8_t)e0, llen0 = (uint8_t)(e0 >> 8);
            uint32_t ltot1 = (uint8_t)e1, llen1 = (uint8_t)(e1 >> 8);
            uint32_t mlen0 = (e0 >> 16) + ((uint32_t)(bb0 >> llen0) & ((1u << (ltot0 - llen0)) - 1u));
            uint32_t mlen1 = (e1 >> 16) + ((uint32_t)(bb1 >> llen1) & ((1u << (ltot1 - llen1)) - 1u));
            uint64_t bb_d0 = bb0 >> (e0 & 63u);
            uint64_t bb_d1 = bb1 >> (e1 & 63u);
            uint32_t de0 = dtab0[bb_d0 & PF_DIST_MASK];
            uint32_t de1 = dtab1[bb_d1 & PF_DIST_MASK];
            if (PF_LIKELY(((int32_t)(de0 | de1)) >= 0)) {
                uint32_t dtot0 = (uint8_t)de0, dlen0 = (uint8_t)(de0 >> 8);
                uint32_t dtot1 = (uint8_t)de1, dlen1 = (uint8_t)(de1 >> 8);
                uint32_t dist0 = (de0 >> 16) + ((uint32_t)(bb_d0 >> dlen0) & ((1u << (dtot0 - dlen0)) - 1u));
                uint32_t dist1 = (de1 >> 16) + ((uint32_t)(bb_d1 >> dlen1) & ((1u << (dtot1 - dlen1)) - 1u));
                bb0 = bb_d0 >> (de0 & 63u); cnt0 -= ltot0 + dtot0;
                bb1 = bb_d1 >> (de1 & 63u); cnt1 -= ltot1 + dtot1;
                bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
                bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
                e0 = ltab0[bb0 & PF_LIT_MASK];
                e1 = ltab1[bb1 & PF_LIT_MASK];
                pf_copy_match_u8(out0, dist0, mlen0); out0 += mlen0;
                pf_copy_match_u8(out1, dist1, mlen1); out1 += mlen1;
                continue;
            }
        }

        /* Step lane 0 */
        if ((int32_t)e0 < 0) {
            unsigned l0 = (uint8_t)e0;
            uint16_t p0 = (uint16_t)(e0 >> 8);
            bb0 >>= l0; cnt0 -= l0; memcpy(out0, &p0, 2u); out0 += (e0 >> 24) & 3u;
            bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
            e0 = ltab0[bb0 & PF_LIT_MASK];
        } else {
            if (PF_UNLIKELY(e0 & PF_ENTRY_EXCEPT)) {
                if (PF_UNLIKELY(e0 & 0x20000000u)) {
                    unsigned l0 = (uint8_t)e0;
                    if (PF_UNLIKELY(l0 == 0)) { rc = -1; goto done; }
                    bb0 >>= l0; cnt0 -= l0;
                    rc = 1; goto done;
                }
                uint32_t sb = (uint8_t)e0;
                uint32_t soff = (e0 >> 16) & 0x1FFFu;
                e0 = ltab0[soff + ((bb0 >> PF_LIT_BITS) & ((1u << sb) - 1u))];
                if ((int32_t)e0 < 0) {
                    unsigned l0 = (uint8_t)e0;
                    bb0 >>= l0; cnt0 -= l0; *out0++ = (uint8_t)(e0 >> 8);
                    bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
                    e0 = ltab0[bb0 & PF_LIT_MASK];
                    goto step_lane1;
                }
                if (PF_UNLIKELY(e0 & 0x20000000u)) {
                    unsigned l0 = (uint8_t)e0;
                    if (PF_UNLIKELY(l0 == 0)) { rc = -1; goto done; }
                    bb0 >>= l0; cnt0 -= l0;
                    rc = 1; goto done;
                }
            }
            uint32_t ltot = (uint8_t)e0;
            uint32_t llen = (uint8_t)(e0 >> 8);
            uint32_t mlen = (e0 >> 16) + ((uint32_t)(bb0 >> llen) & ((1u << (ltot - llen)) - 1u));
            uint64_t bb_d = bb0 >> (e0 & 63u);
            uint32_t de = dtab0[bb_d & PF_DIST_MASK];
            cnt0 -= ltot;
            if (PF_UNLIKELY((int32_t)de < 0)) {
                if (PF_UNLIKELY(de & 0x40000000u)) { rc = -1; goto done; }
                uint32_t sb = (uint8_t)de;
                uint32_t soff = (de >> 16) & 0x3FFFu;
                de = dtab0[soff + ((bb_d >> PF_DIST_BITS) & ((1u << sb) - 1u))];
                if (PF_UNLIKELY((int32_t)de < 0)) { rc = -1; goto done; }
            }
            uint32_t dtot = (uint8_t)de;
            uint32_t dlen = (uint8_t)(de >> 8);
            uint32_t dist = (de >> 16) + ((uint32_t)(bb_d >> dlen) & ((1u << (dtot - dlen)) - 1u));
            bb0 = bb_d >> (de & 63u);
            cnt0 -= dtot;
            bb0 |= pf_load_le64(in0) << cnt0; in0 += (63u - cnt0) >> 3; cnt0 |= 56u;
            e0 = ltab0[bb0 & PF_LIT_MASK];
            pf_copy_match_u8(out0, dist, mlen);
            out0 += mlen;
        }

step_lane1:
        /* Step lane 1 */
        if ((int32_t)e1 < 0) {
            unsigned l1 = (uint8_t)e1;
            uint16_t p1 = (uint16_t)(e1 >> 8);
            bb1 >>= l1; cnt1 -= l1; memcpy(out1, &p1, 2u); out1 += (e1 >> 24) & 3u;
            bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
            e1 = ltab1[bb1 & PF_LIT_MASK];
        } else {
            if (PF_UNLIKELY(e1 & PF_ENTRY_EXCEPT)) {
                if (PF_UNLIKELY(e1 & 0x20000000u)) {
                    unsigned l1 = (uint8_t)e1;
                    if (PF_UNLIKELY(l1 == 0)) { rc = -2; goto done; }
                    bb1 >>= l1; cnt1 -= l1;
                    rc = 2; goto done;
                }
                uint32_t sb = (uint8_t)e1;
                uint32_t soff = (e1 >> 16) & 0x1FFFu;
                e1 = ltab1[soff + ((bb1 >> PF_LIT_BITS) & ((1u << sb) - 1u))];
                if ((int32_t)e1 < 0) {
                    unsigned l1 = (uint8_t)e1;
                    bb1 >>= l1; cnt1 -= l1; *out1++ = (uint8_t)(e1 >> 8);
                    bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
                    e1 = ltab1[bb1 & PF_LIT_MASK];
                    continue;
                }
                if (PF_UNLIKELY(e1 & 0x20000000u)) {
                    unsigned l1 = (uint8_t)e1;
                    if (PF_UNLIKELY(l1 == 0)) { rc = -2; goto done; }
                    bb1 >>= l1; cnt1 -= l1;
                    rc = 2; goto done;
                }
            }
            uint32_t ltot = (uint8_t)e1;
            uint32_t llen = (uint8_t)(e1 >> 8);
            uint32_t mlen = (e1 >> 16) + ((uint32_t)(bb1 >> llen) & ((1u << (ltot - llen)) - 1u));
            uint64_t bb_d = bb1 >> (e1 & 63u);
            uint32_t de = dtab1[bb_d & PF_DIST_MASK];
            cnt1 -= ltot;
            if (PF_UNLIKELY((int32_t)de < 0)) {
                if (PF_UNLIKELY(de & 0x40000000u)) { rc = -2; goto done; }
                uint32_t sb = (uint8_t)de;
                uint32_t soff = (de >> 16) & 0x3FFFu;
                de = dtab1[soff + ((bb_d >> PF_DIST_BITS) & ((1u << sb) - 1u))];
                if (PF_UNLIKELY((int32_t)de < 0)) { rc = -2; goto done; }
            }
            uint32_t dtot = (uint8_t)de;
            uint32_t dlen = (uint8_t)(de >> 8);
            uint32_t dist = (de >> 16) + ((uint32_t)(bb_d >> dlen) & ((1u << (dtot - dlen)) - 1u));
            bb1 = bb_d >> (de & 63u);
            cnt1 -= dtot;
            bb1 |= pf_load_le64(in1) << cnt1; in1 += (63u - cnt1) >> 3; cnt1 |= 56u;
            e1 = ltab1[bb1 & PF_LIT_MASK];
            pf_copy_match_u8(out1, dist, mlen);
            out1 += mlen;
        }
    }

done:
    *in_pp0 = in0; *out_pp0 = out0; *bbp0 = bb0; *cntp0 = (int)cnt0;
    *in_pp1 = in1; *out_pp1 = out1; *bbp1 = bb1; *cntp1 = (int)cnt1;
    return rc;
}

static PF_NOINLINE int pf_u8_checked_fast_block(const pf_huff_pair * restrict hp,
                                                const uint8_t **in_pp,
                                                const uint8_t *in_safe_end,
                                                uint8_t *dst_base,
                                                uint8_t **out_pp,
                                                uint8_t *out_safe_end,
                                                uint64_t *bbp,
                                                int *cntp) {
    const uint32_t * restrict ltab = hp->ltab;
    const uint32_t * restrict dtab = hp->dtab;
    const uint8_t *in_p = *in_pp;
    uint8_t *out_p = *out_pp;
    uint64_t bb = *bbp;
    unsigned cnt = (unsigned)*cntp;
    if (in_p > in_safe_end || out_p >= out_safe_end) return 0;

    uint32_t e = ltab[bb & PF_LIT_MASK];
    while (in_p <= in_safe_end && out_p < out_safe_end) {
        if ((int32_t)e < 0) {
            unsigned len = (uint8_t)e;
            bb >>= len;
            cnt -= len;
            uint16_t p0 = (uint16_t)(e >> 8);
            memcpy(out_p, &p0, 2u);
            out_p += (e >> 24) & 3u;
            e = ltab[bb & PF_LIT_MASK];
            if ((int32_t)e < 0) {
                len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                uint16_t p1 = (uint16_t)(e >> 8);
                memcpy(out_p, &p1, 2u);
                out_p += (e >> 24) & 3u;
                e = ltab[bb & PF_LIT_MASK];
                if ((int32_t)e < 0) {
                    len = (uint8_t)e;
                    bb >>= len;
                    cnt -= len;
                    uint16_t p2 = (uint16_t)(e >> 8);
                    memcpy(out_p, &p2, 2u);
                    out_p += (e >> 24) & 3u;
                    e = ltab[bb & PF_LIT_MASK];
                    if ((int32_t)e < 0) {
                        len = (uint8_t)e;
                        bb >>= len;
                        cnt -= len;
                        uint16_t p3 = (uint16_t)(e >> 8);
                        memcpy(out_p, &p3, 2u);
                        out_p += (e >> 24) & 3u;
                        e = ltab[bb & PF_LIT_MASK];
                        if ((int32_t)e < 0) {
                            len = (uint8_t)e;
                            bb >>= len;
                            cnt -= len;
                            uint16_t p4 = (uint16_t)(e >> 8);
                            memcpy(out_p, &p4, 2u);
                            out_p += (e >> 24) & 3u;
                            bb |= pf_load_le64(in_p) << cnt;
                            in_p += (63u - cnt) >> 3;
                            cnt |= 56u;
                            e = ltab[bb & PF_LIT_MASK];
                            continue;
                        }
                    }
                }
            }
            bb |= pf_load_le64(in_p) << cnt;
            in_p += (63u - cnt) >> 3;
            cnt |= 56u;
        }
        if (PF_UNLIKELY(e & PF_ENTRY_EXCEPT)) {
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
            uint32_t sb = (uint8_t)e;
            uint32_t soff = (e >> 16) & 0x1FFFu;
            e = ltab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
            if ((int32_t)e < 0) {
                unsigned len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                *out_p++ = (uint8_t)(e >> 8);
                bb |= pf_load_le64(in_p) << cnt;
                in_p += (63u - cnt) >> 3;
                cnt |= 56u;
                e = ltab[bb & PF_LIT_MASK];
                continue;
            }
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
        }
        uint32_t ltot = (uint8_t)e;
        uint32_t llen = (uint8_t)(e >> 8);
        uint32_t mlen = e >> 16;
        uint64_t bb_d = bb >> (e & 63u);
        uint32_t de = dtab[bb_d & PF_DIST_MASK];
        uint32_t lex = ltot - llen;
#ifdef __BMI2__
        mlen += (uint32_t)_bzhi_u64(bb >> llen, lex);
#else
        mlen += (uint32_t)(bb >> llen) & ((1u << (lex & 15u)) - 1u);
#endif
        cnt -= ltot;
#if defined(__GNUC__) || defined(__clang__)
        __asm__("" : "+r"(cnt));
#endif
        if (PF_UNLIKELY((int32_t)de < 0)) {
            if (PF_UNLIKELY(de & 0x40000000u)) return -1;
            uint32_t sb = (uint8_t)de;
            uint32_t soff = (de >> 16) & 0x3FFFu;
            de = dtab[soff + ((bb_d >> PF_DIST_BITS) & ((1u << sb) - 1u))];
            if (PF_UNLIKELY((int32_t)de < 0)) return -1;
        }
        uint32_t dtot = (uint8_t)de;
        uint32_t dlen = (uint8_t)(de >> 8);
        uint32_t dbase = de >> 16;
        bb = bb_d >> (de & 63u);
        cnt -= dtot;

        bb |= pf_load_le64(in_p) << cnt;
        in_p += (63u - cnt) >> 3;
        cnt |= 56u;
        e = ltab[bb & PF_LIT_MASK];

        uint32_t dex = dtot - dlen;
#ifdef __BMI2__
        uint32_t dist = dbase + (uint32_t)_bzhi_u64(bb_d >> dlen, dex);
#else
        uint32_t dist = dbase + ((uint32_t)(bb_d >> dlen) & ((1u << (dex & 15u)) - 1u));
#endif

        if (PF_UNLIKELY(dist > (size_t)(out_p - dst_base))) return -1;
        const uint8_t *src_p = out_p - dist;
        if (PF_LIKELY(dist >= 32u)) {
            memcpy(out_p, src_p, 32u);
            if (PF_UNLIKELY(mlen > 32u)) {
                uint32_t k = 32u;
                do { memcpy(out_p + k, src_p + k, 32u); k += 32u; } while (k < mlen);
            }
        } else if (dist >= 16u) {
            memcpy(out_p, src_p, 16u);
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do { memcpy(out_p + k, src_p + k, 16u); k += 16u; } while (k < mlen);
            }
        } else if (dist >= 8u) {
            memcpy(out_p, src_p, 8u);
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do { memcpy(out_p + k, src_p + k, 8u); k += 8u; } while (k < mlen);
            }
        } else if (dist == 3u) {
            uint8_t v0 = src_p[0], v1 = src_p[1], v2 = src_p[2];
            uint64_t p0 = (uint64_t)v0 | ((uint64_t)v1 << 8) | ((uint64_t)v2 << 16) | ((uint64_t)v0 << 24)
                        | ((uint64_t)v1 << 32) | ((uint64_t)v2 << 40) | ((uint64_t)v0 << 48) | ((uint64_t)v1 << 56);
            uint64_t p1 = (uint64_t)v2 | ((uint64_t)v0 << 8) | ((uint64_t)v1 << 16) | ((uint64_t)v2 << 24)
                        | ((uint64_t)v0 << 32) | ((uint64_t)v1 << 40) | ((uint64_t)v2 << 48) | ((uint64_t)v0 << 56);
            uint64_t p2 = (uint64_t)v1 | ((uint64_t)v2 << 8) | ((uint64_t)v0 << 16) | ((uint64_t)v1 << 24)
                        | ((uint64_t)v2 << 32) | ((uint64_t)v0 << 40) | ((uint64_t)v1 << 48) | ((uint64_t)v2 << 56);
            uint32_t k = 0;
            do {
                memcpy(out_p + k + 0u,  &p0, 8u);
                memcpy(out_p + k + 8u,  &p1, 8u);
                memcpy(out_p + k + 16u, &p2, 8u);
                k += 24u;
            } while (k < mlen);
        } else if (dist == 1u) {
            memset(out_p, src_p[0], mlen);
        } else {
            for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
        }
        out_p += mlen;
    }
    *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
    return 0;
}

static PF_NOINLINE int pf_spec_fast_block(const pf_huff_pair * restrict hp,
                                          const uint8_t **in_pp,
                                          const uint8_t *in_safe_end,
                                          uint16_t **out_pp,
                                          uint16_t *out_safe_end,
                                          uint64_t *bbp,
                                          int *cntp) {
    const uint32_t * restrict ltab = hp->ltab;
    const uint32_t * restrict dtab = hp->dtab;
    const uint8_t *in_p = *in_pp;
    uint16_t *out_p = *out_pp;
    uint64_t bb = *bbp;
    unsigned cnt = (unsigned)*cntp;
    if (in_p > in_safe_end || out_p >= out_safe_end) return 0;

    uint32_t e = ltab[bb & PF_LIT_MASK];
    while (in_p <= in_safe_end && out_p < out_safe_end) {
        if ((int32_t)e < 0) {
            unsigned len = (uint8_t)e;
            bb >>= len;
            cnt -= len;
            *out_p++ = (uint8_t)(e >> 8);
            e = ltab[bb & PF_LIT_MASK];
            if ((int32_t)e < 0) {
                len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                *out_p++ = (uint8_t)(e >> 8);
                e = ltab[bb & PF_LIT_MASK];
                if ((int32_t)e < 0) {
                    len = (uint8_t)e;
                    bb >>= len;
                    cnt -= len;
                    *out_p++ = (uint8_t)(e >> 8);
                    e = ltab[bb & PF_LIT_MASK];
                    if ((int32_t)e < 0) {
                        len = (uint8_t)e;
                        bb >>= len;
                        cnt -= len;
                        *out_p++ = (uint8_t)(e >> 8);
                        e = ltab[bb & PF_LIT_MASK];
                        if ((int32_t)e < 0) {
                            len = (uint8_t)e;
                            bb >>= len;
                            cnt -= len;
                            *out_p++ = (uint8_t)(e >> 8);
                            bb |= pf_load_le64(in_p) << cnt;
                            in_p += (63u - cnt) >> 3;
                            cnt |= 56u;
                            e = ltab[bb & PF_LIT_MASK];
                            continue;
                        }
                    }
                }
            }
            bb |= pf_load_le64(in_p) << cnt;
            in_p += (63u - cnt) >> 3;
            cnt |= 56u;
        }
        if (PF_UNLIKELY(e & PF_ENTRY_EXCEPT)) {
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
            uint32_t sb = (uint8_t)e;
            uint32_t soff = (e >> 16) & 0x1FFFu;
            e = ltab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
            if ((int32_t)e < 0) {
                unsigned len = (uint8_t)e;
                bb >>= len;
                cnt -= len;
                *out_p++ = (uint8_t)(e >> 8);
                bb |= pf_load_le64(in_p) << cnt;
                in_p += (63u - cnt) >> 3;
                cnt |= 56u;
                e = ltab[bb & PF_LIT_MASK];
                continue;
            }
            if (PF_UNLIKELY(e & 0x20000000u)) {
                unsigned len = (uint8_t)e;
                if (PF_UNLIKELY(len == 0)) return -1;
                bb >>= len;
                cnt -= len;
                *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
                return 1;
            }
        }
        uint32_t ltot = (uint8_t)e;
        uint32_t llen = (uint8_t)(e >> 8);
        uint32_t mlen = e >> 16;
        uint64_t bb_d = bb >> (e & 63u);
        uint32_t de = dtab[bb_d & PF_DIST_MASK];
        uint32_t lex = ltot - llen;
#ifdef __BMI2__
        mlen += (uint32_t)_bzhi_u64(bb >> llen, lex);
#else
        mlen += (uint32_t)(bb >> llen) & ((1u << (lex & 15u)) - 1u);
#endif
        cnt -= ltot;
#if defined(__GNUC__) || defined(__clang__)
        __asm__("" : "+r"(cnt));
#endif

        if (PF_UNLIKELY((int32_t)de < 0)) {
            if (PF_UNLIKELY(de & 0x40000000u)) return -1;
            uint32_t sb = (uint8_t)de;
            uint32_t soff = (de >> 16) & 0x3FFFu;
            de = dtab[soff + ((bb_d >> PF_DIST_BITS) & ((1u << sb) - 1u))];
            if (PF_UNLIKELY((int32_t)de < 0)) return -1;
        }
        uint32_t dtot = (uint8_t)de;
        uint32_t dlen = (uint8_t)(de >> 8);
        uint32_t dbase = de >> 16;
        bb = bb_d >> (de & 63u);
        cnt -= dtot;

        /* Software-pipeline next refill + ltab lookup BEFORE match copy */
        bb |= pf_load_le64(in_p) << cnt;
        in_p += (63u - cnt) >> 3;
        cnt |= 56u;
        e = ltab[bb & PF_LIT_MASK];

        uint32_t dex = dtot - dlen;
#ifdef __BMI2__
        uint32_t dist = dbase + (uint32_t)_bzhi_u64(bb_d >> dlen, dex);
#else
        uint32_t dist = dbase + ((uint32_t)(bb_d >> dlen) & ((1u << (dex & 15u)) - 1u));
#endif

        const uint16_t *src_p = out_p - dist;
#if defined(__AVX2__)
        if (PF_LIKELY(dist >= 16u)) {
            _mm256_storeu_si256((__m256i *)out_p, _mm256_loadu_si256((const __m256i *)src_p));
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do {
                    _mm256_storeu_si256((__m256i *)(out_p + k), _mm256_loadu_si256((const __m256i *)(src_p + k)));
                    k += 16u;
                } while (k < mlen);
            }
        } else if (dist >= 8u) {
            _mm_storeu_si128((__m128i *)out_p, _mm_loadu_si128((const __m128i *)src_p));
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), _mm_loadu_si128((const __m128i *)(src_p + k)));
                    k += 8u;
                } while (k < mlen);
            }
        } else if (dist == 1u) {
            __m256i v = _mm256_set1_epi16((short)src_p[0]);
            _mm256_storeu_si256((__m256i *)out_p, v);
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do {
                    _mm256_storeu_si256((__m256i *)(out_p + k), v);
                    k += 16u;
                } while (k < mlen);
            }
        } else {
#define PF_PAIR(d,k) (16-2*(d)+2*((k)%(d))), (17-2*(d)+2*((k)%(d)))
#define PF_ROW(d) { PF_PAIR(d,0), PF_PAIR(d,1), PF_PAIR(d,2), PF_PAIR(d,3), \
                    PF_PAIR(d,4), PF_PAIR(d,5), PF_PAIR(d,6), PF_PAIR(d,7) }
            static const uint8_t masks[8][16] = {
                {0}, PF_ROW(1), PF_ROW(2), PF_ROW(3), PF_ROW(4),
                PF_ROW(5), PF_ROW(6), PF_ROW(7)
            };
            static const uint8_t step_tbl[8] = { 0, 8, 8, 6, 8, 5, 6, 7 };
#undef PF_ROW
#undef PF_PAIR
            __m128i mask = _mm_loadu_si128((const __m128i *)masks[dist]);
            __m128i word = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(out_p - 8)), mask);
            uint32_t step = step_tbl[dist];
            uint32_t k = 0;
            do {
                _mm_storeu_si128((__m128i *)(out_p + k), word);
                k += step;
            } while (k < mlen);
        }
#elif defined(__SSE2__)
        if (PF_LIKELY(dist >= 8u)) {
            _mm_storeu_si128((__m128i *)out_p, _mm_loadu_si128((const __m128i *)src_p));
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), _mm_loadu_si128((const __m128i *)(src_p + k)));
                    k += 8u;
                } while (k < mlen);
            }
        } else if (dist == 1u) {
            __m128i v = _mm_set1_epi16((short)src_p[0]);
            _mm_storeu_si128((__m128i *)out_p, v);
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    _mm_storeu_si128((__m128i *)(out_p + k), v);
                    k += 8u;
                } while (k < mlen);
            }
        } else if (dist == 3u) {
            uint16_t v0 = src_p[0], v1 = src_p[1], v2 = src_p[2];
            __m128i w = _mm_setr_epi16((short)v0, (short)v1, (short)v2, (short)v0,
                                       (short)v1, (short)v2, (short)v0, (short)v1);
            uint32_t k = 0;
            do {
                _mm_storeu_si128((__m128i *)(out_p + k), w);
                k += 6u;
            } while (k < mlen);
        } else {
            for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        /* Same speculative semantics on NEON: a small distance repeats the
         * last d 16-bit symbols through a byte-table lookup; larger ones copy
         * through a register so overlapping forward copies stay exact. */
#define PF_PAIR(d,k) (16-2*(d)+2*((k)%(d))), (17-2*(d)+2*((k)%(d)))
#define PF_ROW(d) { PF_PAIR(d,0), PF_PAIR(d,1), PF_PAIR(d,2), PF_PAIR(d,3), \
                    PF_PAIR(d,4), PF_PAIR(d,5), PF_PAIR(d,6), PF_PAIR(d,7) }
        static const uint8_t pfn_masks[8][16] = {
            PF_ROW(1), PF_ROW(2), PF_ROW(3), PF_ROW(4),
            PF_ROW(5), PF_ROW(6), PF_ROW(7), PF_ROW(8)
        };
#undef PF_ROW
#undef PF_PAIR
        if (PF_LIKELY(dist >= 8u)) {
            vst1q_u16(out_p, vld1q_u16(src_p));
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    vst1q_u16(out_p + k, vld1q_u16(src_p + k));
                    k += 8u;
                } while (k < mlen);
            }
        } else if (dist == 1u) {
            uint16x8_t word = vdupq_n_u16(src_p[0]);
            vst1q_u16(out_p, word);
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    vst1q_u16(out_p + k, word);
                    k += 8u;
                } while (k < mlen);
            }
        } else {
            static const uint8_t pfn_step16[8] = {0, 8, 8, 6, 8, 5, 6, 7};
            uint8x16_t pmask = vld1q_u8(pfn_masks[dist - 1u]);
            uint8x16_t hist = vld1q_u8((const uint8_t *)(out_p - 8));
            uint16x8_t word = vreinterpretq_u16_u8(vqtbl1q_u8(hist, pmask));
            uint32_t step = pfn_step16[dist];
            vst1q_u16(out_p, word);
            if (PF_UNLIKELY(mlen > step)) {
                uint32_t k = step;
                do {
                    vst1q_u16(out_p + k, word);
                    k += step;
                } while (k < mlen);
            }
        }
#else
        if (PF_LIKELY(dist >= 16u)) {
            memcpy(out_p, src_p, 32u);
            if (PF_UNLIKELY(mlen > 16u)) {
                uint32_t k = 16u;
                do {
                    memcpy(out_p + k, src_p + k, 32u);
                    k += 16u;
                } while (k < mlen);
            }
        } else if (dist >= 8u) {
            memcpy(out_p, src_p, 16u);
            if (PF_UNLIKELY(mlen > 8u)) {
                uint32_t k = 8u;
                do {
                    memcpy(out_p + k, src_p + k, 16u);
                    k += 8u;
                } while (k < mlen);
            }
        } else if (dist == 3u) {
            uint16_t v0 = src_p[0], v1 = src_p[1], v2 = src_p[2];
            uint16_t pat12[12] = { v0, v1, v2, v0, v1, v2, v0, v1, v2, v0, v1, v2 };
            uint32_t k = 0;
            do {
                memcpy(out_p + k, pat12, 24u);
                k += 12u;
            } while (k < mlen);
        } else if (dist == 1u) {
            uint16_t v0 = src_p[0];
            uint64_t v4 = (uint64_t)v0 | ((uint64_t)v0 << 16)
                        | ((uint64_t)v0 << 32) | ((uint64_t)v0 << 48);
            uint32_t k = 0;
            do {
                memcpy(out_p + k, &v4, 8u);
                memcpy(out_p + k + 4u, &v4, 8u);
                k += 8u;
            } while (k < mlen);
        } else if (dist >= 4u) {
            uint32_t k = 0;
            do { memcpy(out_p + k, src_p + k, 8u); k += 4u; } while (k < mlen);
        } else {
            for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
        }
#endif
        out_p += mlen;
    }
    *in_pp = in_p; *out_pp = out_p; *bbp = bb; *cntp = (int)cnt;
    return 0;
}

static int pf_fast_u8_decode_from(pf_chunk_state *c,
                                  const uint8_t *buf, size_t buf_len,
                                  size_t start_bit, size_t out_start_pos,
                                  const uint8_t *dict, size_t dict_len,
                                  const size_t *stop_bits, int stop_start_idx, int n_stops,
                                  bool is_last_thread, size_t wave_target_bit,
                                  int fd, size_t file_buf_base_off, size_t file_end_off,
                                  pf_wait_stops_fn wait_stops, void *wait_ctx, size_t fast_hint_bit) {
    if (pf_ensure_out_cap(c, out_start_pos + 256u * 1024u) != 0) return -1;
    if (out_start_pos == 0) {
        if (dict && dict_len > 0) {
            size_t dlen = dict_len > PF_WIN_SIZE ? PF_WIN_SIZE : dict_len;
            if (dlen < PF_WIN_SIZE) memset(c->out_raw, 0, PF_WIN_SIZE - dlen);
            memcpy(c->out_buf - dlen, dict + (dict_len - dlen), dlen);
        } else {
            memset(c->out_raw, 0, PF_WIN_SIZE);
        }
    }

    size_t bit_limit = buf_len * 8u;
    size_t pos = start_bit;
    size_t out_pos = out_start_pos;
    int stop_idx = stop_start_idx;
    size_t deferred_stops[PF_MAX_CHUNKS] = {0};
    bool stops_ready = (wait_stops == NULL);

    for (;;) {
        if (pos + 3u > bit_limit) {
            /* Stream extends past wave buffer: fall back cleanly to zlib with fd streaming */
            memcpy(c->dict_tmp, c->out_buf + out_pos - PF_WIN_SIZE, PF_WIN_SIZE);
            if (!stops_ready) {
                wait_stops(wait_ctx, deferred_stops, &stop_idx, &is_last_thread);
                stop_bits = deferred_stops;
            }
            return pf_zng_decode_from(c, buf, buf_len, pos, out_pos,
                                      c->dict_tmp, PF_WIN_SIZE,
                                      stop_bits, stop_idx, n_stops,
                                      is_last_thread, wave_target_bit,
                                      fd, file_buf_base_off, file_end_off,
                                      NULL, NULL, 0);
        }
        uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
        if (hdr == UINT32_MAX) return -1;
        unsigned bfinal = hdr & 1u;
        unsigned btype  = (hdr >> 1) & 3u;
        if (btype == 3u) return -1;

        if (btype == 0u) {
            size_t byte_p = (pos + 7u) >> 3;
            if (byte_p + 4u > buf_len) goto fallback_zng;
            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
            if (slen != (uint16_t)(~snlen)) return -1;
            byte_p += 4u;
            if (byte_p + (size_t)slen > buf_len) goto fallback_zng;
            if (pf_ensure_out_cap(c, out_pos + (size_t)slen + 280u) != 0) return -1;
            memcpy(c->out_buf + out_pos, buf + byte_p, slen);
            out_pos += slen;
            pos = (byte_p + (size_t)slen) * 8u;
        } else {
            const pf_huff_pair *hp = &pf_fixed_huff;
            if (btype == 2u) {
                if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &c->huff) != 0) {
                    return -1;
                }
                hp = &c->huff;
            }
            if (pf_ensure_out_cap(c, out_pos + 65536u) != 0) return -1;

            const uint32_t * restrict ltab = hp->ltab;
            const uint32_t * restrict dtab = hp->dtab;
            const uint8_t *in_p = buf + (pos >> 3);
            const uint8_t *in_end = buf + buf_len;
            const uint8_t *in_safe_end = (buf_len >= 16u) ? (in_end - 16u) : buf;
            unsigned bit_rem = (unsigned)(pos & 7u);
            uint64_t bb = 0;
            int cnt = 0;
            if (in_p + 8 <= in_end) {
                if (bit_rem == 0u) {
                    bb = pf_load_le64(in_p);
                    in_p += 7;
                    cnt = 56;
                } else {
                    bb = pf_load_le64(in_p) >> bit_rem;
                    in_p += 8;
                    cnt = 64 - (int)bit_rem;
                }
            } else {
                size_t rem = (in_p < in_end) ? (size_t)(in_end - in_p) : 0;
                uint64_t w = 0;
                for (size_t i = 0; i < rem; i++) w |= (uint64_t)in_p[i] << (i * 8u);
                bb = w >> bit_rem;
                in_p += rem;
                cnt = (int)(rem * 8u) - (int)bit_rem;
                if (cnt < 0) cnt = 0;
            }

            uint8_t *out_base = c->out_buf;
            uint8_t *out_p = out_base + out_pos;
            uint8_t *out_safe_end = out_base + ((c->out_cap >= 320u) ? (c->out_cap - 320u) : 0u);
            for (;;) {
                int frc = pf_u8_fast_block(hp, &in_p, in_safe_end, &out_p, out_safe_end, &bb, &cnt);
                if (PF_UNLIKELY(frc < 0)) return -1;
                out_pos = (size_t)(out_p - out_base);
                if (frc > 0) goto u8_block_done;
                if (in_p > in_safe_end) break;
                if (pf_ensure_out_cap(c, out_pos + 65536u) != 0) return -1;
                out_base = c->out_buf;
                out_p = out_base + out_pos;
                out_safe_end = out_base + (c->out_cap - 320u);
            }
            if (cnt < 64) bb &= (1ULL << cnt) - 1ULL;

            /* Slow tail near end of wave buffer */
            for (;;) {
                if (PF_UNLIKELY(out_pos + 280u > c->out_cap)) {
                    if (pf_ensure_out_cap(c, out_pos + 65536u) != 0) return -1;
                }
                if (cnt < 56) {
                    if (in_p + 8 <= in_end) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    } else {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                }
                uint32_t te = pf_lookup_lit(ltab, bb);
                if (te == 0) return -1;
                if (te & PF_ENTRY_LIT) {
                    int tlen = (int)(uint8_t)te;
                    if (cnt < tlen) goto fallback_zng;
                    bb >>= tlen;
                    cnt -= tlen;
                    c->out_buf[out_pos++] = (uint8_t)(te >> 8);
                } else if (te & PF_ENTRY_EOB) {
                    int tlen = (int)(uint8_t)te;
                    if (cnt < tlen) goto fallback_zng;
                    bb >>= tlen;
                    cnt -= tlen;
                    break;
                } else {
                    uint32_t ltot = (uint8_t)te;
                    uint32_t llen = (uint8_t)(te >> 8);
                    uint32_t lex = ltot - llen;
                    uint32_t lbase = te >> 16;
                    if (cnt < (int)ltot) goto fallback_zng;
                    uint32_t mlen = lbase + (uint32_t)((bb >> llen) & ((1ULL << lex) - 1ULL));
                    bb >>= ltot;
                    cnt -= (int)ltot;
                    if (hp->dist_nz == 0) return -1;
                    if (cnt < 28) {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                    uint32_t de = pf_lookup_dist(dtab, bb);
                    if (de == 0) return -1;
                    uint32_t dtot = (uint8_t)de;
                    uint32_t dlen = (uint8_t)(de >> 8);
                    uint32_t dex = dtot - dlen;
                    uint32_t dbase = de >> 16;
                    if (cnt < (int)dtot) goto fallback_zng;
                    uint32_t dist = dbase + (uint32_t)((bb >> dlen) & ((1ULL << dex) - 1ULL));
                    bb >>= dtot;
                    cnt -= (int)dtot;
                    uint8_t *dst_p = c->out_buf + out_pos;
                    const uint8_t *src_p = dst_p - dist;
                    for (uint32_t k = 0; k < mlen; k++) dst_p[k] = src_p[k];
                    out_pos += mlen;
                }
            }
u8_block_done:
            pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
        }

        if (bfinal) {
            c->hit_stream_end = true;
            c->end_bit = pos;
            c->used_zng = true;
            c->out_len = out_pos;
            return 0;
        }

        if (!stops_ready) {
            if (fast_hint_bit > 0 && pos < fast_hint_bit) {
                continue;
            }
            wait_stops(wait_ctx, deferred_stops, &stop_idx, &is_last_thread);
            stop_bits = deferred_stops;
            stops_ready = true;
        }

        if (!is_last_thread) {
            while (stop_idx < n_stops &&
                   (stop_bits[stop_idx] == 0 || pos > stop_bits[stop_idx])) {
                stop_idx++;
            }
            if ((stop_idx < n_stops && pos == stop_bits[stop_idx]) ||
                (stop_idx >= n_stops && pos >= wave_target_bit)) {
                c->end_bit = pos;
                c->used_zng = true;
                c->out_len = out_pos;
                return 0;
            }
        } else {
            if (pos >= wave_target_bit) {
                c->end_bit = pos;
                c->used_zng = true;
                c->out_len = out_pos;
                return 0;
            }
        }
    }

fallback_zng:
    if (!stops_ready) {
        wait_stops(wait_ctx, deferred_stops, &stop_idx, &is_last_thread);
        stop_bits = deferred_stops;
    }
    return pf_zng_decode_from(c, buf, buf_len, start_bit, out_start_pos,
                              dict, dict_len,
                              stop_bits, stop_start_idx, n_stops,
                              is_last_thread, wave_target_bit,
                              fd, file_buf_base_off, file_end_off,
                              NULL, NULL, 0);
}

/* ==================== Blazing-Fast Speculative Inflate ==================== */

typedef struct pf_u8_handoff {
    size_t pos;
    size_t out_pos;
    int    stop_idx;
    bool   is_last;
} pf_u8_handoff;

static int pf_spec_and_zng_decode(pf_chunk_state *c,
                                  const uint8_t *buf, size_t buf_len,
                                  size_t start_bit,
                                  const size_t *stop_bits, int n_stops,
                                  bool is_last_thread, size_t wave_target_bit,
                                  int fd, size_t file_buf_base_off, size_t file_end_off,
                                  pf_u8_handoff *handoff) {
    size_t bit_limit = buf_len * 8u;
    size_t pos = start_bit;
    size_t out_pos = 0;
    size_t next_marker_check = PF_WIN_SIZE;
    int stop_idx = c->thread_idx + 1;

    for (;;) {
        if (pos + 3u > bit_limit) return -1;
        uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
        if (hdr == UINT32_MAX) return -1;
        unsigned bfinal = hdr & 1u;
        unsigned btype  = (hdr >> 1) & 3u;
        if (btype == 3u) return -1;

        if (btype == 0u) {
            size_t byte_p = (pos + 7u) >> 3;
            if (byte_p + 4u > buf_len) return -1;
            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
            if (slen != (uint16_t)(~snlen)) return -1;
            byte_p += 4u;
            if (byte_p + (size_t)slen > buf_len) return -1;
            if (pf_ensure_spec_cap(c, out_pos + (size_t)slen) != 0) return -1;
            uint16_t *dst_p = c->spec_buf + out_pos;
            const uint8_t *src_p = buf + byte_p;
            for (uint32_t i = 0; i < slen; i++) dst_p[i] = src_p[i];
            out_pos += slen;
            pos = (byte_p + (size_t)slen) * 8u;
        } else {
            const pf_huff_pair *hp = &pf_fixed_huff;
            if (btype == 2u) {
                if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &c->huff) != 0) {
                    return -1;
                }
                hp = &c->huff;
            }

            if (pf_ensure_spec_cap(c, out_pos + 65536u) != 0) return -1;

            const uint32_t * restrict ltab = hp->ltab;
            const uint32_t * restrict dtab = hp->dtab;
            const uint8_t *in_p = buf + (pos >> 3);
            const uint8_t *in_end = buf + buf_len;
            const uint8_t *in_safe_end = (buf_len >= 16u) ? (in_end - 16u) : buf;
            unsigned bit_rem = (unsigned)(pos & 7u);
            uint64_t bb = 0;
            int cnt = 0;
            if (in_p + 8 <= in_end) {
                if (bit_rem == 0u) {
                    bb = pf_load_le64(in_p);
                    in_p += 7;
                    cnt = 56;
                } else {
                    bb = pf_load_le64(in_p) >> bit_rem;
                    in_p += 8;
                    cnt = 64 - (int)bit_rem;
                }
            } else {
                size_t rem = (in_p < in_end) ? (size_t)(in_end - in_p) : 0;
                uint64_t w = 0;
                for (size_t i = 0; i < rem; i++) w |= (uint64_t)in_p[i] << (i * 8u);
                bb = w >> bit_rem;
                in_p += rem;
                cnt = (int)(rem * 8u) - (int)bit_rem;
                if (cnt < 0) cnt = 0;
            }

            {
                uint16_t *spec = c->spec_buf;
                uint16_t *out_p = spec + out_pos;
                uint16_t *out_safe_end = spec + ((c->spec_cap >= 320u) ? (c->spec_cap - 320u) : 0u);
                for (;;) {
                    int frc = pf_spec_fast_block(hp, &in_p, in_safe_end, &out_p, out_safe_end, &bb, &cnt);
                    if (PF_UNLIKELY(frc < 0)) return -1;
                    out_pos = (size_t)(out_p - spec);
                    if (frc > 0) goto block_done;
                    if (in_p > in_safe_end) break;
                    if (pf_ensure_spec_cap(c, out_pos + 65536u) != 0) return -1;
                    spec = c->spec_buf;
                    out_p = spec + out_pos;
                    out_safe_end = spec + (c->spec_cap - 320u);
                }
                if (cnt < 64) bb &= (1ULL << cnt) - 1ULL;
            }

            for (;;) {
                if (PF_UNLIKELY(out_pos + 280u > c->spec_cap)) {
                    if (pf_ensure_spec_cap(c, out_pos + 65536u) != 0) return -1;
                }
                if (cnt < 56) {
                    if (in_p + 8 <= in_end) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    } else {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                }
                uint32_t e = pf_lookup_lit(ltab, bb);
                if (PF_UNLIKELY(e == 0)) return -1;
                if (e & PF_ENTRY_LIT) {
                    int len = (int)(uint8_t)e;
                    if (PF_UNLIKELY(cnt < len)) return -1;
                    bb >>= len;
                    cnt -= len;
                    c->spec_buf[out_pos++] = (uint8_t)(e >> 8);
                } else if (e & PF_ENTRY_EOB) {
                    int len = (int)(uint8_t)e;
                    if (PF_UNLIKELY(cnt < len)) return -1;
                    bb >>= len;
                    cnt -= len;
                    break;
                } else {
                    uint32_t ltot = (uint8_t)e;
                    uint32_t llen = (uint8_t)(e >> 8);
                    uint32_t lex = ltot - llen;
                    uint32_t lbase = e >> 16;
                    if (PF_UNLIKELY(cnt < (int)ltot)) return -1;
                    uint32_t ex = (uint32_t)((bb >> llen) & ((1ULL << lex) - 1ULL));
                    bb >>= ltot;
                    cnt -= (int)ltot;
                    uint32_t mlen = lbase + ex;

                    if (PF_UNLIKELY(hp->dist_nz == 0)) return -1;
                    if (cnt < 28) {
                        if (in_p + 8 <= in_end) {
                            bb |= pf_load_le64(in_p) << cnt;
                            in_p += (63 - cnt) >> 3;
                            cnt |= 56;
                        } else {
                            while (cnt <= 56 && in_p < in_end) {
                                bb |= (uint64_t)(*in_p++) << cnt;
                                cnt += 8;
                            }
                        }
                    }
                    uint32_t de = pf_lookup_dist(dtab, bb);
                    if (PF_UNLIKELY(de == 0)) return -1;
                    uint32_t dtot = (uint8_t)de;
                    uint32_t dlen = (uint8_t)(de >> 8);
                    uint32_t dex = dtot - dlen;
                    uint32_t dbase = de >> 16;
                    if (PF_UNLIKELY(cnt < (int)dtot)) return -1;
                    uint32_t dist = dbase + (uint32_t)((bb >> dlen) & ((1ULL << dex) - 1ULL));
                    bb >>= dtot;
                    cnt -= (int)dtot;

                    int64_t sidx = (int64_t)out_pos - (int64_t)dist;
                    if (PF_UNLIKELY(sidx < -(int64_t)PF_WIN_SIZE)) return -1;

                    uint16_t *dst_p = c->spec_buf + out_pos;
                    const uint16_t *src_p = c->spec_buf + sidx;
                    if (dist >= mlen) {
                        memcpy(dst_p, src_p, (size_t)mlen * sizeof(uint16_t));
                    } else {
                        for (uint32_t k = 0; k < mlen; k++) dst_p[k] = src_p[k];
                    }
                    out_pos += mlen;
                }
            }
block_done:
            pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
        }

        if (bfinal) {
            c->hit_stream_end = true;
            c->end_bit = pos;
            c->used_zng = false;
            c->spec_prefix_len = out_pos;
            c->out_len = out_pos;
            return 0;
        }

        if (!is_last_thread) {
            while (stop_idx < n_stops &&
                   (stop_bits[stop_idx] == 0 || pos > stop_bits[stop_idx])) {
                stop_idx++;
            }
            if ((stop_idx < n_stops && pos == stop_bits[stop_idx]) ||
                (stop_idx >= n_stops && pos >= wave_target_bit)) {
                c->end_bit = pos;
                c->used_zng = false;
                c->spec_prefix_len = out_pos;
                c->out_len = out_pos;
                return 0;
            }
        } else {
            if (pos >= wave_target_bit) {
                c->end_bit = pos;
                c->used_zng = false;
                c->spec_prefix_len = out_pos;
                c->out_len = out_pos;
                return 0;
            }
        }

        if (out_pos >= next_marker_check) {
            const uint16_t *win_p = c->spec_buf + (out_pos - PF_WIN_SIZE);
            bool has_marker = false;
#if defined(__AVX2__)
            {
                __m256i acc = _mm256_setzero_si256();
                const __m256i hi = _mm256_set1_epi16((short)0x8000);
                for (size_t i = 0; i < PF_WIN_SIZE; i += 64u) {
                    __m256i a0 = _mm256_loadu_si256((const __m256i *)(win_p + i));
                    __m256i a1 = _mm256_loadu_si256((const __m256i *)(win_p + i + 16u));
                    __m256i a2 = _mm256_loadu_si256((const __m256i *)(win_p + i + 32u));
                    __m256i a3 = _mm256_loadu_si256((const __m256i *)(win_p + i + 48u));
                    acc = _mm256_or_si256(acc, _mm256_or_si256(_mm256_or_si256(a0, a1), _mm256_or_si256(a2, a3)));
                }
                has_marker = !_mm256_testz_si256(acc, hi);
            }
#elif defined(__ARM_NEON) || defined(__aarch64__)
            {
                uint16x8_t acc = vdupq_n_u16(0u);
                for (size_t i = 0; i < PF_WIN_SIZE; i += 32u) {
                    uint16x8_t a0 = vld1q_u16(win_p + i);
                    uint16x8_t a1 = vld1q_u16(win_p + i + 8u);
                    uint16x8_t a2 = vld1q_u16(win_p + i + 16u);
                    uint16x8_t a3 = vld1q_u16(win_p + i + 24u);
                    acc = vorrq_u16(acc, vorrq_u16(vorrq_u16(a0, a1), vorrq_u16(a2, a3)));
                }
                has_marker = (vmaxvq_u16(vandq_u16(acc, vdupq_n_u16(0x8000u))) != 0u);
            }
#else
            {
                uint16_t acc = 0;
                for (size_t i = 0; i < PF_WIN_SIZE; i++) acc |= win_p[i];
                has_marker = (acc & PF_MARKER_BIT) != 0;
            }
#endif
            if (!has_marker) {
                for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                    c->dict_tmp[i] = (uint8_t)win_p[i];
                }
                size_t prefix_len = out_pos - PF_WIN_SIZE;
                while (prefix_len > 0 && !(c->spec_buf[prefix_len - 1u] & PF_MARKER_BIT)) {
                    prefix_len--;
                }
                c->spec_prefix_len = prefix_len;
                if (pf_ensure_out_cap(c, out_pos + 128u * 1024u) != 0) return -1;
                for (size_t i = prefix_len; i < out_pos; i++) {
                    c->out_buf[i] = (uint8_t)c->spec_buf[i];
                }
                if (prefix_len == 0 && c->spec_cap > 256u * 1024u) {
                    free(c->spec_raw);
                    c->spec_raw = NULL;
                    c->spec_buf = NULL;
                    c->spec_cap = 0;
                }
                if (handoff) {
                    handoff->pos = pos;
                    handoff->out_pos = out_pos;
                    handoff->stop_idx = stop_idx;
                    handoff->is_last = is_last_thread;
                    return 2;
                }
                return pf_fast_u8_decode_from(c, buf, buf_len, pos, out_pos,
                                              c->dict_tmp, PF_WIN_SIZE,
                                              stop_bits, stop_idx, n_stops,
                                              is_last_thread, wave_target_bit,
                                              fd, file_buf_base_off, file_end_off,
                                              NULL, NULL, 0);
            } else {
                next_marker_check = out_pos + PF_WIN_SIZE;
            }
        }
    }
}

/* ==================== Async Double-Buffered Pread Reader ==================== */

typedef struct pf_async_reader {
    int             fd;
    size_t          file_off;
    size_t          src_len;
    size_t          buf_cap;
    uint8_t        *bufs[2];
    size_t          req_off;
    size_t          ready_off;
    size_t          ready_len;
    int             active_idx;
    bool            has_req;
    bool            has_ready;
    bool            stop;
    int             err;
    pthread_t       tid;
    pthread_mutex_t mu;
    pthread_cond_t  cond_req;
    pthread_cond_t  cond_done;
} pf_async_reader;

static void *pf_reader_thread(void *arg) {
    pf_async_reader *r = (pf_async_reader *)arg;
    for (;;) {
        pthread_mutex_lock(&r->mu);
        while (!r->has_req && !r->stop) {
            pthread_cond_wait(&r->cond_req, &r->mu);
        }
        if (r->stop) {
            pthread_mutex_unlock(&r->mu);
            break;
        }
        size_t roff = r->req_off;
        int slot = r->active_idx;
        r->has_req = false;
        pthread_mutex_unlock(&r->mu);

        size_t rem = (roff < r->src_len) ? (r->src_len - roff) : 0;
        size_t want = rem < r->buf_cap ? rem : r->buf_cap;
        ssize_t got = (want > 0) ? pf_pread_exact(r->fd, r->bufs[slot], want, r->file_off + roff) : 0;

        pthread_mutex_lock(&r->mu);
        if (got < 0) {
            r->err = -1;
            r->ready_len = 0;
        } else {
            r->ready_off = roff;
            r->ready_len = (size_t)got;
        }
        r->has_ready = true;
        pthread_cond_signal(&r->cond_done);
        pthread_mutex_unlock(&r->mu);
    }
    return NULL;
}

static void pf_reader_request(pf_async_reader *r, size_t off, int slot) {
    pthread_mutex_lock(&r->mu);
    r->req_off = off;
    r->active_idx = slot;
    r->has_req = true;
    r->has_ready = false;
    pthread_cond_signal(&r->cond_req);
    pthread_mutex_unlock(&r->mu);
}

static ssize_t pf_reader_wait(pf_async_reader *r, size_t *off_out) {
    pthread_mutex_lock(&r->mu);
    while (!r->has_ready) {
        pthread_cond_wait(&r->cond_done, &r->mu);
    }
    int err = r->err;
    *off_out = r->ready_off;
    size_t rlen = r->ready_len;
    pthread_mutex_unlock(&r->mu);
    return err ? -1 : (ssize_t)rlen;
}

/* ==================== Thread Pool & Wave Coordinator ==================== */

typedef enum pf_phase {
    PF_PHASE_IDLE = 0,
    PF_PHASE_DECODE,
    PF_PHASE_CONSUME,
    PF_PHASE_EXIT
} pf_phase;

typedef struct pf_pool {
    int            num_threads;
    int            t_act;
    int            k_act;
    bool           work_steal;
    bool           pass_chunk_idx;
    size_t         stream_slice_align;
    size_t         stream_slice_cap;
    pthread_t      tids[PF_MAX_THREADS];
    uint8_t       *worker_rmap[PF_MAX_THREADS];
    uint8_t       *worker_slice[PF_MAX_THREADS];
    pf_chunk_state storage[PF_MAX_CHUNKS];
    pf_chunk_state *chunks, *consume;
    int consume_count;

    const uint8_t *wave_buf;
    size_t         wave_buf_len;
    size_t         wave_target_bit;
    size_t         stop_bits[PF_MAX_CHUNKS];
    uint8_t        prev_win[PF_WIN_SIZE];
    size_t         prev_win_len;
    int            fd;
    size_t         file_buf_base_off;
    size_t         file_end_off;
    bp_par_flate_chunk_fn on_chunk;
    void          *user_ctx;
    int            consume_err;

    _Atomic int    next_find;
    _Atomic int    next_dec;
    _Atomic int    next_cons;

    pthread_mutex_t mu;
    pthread_cond_t  cond_work;
    pthread_cond_t  cond_main;
    pthread_cond_t  cond_bar;
    pf_phase        phase;
    uint64_t        job_seq;
    int             bar_arrived;
    uint64_t        bar_gen;
    uint64_t        wave_bar_target;
    int             done_count;
} pf_pool;

static void pf_workers_barrier_wait(pf_pool *pool) {
    pthread_mutex_lock(&pool->mu);
    uint64_t g = pool->bar_gen;
    pool->bar_arrived++;
    if (pool->bar_arrived == pool->t_act - 1) {
        for (int i = 0; i < pool->k_act; i++) {
            pool->stop_bits[i] = (i == 0) ? pool->chunks[0].cand_bit
                                          : (pool->chunks[i].cand_found ? pool->chunks[i].cand_bit : 0u);
        }
        pool->bar_arrived = 0;
        pool->bar_gen++;
        pthread_cond_broadcast(&pool->cond_bar);
    } else {
        while (pool->bar_gen == g) {
            pthread_cond_wait(&pool->cond_bar, &pool->mu);
        }
    }
    pthread_mutex_unlock(&pool->mu);
}

static void pf_t0_wait_stops(void *ctx, size_t *stops_out, int *stop_idx_out, bool *is_last_out) {
    pf_pool *pool = (pf_pool *)ctx;
    pthread_mutex_lock(&pool->mu);
    while (pool->bar_gen < pool->wave_bar_target) {
        pthread_cond_wait(&pool->cond_bar, &pool->mu);
    }
    for (int i = 0; i < pool->k_act; i++) stops_out[i] = pool->stop_bits[i];
    pthread_mutex_unlock(&pool->mu);

    int first_stop_idx = 1;
    while (first_stop_idx < pool->k_act && stops_out[first_stop_idx] == 0) {
        first_stop_idx++;
    }
    *stop_idx_out = first_stop_idx;
    *is_last_out = (first_stop_idx >= pool->k_act);
}

static void pf_find_one_chunk(pf_pool *pool, int k) {
    pf_chunk_state *c = &pool->chunks[k];
    c->absorbed = false;
    c->hit_stream_end = false;
    c->used_zng = false;
    c->err = 0;
    c->end_bit = 0;
    c->spec_prefix_len = 0;
    c->out_len = 0;
    size_t b_start = c->target_bit;
    size_t b_end = b_start + PF_SEARCH_BITS;
    size_t max_b = (k + 1 < pool->k_act) ? pool->chunks[k + 1].target_bit : pool->wave_target_bit;
    if (b_end > max_b) b_end = max_b;
    c->cand_found = pf_find_deflate_block(pool->wave_buf, pool->wave_buf_len,
                                          b_start, b_end, &c->cand_bit,
                                          &c->huff);
}

static void pf_decode_one_spec_chunk(pf_pool *pool, int k, const size_t *local_stops) {
    pf_chunk_state *c = &pool->chunks[k];
    if (!c->cand_found) return;
    int first_stop_idx = k + 1;
    while (first_stop_idx < pool->k_act && local_stops[first_stop_idx] == 0) {
        first_stop_idx++;
    }
    bool is_last_active = (first_stop_idx >= pool->k_act);
    c->err = pf_spec_and_zng_decode(c, pool->wave_buf, pool->wave_buf_len,
                                    c->cand_bit,
                                    local_stops, pool->k_act,
                                    (k == pool->k_act - 1) || is_last_active,
                                    pool->wave_target_bit,
                                    pool->fd, pool->file_buf_base_off, pool->file_end_off,
                                    NULL);
}

typedef struct pf_u8_lane {
    pf_chunk_state     *c;
    const pf_huff_pair *hp;
    size_t              pos;
    size_t              out_pos;
    size_t              blk_pos;
    size_t              blk_out;
    const uint8_t      *in_p;
    uint8_t            *out_p;
    uint8_t            *out_safe;
    uint64_t            bb;
    int                 cnt;
    int                 stop_idx;
    unsigned            bfinal;
    bool                is_last;
    bool                in_block;
    bool                active;
} pf_u8_lane;

static void pf_lane_finish_single(pf_pool *pool, const size_t *local_stops, pf_u8_lane *L) {
    if (!L->active) return;
    size_t start_bit = L->in_block ? L->blk_pos : L->pos;
    size_t start_out = L->in_block ? L->blk_out : L->out_pos;
    L->c->err = pf_fast_u8_decode_from(L->c, pool->wave_buf, pool->wave_buf_len,
                                       start_bit, start_out,
                                       L->c->dict_tmp, PF_WIN_SIZE,
                                       local_stops, L->stop_idx, pool->k_act,
                                       L->is_last, pool->wave_target_bit,
                                       pool->fd, pool->file_buf_base_off, pool->file_end_off,
                                       NULL, NULL, 0);
    L->active = false;
    L->in_block = false;
}

static bool pf_lane_acquire(pf_pool *pool, const size_t *local_stops, pf_u8_lane *L) {
    L->active = false;
    L->in_block = false;
    for (;;) {
        int k = atomic_fetch_add_explicit(&pool->next_dec, 1, memory_order_relaxed);
        if (k >= pool->k_act) return false;
        pf_chunk_state *c = &pool->chunks[k];
        if (!c->cand_found) continue;
        int first_stop_idx = k + 1;
        while (first_stop_idx < pool->k_act && local_stops[first_stop_idx] == 0) {
            first_stop_idx++;
        }
        bool is_last = (k == pool->k_act - 1) || (first_stop_idx >= pool->k_act);
        pf_u8_handoff ho;
        int rc = pf_spec_and_zng_decode(c, pool->wave_buf, pool->wave_buf_len,
                                        c->cand_bit, local_stops, pool->k_act,
                                        is_last, pool->wave_target_bit,
                                        pool->fd, pool->file_buf_base_off, pool->file_end_off,
                                        &ho);
        if (rc == 2) {
            if (pf_ensure_out_cap(c, ho.out_pos + 256u * 1024u) != 0) {
                c->err = -1;
                continue;
            }
            L->c = c;
            L->pos = ho.pos;
            L->out_pos = ho.out_pos;
            L->stop_idx = ho.stop_idx;
            L->is_last = ho.is_last;
            L->in_block = false;
            L->active = true;
            return true;
        }
        c->err = rc;
    }
}

static bool pf_lane_open_block(pf_pool *pool, const size_t *local_stops, pf_u8_lane *L) {
    const uint8_t *buf = pool->wave_buf;
    size_t buf_len = pool->wave_buf_len;
    size_t bit_limit = buf_len * 8u;
    const uint8_t *in_end = buf + buf_len;
    const uint8_t *in_safe_end = (buf_len >= 16u) ? (in_end - 16u) : buf;

    L->blk_pos = L->pos;
    L->blk_out = L->out_pos;
    if (L->pos + 3u > bit_limit) {
        pf_lane_finish_single(pool, local_stops, L);
        return false;
    }
    size_t pos = L->pos;
    uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
    if (hdr == UINT32_MAX) { L->c->err = -1; L->active = false; return false; }
    unsigned bfinal = hdr & 1u;
    unsigned btype  = (hdr >> 1) & 3u;
    if (btype == 3u) { L->c->err = -1; L->active = false; return false; }
    if (btype == 0u) {
        pf_lane_finish_single(pool, local_stops, L);
        return false;
    }
    const pf_huff_pair *hp = &pf_fixed_huff_lit2;
    if (btype == 2u) {
        if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &L->c->huff) != 0) {
            L->c->err = -1;
            L->active = false;
            return false;
        }
        pf_pack_lit_pairs(L->c->huff.ltab, L->c->huff.lit_min_len);
        hp = &L->c->huff;
    }
    if (pf_ensure_out_cap(L->c, L->out_pos + 65536u) != 0) {
        L->c->err = -1;
        L->active = false;
        return false;
    }
    const uint8_t *in_p = buf + (pos >> 3);
    if (in_p > in_safe_end) {
        pf_lane_finish_single(pool, local_stops, L);
        return false;
    }
    unsigned bit_rem = (unsigned)(pos & 7u);
    uint64_t bb;
    int cnt;
    if (bit_rem == 0u) {
        bb = pf_load_le64(in_p);
        in_p += 7;
        cnt = 56;
    } else {
        bb = pf_load_le64(in_p) >> bit_rem;
        in_p += 8;
        cnt = 64 - (int)bit_rem;
    }
    L->hp = hp;
    L->bfinal = bfinal;
    L->in_p = in_p;
    L->bb = bb;
    L->cnt = cnt;
    L->out_p = L->c->out_buf + L->out_pos;
    L->out_safe = L->c->out_buf + (L->c->out_cap - 320u);
    L->in_block = true;
    return true;
}

static void pf_lane_close_block(pf_pool *pool, const size_t *local_stops, pf_u8_lane *L) {
    pf_chunk_state *c = L->c;
    L->out_pos = (size_t)(L->out_p - c->out_buf);
    L->pos = (size_t)(L->in_p - pool->wave_buf) * 8u - (size_t)L->cnt;
    L->in_block = false;
    if (L->bfinal) {
        c->hit_stream_end = true;
        c->end_bit = L->pos;
        c->used_zng = true;
        c->out_len = L->out_pos;
        c->err = 0;
        L->active = false;
        return;
    }
    if (!L->is_last) {
        while (L->stop_idx < pool->k_act &&
               (local_stops[L->stop_idx] == 0 || L->pos > local_stops[L->stop_idx])) {
            L->stop_idx++;
        }
        if ((L->stop_idx < pool->k_act && L->pos == local_stops[L->stop_idx]) ||
            (L->stop_idx >= pool->k_act && L->pos >= pool->wave_target_bit)) {
            c->end_bit = L->pos;
            c->used_zng = true;
            c->out_len = L->out_pos;
            c->err = 0;
            L->active = false;
        }
    } else if (L->pos >= pool->wave_target_bit) {
        c->end_bit = L->pos;
        c->used_zng = true;
        c->out_len = L->out_pos;
        c->err = 0;
        L->active = false;
    }
}

static void pf_decode_2lane_worksteal(pf_pool *pool, const size_t *local_stops) {
    const uint8_t *buf = pool->wave_buf;
    size_t buf_len = pool->wave_buf_len;
    const uint8_t *in_safe_end = (buf_len >= 16u) ? (buf + buf_len - 16u) : buf;
    pf_u8_lane L[2];
    memset(L, 0, sizeof(L));
    pf_lane_acquire(pool, local_stops, &L[0]);
    pf_lane_acquire(pool, local_stops, &L[1]);

    while (L[0].active && L[1].active) {
        if (!L[0].in_block && !pf_lane_open_block(pool, local_stops, &L[0])) {
            pf_lane_acquire(pool, local_stops, &L[0]);
            continue;
        }
        if (!L[1].in_block && !pf_lane_open_block(pool, local_stops, &L[1])) {
            pf_lane_acquire(pool, local_stops, &L[1]);
            continue;
        }
        int rc = pf_u8_fast_block_2x(
            L[0].hp, &L[0].in_p, in_safe_end, &L[0].out_p, L[0].out_safe, &L[0].bb, &L[0].cnt,
            L[1].hp, &L[1].in_p, in_safe_end, &L[1].out_p, L[1].out_safe, &L[1].bb, &L[1].cnt);
        L[0].out_pos = (size_t)(L[0].out_p - L[0].c->out_buf);
        L[1].out_pos = (size_t)(L[1].out_p - L[1].c->out_buf);
        if (rc == 1) {
            pf_lane_close_block(pool, local_stops, &L[0]);
            if (!L[0].active) pf_lane_acquire(pool, local_stops, &L[0]);
        } else if (rc == 2) {
            pf_lane_close_block(pool, local_stops, &L[1]);
            if (!L[1].active) pf_lane_acquire(pool, local_stops, &L[1]);
        } else if (rc == -1) {
            L[0].c->err = -1; L[0].active = false;
            pf_lane_acquire(pool, local_stops, &L[0]);
        } else if (rc == -2) {
            L[1].c->err = -1; L[1].active = false;
            pf_lane_acquire(pool, local_stops, &L[1]);
        } else {
            /* One or both lanes hit in_safe_end or out_safe */
            for (int i = 0; i < 2; i++) {
                if (L[i].in_p > in_safe_end) {
                    pf_lane_finish_single(pool, local_stops, &L[i]);
                    pf_lane_acquire(pool, local_stops, &L[i]);
                } else if (L[i].out_p >= L[i].out_safe) {
                    if (pf_ensure_out_cap(L[i].c, L[i].out_pos + 65536u) != 0) {
                        L[i].c->err = -1; L[i].active = false;
                        pf_lane_acquire(pool, local_stops, &L[i]);
                    } else {
                        L[i].out_p = L[i].c->out_buf + L[i].out_pos;
                        L[i].out_safe = L[i].c->out_buf + (L[i].c->out_cap - 320u);
                    }
                }
            }
        }
    }
    if (L[0].active) pf_lane_finish_single(pool, local_stops, &L[0]);
    if (L[1].active) pf_lane_finish_single(pool, local_stops, &L[1]);
}

static void pf_run_decode_task(pf_pool *pool, int t) {
    if (t == 0) {
        pf_chunk_state *c = &pool->chunks[0];
        c->absorbed = false;
        c->hit_stream_end = false;
        c->used_zng = false;
        c->err = 0;
        c->end_bit = 0;
        c->spec_prefix_len = 0;
        c->out_len = 0;
        if (pool->k_act == 1) {
            size_t dummy_stops[1] = { c->cand_bit };
            c->err = pf_fast_u8_decode_from(c, pool->wave_buf, pool->wave_buf_len,
                                            c->cand_bit, 0,
                                            pool->prev_win, pool->prev_win_len,
                                            dummy_stops, 1, 1,
                                            true, pool->wave_target_bit,
                                            pool->fd, pool->file_buf_base_off, pool->file_end_off,
                                            NULL, NULL, 0);
            return;
        }
        c->err = pf_fast_u8_decode_from(c, pool->wave_buf, pool->wave_buf_len,
                                        c->cand_bit, 0,
                                        pool->prev_win, pool->prev_win_len,
                                        NULL, 1, pool->k_act,
                                        false, pool->wave_target_bit,
                                        pool->fd, pool->file_buf_base_off, pool->file_end_off,
                                        pf_t0_wait_stops, pool, pool->chunks[1].target_bit);
        if (pool->work_steal && c->err == 0 && !c->hit_stream_end) {
            /* Thread 0 joins work-stealing queue for any remaining chunks! */
            size_t local_stops[PF_MAX_CHUNKS] = {0};
            int dummy_idx = 1;
            bool dummy_last = false;
            pf_t0_wait_stops(pool, local_stops, &dummy_idx, &dummy_last);
            pf_decode_2lane_worksteal(pool, local_stops);
        }
        return;
    }

    if (pool->work_steal) {
        for (;;) {
            int k = atomic_fetch_add_explicit(&pool->next_find, 1, memory_order_relaxed);
            if (k >= pool->k_act) break;
            pf_find_one_chunk(pool, k);
        }
        pf_workers_barrier_wait(pool);
        size_t local_stops[PF_MAX_CHUNKS] = {0};
        for (int i = 0; i < pool->k_act; i++) local_stops[i] = pool->stop_bits[i];
        pf_decode_2lane_worksteal(pool, local_stops);
    } else {
        pf_find_one_chunk(pool, t);
        pf_workers_barrier_wait(pool);
        size_t local_stops[PF_MAX_CHUNKS] = {0};
        for (int i = 0; i < pool->k_act; i++) local_stops[i] = pool->stop_bits[i];
        pf_decode_one_spec_chunk(pool, t, local_stops);
    }
}

static inline uint8_t pf_resolve_elem(uint16_t v, const uint8_t *win, size_t win_len) {
    if (!(v & PF_MARKER_BIT)) return (uint8_t)v;
    size_t widx = (size_t)(v & 0x7FFFu);
    size_t win_valid_start = PF_WIN_SIZE - win_len;
    if (widx < win_valid_start || widx >= PF_WIN_SIZE) return 0;
    return win[widx - win_valid_start];
}

/* Out-of-line scalar block resolver: avoids LLVM aliasing the AVX2/NEON vector
 * loads with scalar loads (which would otherwise emit slow cross-domain vpextrq). */
#if defined(__AVX2__)
/* Out-of-line pack64 fallback for dense marker blocks (>10 of 32 marked) */
#elif defined(__ARM_NEON) || defined(__aarch64__)
static PF_NOINLINE void pf_resolve_block16_pack64(uint8_t *dst, const uint16_t *src, const uint8_t *map) {
    for (size_t q = 0; q < 16u; q += 8u) {
        uint64_t o = (uint64_t)map[src[q + 0u]]
                   | ((uint64_t)map[src[q + 1u]] << 8)
                   | ((uint64_t)map[src[q + 2u]] << 16)
                   | ((uint64_t)map[src[q + 3u]] << 24)
                   | ((uint64_t)map[src[q + 4u]] << 32)
                   | ((uint64_t)map[src[q + 5u]] << 40)
                   | ((uint64_t)map[src[q + 6u]] << 48)
                   | ((uint64_t)map[src[q + 7u]] << 56);
        memcpy(dst + q, &o, 8u);
    }
}
#endif

static inline __attribute__((unused)) int pf_popcnt16(unsigned x) {
#if defined(__POPCNT__) || defined(__AVX2__) || defined(__aarch64__) || defined(__ARM_NEON)
    return __builtin_popcount(x);
#else
    x -= (x >> 1) & 0x5555u;
    x = (x & 0x3333u) + ((x >> 2) & 0x3333u);
    return (int)(((x + (x >> 4)) & 0x0F0Fu) * 0x0101u >> 8);
#endif
}

static void pf_resolve_span_to(uint8_t *dst, const uint16_t *src, size_t n, const uint8_t *map) {
    size_t i = 0;
#if defined(__AVX2__)
    {
        const __m256i hi_mask = _mm256_set1_epi16((short)0x8000);
        for (; i + 32u <= n; i += 32u) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 16u));
            __m256i vor = _mm256_or_si256(v0, v1);
            if (PF_LIKELY(_mm256_testz_si256(vor, hi_mask))) {
                __m256i p = _mm256_packus_epi16(v0, v1);
                p = _mm256_permute4x64_epi64(p, 0xD8);
                _mm256_storeu_si256((__m256i *)(dst + i), p);
            } else {
                uint32_t m0 = (uint32_t)_mm256_movemask_epi8(v0) & 0xAAAAAAAAu;
                uint32_t m1 = (uint32_t)_mm256_movemask_epi8(v1) & 0xAAAAAAAAu;
                if (__builtin_popcount(m0) + __builtin_popcount(m1) <= 10) {
                    __m256i p = _mm256_packus_epi16(v0, v1);
                    p = _mm256_permute4x64_epi64(p, 0xD8);
                    _mm256_storeu_si256((__m256i *)(dst + i), p);
                    const uint16_t *sp = src + i;
                    __asm__("" : "+r"(sp));
                    while (m0) {
                        unsigned idx = (unsigned)__builtin_ctz(m0) >> 1;
                        m0 &= m0 - 1u;
                        dst[i + idx] = map[sp[idx]];
                    }
                    while (m1) {
                        unsigned idx = (unsigned)__builtin_ctz(m1) >> 1;
                        m1 &= m1 - 1u;
                        dst[i + 16u + idx] = map[sp[16u + idx]];
                    }
                } else {
                    const uint16_t *sp = src + i;
                    __asm__("" : "+r"(sp));
                    for (size_t q = 0; q < 32u; q += 8u) {
                        uint64_t o = (uint64_t)map[sp[q + 0u]]
                                   | ((uint64_t)map[sp[q + 1u]] << 8)
                                   | ((uint64_t)map[sp[q + 2u]] << 16)
                                   | ((uint64_t)map[sp[q + 3u]] << 24)
                                   | ((uint64_t)map[sp[q + 4u]] << 32)
                                   | ((uint64_t)map[sp[q + 5u]] << 40)
                                   | ((uint64_t)map[sp[q + 6u]] << 48)
                                   | ((uint64_t)map[sp[q + 7u]] << 56);
                        memcpy(dst + i + q, &o, 8u);
                    }
                }
            }
        }
    }
#elif defined(__SSE2__)
    {
        for (; i + 16u <= n; i += 16u) {
            __m128i v0 = _mm_loadu_si128((const __m128i *)(src + i));
            __m128i v1 = _mm_loadu_si128((const __m128i *)(src + i + 8u));
            __m128i vor = _mm_or_si128(v0, v1);
            if (PF_LIKELY((_mm_movemask_epi8(vor) & 0xAAAA) == 0)) {
                _mm_storeu_si128((__m128i *)(dst + i), _mm_packus_epi16(v0, v1));
            } else {
                uint32_t m0 = (uint32_t)_mm_movemask_epi8(v0) & 0xAAAAu;
                uint32_t m1 = (uint32_t)_mm_movemask_epi8(v1) & 0xAAAAu;
                if (pf_popcnt16(m0 | (m1 >> 1)) <= 5) {
                    _mm_storeu_si128((__m128i *)(dst + i), _mm_packus_epi16(v0, v1));
                    while (m0) {
                        unsigned idx = (unsigned)__builtin_ctz(m0) >> 1;
                        m0 &= m0 - 1u;
                        dst[i + idx] = map[src[i + idx]];
                    }
                    while (m1) {
                        unsigned idx = (unsigned)__builtin_ctz(m1) >> 1;
                        m1 &= m1 - 1u;
                        dst[i + 8u + idx] = map[src[i + 8u + idx]];
                    }
                } else {
                    for (size_t q = 0; q < 16u; q += 8u) {
                        uint64_t o = (uint64_t)map[src[i + q + 0u]]
                                   | ((uint64_t)map[src[i + q + 1u]] << 8)
                                   | ((uint64_t)map[src[i + q + 2u]] << 16)
                                   | ((uint64_t)map[src[i + q + 3u]] << 24)
                                   | ((uint64_t)map[src[i + q + 4u]] << 32)
                                   | ((uint64_t)map[src[i + q + 5u]] << 40)
                                   | ((uint64_t)map[src[i + q + 6u]] << 48)
                                   | ((uint64_t)map[src[i + q + 7u]] << 56);
                        memcpy(dst + i + q, &o, 8u);
                    }
                }
            }
        }
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    {
        const uint16x8_t hi_mask = vdupq_n_u16(0x8000u);
        for (; i + 16u <= n; i += 16u) {
            uint16x8_t v0 = vld1q_u16(src + i);
            uint16x8_t v1 = vld1q_u16(src + i + 8u);
            uint16x8_t vor = vorrq_u16(v0, v1);
            if (vmaxvq_u16(vandq_u16(vor, hi_mask)) == 0u) {
                uint8x16_t p = vcombine_u8(vmovn_u16(v0), vmovn_u16(v1));
                vst1q_u8(dst + i, p);
            } else {
                pf_resolve_block16_pack64(dst + i, src + i, map);
            }
        }
    }
#endif
    for (; i + 16u <= n; i += 16u) {
        uint64_t o0 = (uint64_t)map[src[i + 0u]]
                    | ((uint64_t)map[src[i + 1u]] << 8)
                    | ((uint64_t)map[src[i + 2u]] << 16)
                    | ((uint64_t)map[src[i + 3u]] << 24)
                    | ((uint64_t)map[src[i + 4u]] << 32)
                    | ((uint64_t)map[src[i + 5u]] << 40)
                    | ((uint64_t)map[src[i + 6u]] << 48)
                    | ((uint64_t)map[src[i + 7u]] << 56);
        uint64_t o1 = (uint64_t)map[src[i + 8u]]
                    | ((uint64_t)map[src[i + 9u]] << 8)
                    | ((uint64_t)map[src[i + 10u]] << 16)
                    | ((uint64_t)map[src[i + 11u]] << 24)
                    | ((uint64_t)map[src[i + 12u]] << 32)
                    | ((uint64_t)map[src[i + 13u]] << 40)
                    | ((uint64_t)map[src[i + 14u]] << 48)
                    | ((uint64_t)map[src[i + 15u]] << 56);
        memcpy(dst + i, &o0, 8u);
        memcpy(dst + i + 8u, &o1, 8u);
    }
    for (; i < n; i++) dst[i] = map[src[i]];
}

static void pf_consume_one_chunk(pf_pool *pool, int t, int k) {
    pf_chunk_state *c = &pool->consume[k];
    if (c->absorbed || c->out_len == 0) return;

    const uint8_t *final_ptr = NULL;
    if (c->used_zng && c->spec_prefix_len == 0) {
        final_ptr = c->out_buf;
    } else {
        uint8_t *map = pool->worker_rmap[t];
        size_t win_valid_start = PF_WIN_SIZE - c->prev_win_copy_len;
        if (win_valid_start > 0) {
            memset(map + 0x8000u, 0, win_valid_start);
        }
        if (c->prev_win_copy_len > 0) {
            memcpy(map + 0x8000u + win_valid_start, c->prev_win_copy, c->prev_win_copy_len);
        }

        if (c->used_zng) {
            const uint16_t *src = c->spec_buf;
            uint8_t *dst = c->out_buf;
            size_t n = c->spec_prefix_len;
            pf_resolve_span_to(dst, src, n, map);
            final_ptr = c->out_buf;
        } else if (pool->stream_slice_align > 0 && pool->worker_slice[t] && pool->on_chunk) {
            /* L2-hot streaming resolve: avoids writing resolved bytes back to DRAM */
            uint8_t *sbuf = pool->worker_slice[t];
            size_t cap = pool->stream_slice_cap;
            size_t align = pool->stream_slice_align;
            const uint16_t *src = c->spec_buf;
            size_t n = c->out_len;
            size_t off = 0;
            uint64_t goff = c->global_off;
            size_t mod = (size_t)(goff % (uint64_t)align);
            if (mod != 0 && off < n) {
                size_t first = align - mod;
                if (first > cap) first = cap;
                if (first > n) first = n;
                pf_resolve_span_to(sbuf, src, first, map);
                if (pool->on_chunk(t, goff, sbuf, first, pool->user_ctx) != 0) {
                    pthread_mutex_lock(&pool->mu);
                    pool->consume_err = -1;
                    pthread_mutex_unlock(&pool->mu);
                    return;
                }
                off += first;
            }
            while (off < n) {
                size_t take = n - off;
                if (take > cap) take = cap;
                pf_resolve_span_to(sbuf, src + off, take, map);
                if (pool->on_chunk(t, goff + (uint64_t)off, sbuf, take, pool->user_ctx) != 0) {
                    pthread_mutex_lock(&pool->mu);
                    pool->consume_err = -1;
                    pthread_mutex_unlock(&pool->mu);
                    return;
                }
                off += take;
            }
            return;
        } else {
            const uint16_t *src = c->spec_buf;
            uint8_t *dst = (uint8_t *)c->spec_buf;
            size_t n = c->out_len;
            size_t i = 0;
            if (n >= 32u) {
                uint8_t head32[32];
                for (size_t j = 0; j < 32u; j++) head32[j] = map[src[j]];
                memcpy(dst, head32, 32u);
                i = 32u;
            }
            pf_resolve_span_to(dst + i, src + i, n - i, map);
            final_ptr = dst;
        }
    }

    if (pool->on_chunk) {
        int cb_id = pool->pass_chunk_idx ? k : t;
        if (pool->on_chunk(cb_id, c->global_off, final_ptr, c->out_len, pool->user_ctx) != 0) {
            pthread_mutex_lock(&pool->mu);
            pool->consume_err = -1;
            pthread_mutex_unlock(&pool->mu);
        }
    }
}

static void pf_run_consume_task(pf_pool *pool, int t) {
    if (pool->work_steal) {
        for (;;) {
            int k = atomic_fetch_add_explicit(&pool->next_cons, 1, memory_order_relaxed);
            if (k >= pool->consume_count) break;
            pf_consume_one_chunk(pool, t, k);
        }
    } else {
        pf_consume_one_chunk(pool, t, t);
    }
}

typedef struct pf_worker_arg {
    pf_pool *pool;
    int      t;
} pf_worker_arg;

static void *pf_worker_main(void *arg) {
    pf_worker_arg wa = *(pf_worker_arg *)arg;
    pf_pool *pool = wa.pool;
    int t = wa.t;
    uint64_t seen_seq = 0;

    for (;;) {
        pthread_mutex_lock(&pool->mu);
        while (pool->job_seq == seen_seq && pool->phase != PF_PHASE_EXIT) {
            pthread_cond_wait(&pool->cond_work, &pool->mu);
        }
        if (pool->phase == PF_PHASE_EXIT) {
            pthread_mutex_unlock(&pool->mu);
            break;
        }
        seen_seq = pool->job_seq;
        pf_phase ph = pool->phase;
        int t_act = pool->t_act;
        pthread_mutex_unlock(&pool->mu);

        if (t < t_act) {
            if (ph == PF_PHASE_DECODE) {
                pf_run_decode_task(pool, t);
                if (pool->consume_count) pf_run_consume_task(pool, t);
            } else if (ph == PF_PHASE_CONSUME) {
                pf_run_consume_task(pool, t);
            }

            pthread_mutex_lock(&pool->mu);
            pool->done_count++;
            if (pool->done_count == t_act) {
                pthread_cond_signal(&pool->cond_main);
            }
            pthread_mutex_unlock(&pool->mu);
        }
    }
    return NULL;
}

static void pf_dispatch_phase(pf_pool *pool, pf_phase ph) {
    pthread_mutex_lock(&pool->mu);
    pool->phase = ph;
    pool->done_count = 0;
    pool->bar_arrived = 0;
    pool->job_seq++;
    pthread_cond_broadcast(&pool->cond_work);
    pthread_mutex_unlock(&pool->mu);

    if (ph == PF_PHASE_DECODE) {
        pf_run_decode_task(pool, 0);
        if (pool->consume_count) pf_run_consume_task(pool, 0);
    } else if (ph == PF_PHASE_CONSUME) {
        pf_run_consume_task(pool, 0);
    }

    pthread_mutex_lock(&pool->mu);
    pool->done_count++;
    while (pool->done_count < pool->t_act) {
        pthread_cond_wait(&pool->cond_main, &pool->mu);
    }
    pthread_mutex_unlock(&pool->mu);
}

/* ==================== Barrier-Free Continuous Zone Ring ==================== */
/* For large in-memory / mmap'd streams with unordered chunk consumers
 * (!pass_chunk_idx), workers continuously scan, 2-lane decode, chain 32 KB
 * dictionaries, and consume zones through a bounded ring of slots with zero
 * inter-wave barriers. Keeps heterogeneous P-core + E-core CPUs 100% utilized. */

enum {
    PF_RING_SLOTS = 32,
    RS_FREE       = 0,
    RS_DECODING   = 1,
    RS_DECODED    = 2,
    RS_CHAINED    = 3,
    RS_CONSUMING  = 4,
    RS_DONE       = 5
};

typedef struct pf_ring_slot {
    pf_chunk_state c;
    int            zone_idx;
    _Atomic int    state;
    uint8_t       *in_buf;
    size_t         in_cap;
    size_t         in_len;
    size_t         in_base_byte;
} pf_ring_slot;

typedef struct pf_ring_ctx {
    const uint8_t        *src;
    size_t                src_len;
    size_t                bit_limit;
    bool                  use_pread;
    bool                  pass_chunk_idx;
    int                   fd;
    size_t                file_off;
    int                   nthreads;
    int                   n_zones;
    size_t                z_stride;
    int                   ring_slots;
    size_t                stream_slice_align;
    size_t                stream_slice_cap;
    bp_par_flate_chunk_fn on_chunk;
    void                 *user_ctx;

    size_t               *z_target_bit;
    size_t               *z_cand_bit;
    uint8_t              *z_cand_found;
    _Atomic int          *z_scan_state; /* 0 = unscanned, 1 = scanned */

    pf_ring_slot          slots[PF_RING_SLOTS];
    uint8_t              *worker_rmap[PF_MAX_THREADS];
    uint8_t              *worker_slice[PF_MAX_THREADS];
    uint8_t              *worker_scan[PF_MAX_THREADS];
    uint8_t              *chain_rmap;

    _Atomic int           next_scan;
    _Atomic int           next_dec;
    _Atomic int           next_cons;
    _Atomic int           chain_z;
    _Atomic int           retire_z;
    _Atomic int           err;
    _Atomic int           stream_ended;

    pthread_mutex_t       chain_mu;
    uint8_t               prev_win[PF_WIN_SIZE];
    size_t                prev_win_len;
    size_t                cur_expected_bit;
    uint64_t              global_out;
    bool                  chain_stream_end;
} pf_ring_ctx;

static void pf_ring_try_chain(pf_ring_ctx *R) {
    if (pthread_mutex_trylock(&R->chain_mu) != 0) return;

    /* 1. Retire completed slots from the tail of the ring. */
    int rz = atomic_load_explicit(&R->retire_z, memory_order_relaxed);
    while (rz < R->n_zones) {
        pf_ring_slot *sl = &R->slots[rz % R->ring_slots];
        if (atomic_load_explicit(&sl->state, memory_order_acquire) != RS_DONE) break;
        atomic_store_explicit(&sl->state, RS_FREE, memory_order_release);
        rz++;
    }
    atomic_store_explicit(&R->retire_z, rz, memory_order_release);

    /* 2. Chain newly decoded zones in order: verify bit alignment, copy 32 KB dict. */
    int cz = atomic_load_explicit(&R->chain_z, memory_order_relaxed);
    while (cz < R->n_zones && atomic_load_explicit(&R->err, memory_order_relaxed) == 0) {
        pf_ring_slot *sl = &R->slots[cz % R->ring_slots];
        if (atomic_load_explicit(&sl->state, memory_order_acquire) != RS_DECODED) break;
        pf_chunk_state *c = &sl->c;
        if (R->chain_stream_end) {
            c->absorbed = true;
            c->out_len = 0;
            atomic_store_explicit(&sl->state, RS_CHAINED, memory_order_release);
            cz++;
            continue;
        }
        if (cz > 0 && (!c->cand_found || c->cand_bit < R->cur_expected_bit)) {
            c->absorbed = true;
            c->out_len = 0;
            atomic_store_explicit(&sl->state, RS_CHAINED, memory_order_release);
            cz++;
            continue;
        }
        if (cz > 0 && c->cand_bit > R->cur_expected_bit) {
            atomic_store_explicit(&R->err, -1, memory_order_release);
            break;
        }
        if (c->err != 0) {
            atomic_store_explicit(&R->err, -1, memory_order_release);
            break;
        }

        c->prev_win_copy_len = R->prev_win_len;
        if (R->prev_win_len > 0) memcpy(c->prev_win_copy, R->prev_win, R->prev_win_len);
        c->global_off = R->global_out;
        R->global_out += (uint64_t)c->out_len;

        if (c->out_len >= PF_WIN_SIZE) {
            size_t tail_off = c->out_len - PF_WIN_SIZE;
            if (c->used_zng && tail_off >= c->spec_prefix_len) {
                memcpy(R->prev_win, c->out_buf + tail_off, PF_WIN_SIZE);
            } else {
                uint8_t *rmap = R->chain_rmap;
                size_t wvs = PF_WIN_SIZE - c->prev_win_copy_len;
                if (wvs > 0) memset(rmap + 0x8000u, 0, wvs);
                if (c->prev_win_copy_len > 0) {
                    memcpy(rmap + 0x8000u + wvs, c->prev_win_copy, c->prev_win_copy_len);
                }
                if (c->used_zng) {
                    for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                        size_t idx = tail_off + i;
                        R->prev_win[i] = (idx < c->spec_prefix_len) ? rmap[c->spec_buf[idx]] : c->out_buf[idx];
                    }
                } else {
                    const uint16_t *tp = c->spec_buf + tail_off;
                    for (size_t i = 0; i < PF_WIN_SIZE; i++) R->prev_win[i] = rmap[tp[i]];
                }
            }
            R->prev_win_len = PF_WIN_SIZE;
        } else if (c->out_len > 0) {
            size_t keep = PF_WIN_SIZE - c->out_len;
            if (keep > R->prev_win_len) keep = R->prev_win_len;
            if (keep > 0) memmove(R->prev_win, R->prev_win + R->prev_win_len - keep, keep);
            if (c->used_zng) {
                for (size_t i = 0; i < c->out_len; i++) {
                    R->prev_win[keep + i] = (i < c->spec_prefix_len)
                        ? pf_resolve_elem(c->spec_buf[i], c->prev_win_copy, c->prev_win_copy_len)
                        : c->out_buf[i];
                }
            } else {
                for (size_t i = 0; i < c->out_len; i++) {
                    R->prev_win[keep + i] = pf_resolve_elem(c->spec_buf[i], c->prev_win_copy, c->prev_win_copy_len);
                }
            }
            R->prev_win_len = keep + c->out_len;
        }

        R->cur_expected_bit = c->end_bit;
        if (c->hit_stream_end) {
            R->chain_stream_end = true;
            atomic_store_explicit(&R->stream_ended, 1, memory_order_release);
        }
        atomic_store_explicit(&sl->state, RS_CHAINED, memory_order_release);
        cz++;
    }
    atomic_store_explicit(&R->chain_z, cz, memory_order_release);
    pthread_mutex_unlock(&R->chain_mu);
}

static void pf_ring_consume_one(pf_ring_ctx *R, int t, int z) {
    pf_ring_slot *sl = &R->slots[z % R->ring_slots];
    pf_chunk_state *c = &sl->c;
    if (!c->absorbed && c->out_len > 0 && R->on_chunk) {
        const uint8_t *final_ptr = NULL;
        if (z == 0) {
            final_ptr = c->out_buf;
        } else {
            uint8_t *map = R->worker_rmap[t];
            size_t wvs = PF_WIN_SIZE - c->prev_win_copy_len;
            if (wvs > 0) memset(map + 0x8000u, 0, wvs);
            if (c->prev_win_copy_len > 0) {
                memcpy(map + 0x8000u + wvs, c->prev_win_copy, c->prev_win_copy_len);
            }
            if (c->used_zng) {
                pf_resolve_span_to(c->out_buf, c->spec_buf, c->spec_prefix_len, map);
                final_ptr = c->out_buf;
            } else if (R->stream_slice_align > 0 && R->worker_slice[t]) {
                uint8_t *sbuf = R->worker_slice[t];
                size_t cap = R->stream_slice_cap;
                size_t align = R->stream_slice_align;
                const uint16_t *src = c->spec_buf;
                size_t n = c->out_len, off = 0;
                uint64_t goff = c->global_off;
                size_t mod = (size_t)(goff % (uint64_t)align);
                if (mod != 0 && off < n) {
                    size_t first = align - mod;
                    if (first > cap) first = cap;
                    if (first > n) first = n;
                    pf_resolve_span_to(sbuf, src, first, map);
                    if (R->on_chunk(t, goff, sbuf, first, R->user_ctx) != 0) {
                        atomic_store_explicit(&R->err, -1, memory_order_release);
                    }
                    off += first;
                }
                while (off < n && atomic_load_explicit(&R->err, memory_order_relaxed) == 0) {
                    size_t take = n - off;
                    if (take > cap) take = cap;
                    pf_resolve_span_to(sbuf, src + off, take, map);
                    if (R->on_chunk(t, goff + (uint64_t)off, sbuf, take, R->user_ctx) != 0) {
                        atomic_store_explicit(&R->err, -1, memory_order_release);
                    }
                    off += take;
                }
                atomic_store_explicit(&sl->state, RS_DONE, memory_order_release);
                return;
            } else {
                const uint16_t *src = c->spec_buf;
                uint8_t *dst = (uint8_t *)c->spec_buf;
                size_t n = c->out_len, i = 0;
                if (n >= 32u) {
                    uint8_t h32[32];
                    for (size_t j = 0; j < 32u; j++) h32[j] = map[src[j]];
                    memcpy(dst, h32, 32u);
                    i = 32u;
                }
                pf_resolve_span_to(dst + i, src + i, n - i, map);
                final_ptr = dst;
            }
        }
        if (final_ptr && R->on_chunk(R->pass_chunk_idx ? z : t, c->global_off, final_ptr, c->out_len, R->user_ctx) != 0) {
            atomic_store_explicit(&R->err, -1, memory_order_release);
        }
    } else if (R->pass_chunk_idx) {
        if (R->on_chunk(z, c->global_off, NULL, 0, R->user_ctx) != 0) {
            atomic_store_explicit(&R->err, -1, memory_order_release);
        }
    }
    atomic_store_explicit(&sl->state, RS_DONE, memory_order_release);
}

static bool pf_ring_try_consume(pf_ring_ctx *R, int t) {
    for (;;) {
        int cz = atomic_load_explicit(&R->chain_z, memory_order_acquire);
        int z = atomic_load_explicit(&R->next_cons, memory_order_relaxed);
        if (z >= cz) return false;
        if (atomic_compare_exchange_weak_explicit(&R->next_cons, &z, z + 1,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            pf_ring_consume_one(R, t, z);
            return true;
        }
    }
}

static bool pf_ring_slot_load(pf_ring_ctx *R, pf_ring_slot *sl, size_t start_bit, size_t end_bit) {
    size_t b0 = start_bit >> 3;
    size_t b1 = ((end_bit + 7u) >> 3) + 65536u;
    if (b1 > R->src_len) b1 = R->src_len;
    size_t want = (b1 > b0) ? (b1 - b0) : 0u;
    if (want == 0) { sl->in_base_byte = b0; sl->in_len = 0; return true; }
    if (sl->in_cap < want) {
        size_t ncap = want + 65536u;
        uint8_t *nb = (uint8_t *)realloc(sl->in_buf, ncap);
        if (!nb) return false;
        sl->in_buf = nb;
        sl->in_cap = ncap;
    }
    ssize_t got = pf_pread_exact(R->fd, sl->in_buf, want, R->file_off + b0);
    if (got <= 0) return false;
    sl->in_base_byte = b0;
    sl->in_len = (size_t)got;
    return true;
}

static bool pf_ring_try_scan(pf_ring_ctx *R, int t, pf_huff_pair *tmp_huff) {
    for (;;) {
        int z = atomic_load_explicit(&R->next_scan, memory_order_relaxed);
        if (z >= R->n_zones) return false;
        int nd = atomic_load_explicit(&R->next_dec, memory_order_relaxed);
        int rz = atomic_load_explicit(&R->retire_z, memory_order_relaxed);
        if (z >= rz + R->ring_slots + 8 || z >= nd + 20) return false;
        if (atomic_compare_exchange_weak_explicit(&R->next_scan, &z, z + 1,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            size_t b_start = R->z_target_bit[z];
            size_t b_end = b_start + PF_SEARCH_BITS;
            size_t max_b = (z + 1 < R->n_zones) ? R->z_target_bit[z + 1] : R->bit_limit;
            if (b_end > max_b) b_end = max_b;
            size_t cbit = 0;
            bool ok = false;
            if (R->use_pread) {
                size_t sb0 = b_start >> 3;
                size_t sb1 = ((b_end + 7u) >> 3) + 4096u;
                if (sb1 > R->src_len) sb1 = R->src_len;
                size_t swant = (sb1 > sb0) ? (sb1 - sb0) : 0u;
                size_t scap = (PF_SEARCH_BITS >> 3) + 8192u;
                if (swant > scap) swant = scap;
                /* Try a 64 KB probe first: almost every DEFLATE block header lands
                 * within 32-64 KB, avoiding ~120 MB of redundant pread() copies on 1.8 GB streams. */
                size_t probe = (swant > 65536u) ? 65536u : swant;
                ssize_t got = (probe > 0) ? pf_pread_exact(R->fd, R->worker_scan[t], probe, R->file_off + sb0) : 0;
                if (got > 0) {
                    size_t lstart = b_start - sb0 * 8u;
                    size_t lend = b_end - sb0 * 8u;
                    size_t glim = (size_t)got * 8u;
                    if (lend > glim) lend = glim;
                    ok = pf_find_deflate_block(R->worker_scan[t], (size_t)got, lstart, lend, &cbit, tmp_huff);
                    if (ok) cbit += sb0 * 8u;
                }
                if (!ok && swant > probe && got == (ssize_t)probe) {
                    ssize_t got2 = pf_pread_exact(R->fd, R->worker_scan[t] + probe,
                                                  swant - probe, R->file_off + sb0 + probe);
                    if (got2 > 0) {
                        size_t tot = probe + (size_t)got2;
                        size_t lstart = b_start - sb0 * 8u;
                        size_t lend = b_end - sb0 * 8u;
                        if (lend > tot * 8u) lend = tot * 8u;
                        ok = pf_find_deflate_block(R->worker_scan[t], tot, lstart, lend, &cbit, tmp_huff);
                        if (ok) cbit += sb0 * 8u;
                    }
                }
            } else {
                ok = pf_find_deflate_block(R->src, R->src_len, b_start, b_end, &cbit, tmp_huff);
            }
            R->z_cand_bit[z] = ok ? cbit : 0u;
            R->z_cand_found[z] = ok ? 1u : 0u;
            atomic_store_explicit(&R->z_scan_state[z], 1, memory_order_release);
            return true;
        }
    }
}

typedef struct pf_ring_lane {
    pf_ring_slot       *sl;
    pf_chunk_state     *c;
    const pf_huff_pair *hp;
    const uint8_t      *in_buf;
    size_t              in_len;
    const uint8_t      *in_safe;
    size_t              bit_base;
    size_t              pos;
    size_t              out_pos;
    size_t              blk_pos;
    size_t              blk_out;
    const uint8_t      *in_p;
    uint8_t            *out_p;
    uint8_t            *out_safe;
    uint64_t            bb;
    int                 cnt;
    size_t              stops[8];
    int                 n_stops;
    int                 stop_idx;
    size_t              target_bit;
    unsigned            bfinal;
    bool                is_last;
    bool                in_block;
    bool                active;
} pf_ring_lane;

static void pf_ring_lane_finish_single(pf_ring_ctx *R, pf_ring_lane *L) {
    if (!L->active) return;
    size_t start_bit = L->in_block ? L->blk_pos : L->pos;
    size_t start_out = L->in_block ? L->blk_out : L->out_pos;
    int fd = R->use_pread ? R->fd : -1;
    size_t fbase = R->use_pread ? (R->file_off + L->sl->in_base_byte) : 0u;
    size_t fend  = R->use_pread ? (R->file_off + R->src_len) : 0u;
    L->c->err = pf_fast_u8_decode_from(L->c, L->in_buf, L->in_len,
                                       start_bit, start_out,
                                       L->c->dict_tmp, PF_WIN_SIZE,
                                       L->stops, L->stop_idx, L->n_stops,
                                       L->is_last, L->target_bit,
                                       fd, fbase, fend, NULL, NULL, 0);
    if (L->c->err == 0 && L->bit_base > 0) L->c->end_bit += L->bit_base;
    L->active = false;
    L->in_block = false;
    atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release);
}

static bool pf_ring_lane_open_block(pf_ring_ctx *R, pf_ring_lane *L) {
    const uint8_t *buf = L->in_buf;
    size_t buf_len = L->in_len;
    size_t bit_limit = buf_len * 8u;
    const uint8_t *in_safe_end = L->in_safe;

    L->blk_pos = L->pos;
    L->blk_out = L->out_pos;
    if (L->pos + 3u > bit_limit) { pf_ring_lane_finish_single(R, L); return false; }
    size_t pos = L->pos;
    uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
    if (hdr == UINT32_MAX) { L->c->err = -1; L->active = false; atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release); return false; }
    unsigned bfinal = hdr & 1u;
    unsigned btype  = (hdr >> 1) & 3u;
    if (btype == 3u) { L->c->err = -1; L->active = false; atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release); return false; }
    if (btype == 0u) { pf_ring_lane_finish_single(R, L); return false; }
    const pf_huff_pair *hp = &pf_fixed_huff_lit2;
    if (btype == 2u) {
        if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &L->c->huff) != 0) {
            L->c->err = -1; L->active = false; atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release); return false;
        }
        pf_pack_lit_pairs(L->c->huff.ltab, L->c->huff.lit_min_len);
        hp = &L->c->huff;
    }
    if (pf_ensure_out_cap(L->c, L->out_pos + 65536u) != 0) {
        L->c->err = -1; L->active = false; atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release); return false;
    }
    const uint8_t *in_p = buf + (pos >> 3);
    if (in_p > in_safe_end) { pf_ring_lane_finish_single(R, L); return false; }
    unsigned bit_rem = (unsigned)(pos & 7u);
    uint64_t bb; int cnt;
    if (bit_rem == 0u) { bb = pf_load_le64(in_p); in_p += 7; cnt = 56; }
    else { bb = pf_load_le64(in_p) >> bit_rem; in_p += 8; cnt = 64 - (int)bit_rem; }
    L->hp = hp; L->bfinal = bfinal; L->in_p = in_p; L->bb = bb; L->cnt = cnt;
    L->out_p = L->c->out_buf + L->out_pos;
    L->out_safe = L->c->out_buf + (L->c->out_cap - 320u);
    L->in_block = true;
    return true;
}

static void pf_ring_lane_close_block(pf_ring_ctx *R, pf_ring_lane *L) {
    (void)R;
    pf_chunk_state *c = L->c;
    L->out_pos = (size_t)(L->out_p - c->out_buf);
    L->pos = (size_t)(L->in_p - L->in_buf) * 8u - (size_t)L->cnt;
    L->in_block = false;
    if (L->bfinal) {
        c->hit_stream_end = true; c->end_bit = L->pos + L->bit_base; c->used_zng = true;
        c->out_len = L->out_pos; c->err = 0; L->active = false;
        atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release);
        return;
    }
    if (!L->is_last) {
        while (L->stop_idx < L->n_stops && (L->stops[L->stop_idx] == 0 || L->pos > L->stops[L->stop_idx])) {
            L->stop_idx++;
        }
        if ((L->stop_idx < L->n_stops && L->pos == L->stops[L->stop_idx]) ||
            (L->stop_idx >= L->n_stops && L->pos >= L->target_bit)) {
            c->end_bit = L->pos + L->bit_base; c->used_zng = true; c->out_len = L->out_pos; c->err = 0; L->active = false;
            atomic_store_explicit(&L->sl->state, RS_DECODED, memory_order_release);
            return;
        }
    }
}

static bool pf_ring_try_acquire_lane(pf_ring_ctx *R, pf_ring_lane *L) {
    for (;;) {
        if (atomic_load_explicit(&R->err, memory_order_relaxed) != 0) return false;
        int z = atomic_load_explicit(&R->next_dec, memory_order_relaxed);
        if (z >= R->n_zones) return false;
        int rz = atomic_load_explicit(&R->retire_z, memory_order_acquire);
        if (z >= rz + R->ring_slots) return false;
        /* Ensure z and at least z+1, z+2 (if in range) are scanned so stops[] has backup. */
        if (atomic_load_explicit(&R->z_scan_state[z], memory_order_acquire) == 0) return false;
        int scan_need = z + 1;
        if (scan_need < R->n_zones) {
            if (atomic_load_explicit(&R->z_scan_state[scan_need], memory_order_acquire) == 0) return false;
            if (z + 2 < R->n_zones && atomic_load_explicit(&R->z_scan_state[z + 2], memory_order_acquire) == 0) return false;
            while (scan_need < R->n_zones && !R->z_cand_found[scan_need] && scan_need < z + 6) {
                if (atomic_load_explicit(&R->z_scan_state[scan_need], memory_order_acquire) == 0) return false;
                scan_need++;
            }
            if (scan_need < R->n_zones && atomic_load_explicit(&R->z_scan_state[scan_need], memory_order_acquire) == 0) return false;
        }
        pf_ring_slot *sl = &R->slots[z % R->ring_slots];
        if (atomic_load_explicit(&sl->state, memory_order_acquire) != RS_FREE) return false;

        if (!atomic_compare_exchange_weak_explicit(&R->next_dec, &z, z + 1,
                                                   memory_order_acq_rel, memory_order_relaxed)) {
            continue;
        }
        sl->zone_idx = z;
        atomic_store_explicit(&sl->state, RS_DECODING, memory_order_relaxed);
        pf_chunk_state *c = &sl->c;
        c->thread_idx = 0;
        c->absorbed = false; c->hit_stream_end = false; c->used_zng = false;
        c->err = 0; c->end_bit = 0; c->spec_prefix_len = 0; c->out_len = 0;
        c->cand_found = (R->z_cand_found[z] != 0);
        c->cand_bit = R->z_cand_bit[z];

        if (atomic_load_explicit(&R->stream_ended, memory_order_acquire) != 0 || !c->cand_found) {
            c->absorbed = true;
            atomic_store_explicit(&sl->state, RS_DECODED, memory_order_release);
            pf_ring_try_chain(R);
            continue;
        }

        /* Collect up to 7 upcoming scanned stop bits so a false-positive cand_bit
         * cleanly falls through to the next real block boundary instead of stopping early. */
        size_t stops[8] = {0};
        int ns = 1;
        bool is_last = (z == R->n_zones - 1);
        int last_scanned_k = z;
        if (!is_last) {
            for (int k = z + 1; k < R->n_zones && ns < 8; k++) {
                if (atomic_load_explicit(&R->z_scan_state[k], memory_order_acquire) == 0) break;
                stops[ns++] = R->z_cand_found[k] ? R->z_cand_bit[k] : 0u;
                last_scanned_k = k;
            }
            bool any_stop = false;
            for (int j = 1; j < ns; j++) if (stops[j] != 0) { any_stop = true; break; }
            if (!any_stop && (last_scanned_k >= R->n_zones - 1)) is_last = true;
        }
        size_t tbit = (last_scanned_k + 1 < R->n_zones) ? R->z_target_bit[last_scanned_k + 1] : R->bit_limit;
        const uint8_t *in_buf = R->src;
        size_t in_len = R->src_len;
        size_t bit_base = 0;
        int fd = -1;
        size_t fbase = 0, fend = 0;
        if (R->use_pread) {
            size_t end_hint = (ns > 1 && stops[1] > c->cand_bit) ? stops[1] : tbit;
            if (is_last || end_hint < c->cand_bit) end_hint = R->bit_limit;
            if (!pf_ring_slot_load(R, sl, c->cand_bit, end_hint)) {
                c->err = -1;
                atomic_store_explicit(&sl->state, RS_DECODED, memory_order_release);
                pf_ring_try_chain(R);
                continue;
            }
            in_buf = sl->in_buf;
            in_len = sl->in_len;
            bit_base = sl->in_base_byte * 8u;
            fd = R->fd;
            fbase = R->file_off + sl->in_base_byte;
            fend = R->file_off + R->src_len;
        }
        size_t lcand = c->cand_bit - bit_base;
        size_t ltbit = (tbit >= bit_base) ? (tbit - bit_base) : 0u;
        size_t lstops[8] = {0};
        for (int j = 1; j < ns; j++) {
            lstops[j] = (stops[j] > bit_base) ? (stops[j] - bit_base) : 0u;
        }

        if (z == 0) {
            c->err = pf_fast_u8_decode_from(c, in_buf, in_len,
                                            lcand, 0, NULL, 0,
                                            lstops, 1, ns, is_last, ltbit,
                                            fd, fbase, fend, NULL, NULL, 0);
            if (c->err == 0 && bit_base > 0) c->end_bit += bit_base;
            atomic_store_explicit(&sl->state, RS_DECODED, memory_order_release);
            pf_ring_try_chain(R);
            continue;
        }

        pf_u8_handoff ho;
        int rc = pf_spec_and_zng_decode(c, in_buf, in_len, lcand,
                                        lstops, ns, is_last, ltbit,
                                        fd, fbase, fend, &ho);
        if (rc == 2) {
            size_t init_out = R->z_stride * 4u;
            if (init_out < 256u * 1024u) init_out = 256u * 1024u;
            if (init_out > 12u * 1024u * 1024u) init_out = 12u * 1024u * 1024u;
            if (pf_ensure_out_cap(c, ho.out_pos + init_out) != 0) {
                c->err = -1;
                atomic_store_explicit(&sl->state, RS_DECODED, memory_order_release);
                pf_ring_try_chain(R);
                continue;
            }
            L->sl = sl; L->c = c;
            L->in_buf = in_buf; L->in_len = in_len;
            L->in_safe = (in_len >= 16u) ? (in_buf + in_len - 16u) : in_buf;
            L->bit_base = bit_base;
            L->pos = ho.pos; L->out_pos = ho.out_pos;
            memcpy(L->stops, lstops, sizeof(lstops));
            L->n_stops = ns; L->stop_idx = ho.stop_idx;
            L->target_bit = ltbit; L->is_last = ho.is_last;
            L->in_block = false; L->active = true;
            return true;
        }
        c->err = rc;
        if (c->err == 0 && bit_base > 0) c->end_bit += bit_base;
        atomic_store_explicit(&sl->state, RS_DECODED, memory_order_release);
        pf_ring_try_chain(R);
    }
}

typedef struct pf_ring_worker_arg {
    pf_ring_ctx *R;
    int          t;
} pf_ring_worker_arg;

static void *pf_ring_worker_main(void *arg) {
    pf_ring_worker_arg wa = *(pf_ring_worker_arg *)arg;
    pf_ring_ctx *R = wa.R;
    int t = wa.t;
    pf_huff_pair tmp_huff;
    pf_ring_lane L[2];
    memset(L, 0, sizeof(L));

    for (;;) {
        if (atomic_load_explicit(&R->err, memory_order_relaxed) != 0) break;
        pf_ring_try_chain(R);
        if (atomic_load_explicit(&R->retire_z, memory_order_acquire) >= R->n_zones) break;

        /* 1. Drain consume work if ring is getting full or no active lanes. */
        if (!L[0].active && !L[1].active) {
            if (pf_ring_try_consume(R, t)) continue;
        }

        /* 2. Keep scanning ahead of decoding. */
        if (!L[0].active && !L[1].active) {
            if (pf_ring_try_scan(R, t, &tmp_huff)) continue;
        }

        /* 3. Acquire up to 2 lanes for 2-lane interleaved DEFLATE decode. */
        if (!L[0].active) pf_ring_try_acquire_lane(R, &L[0]);
        if (!L[1].active) {
            if (!pf_ring_try_acquire_lane(R, &L[1])) {
                if (pf_ring_try_scan(R, t, &tmp_huff)) pf_ring_try_acquire_lane(R, &L[1]);
            }
        }

        if (L[0].active && L[1].active) {
            while (L[0].active && L[1].active) {
                if (!L[0].in_block) {
                    if (!pf_ring_lane_open_block(R, &L[0])) break;
                }
                if (!L[1].in_block) {
                    if (!pf_ring_lane_open_block(R, &L[1])) break;
                }
                int rc = pf_u8_fast_block_2x(
                    L[0].hp, &L[0].in_p, L[0].in_safe, &L[0].out_p, L[0].out_safe, &L[0].bb, &L[0].cnt,
                    L[1].hp, &L[1].in_p, L[1].in_safe, &L[1].out_p, L[1].out_safe, &L[1].bb, &L[1].cnt);
                L[0].out_pos = (size_t)(L[0].out_p - L[0].c->out_buf);
                L[1].out_pos = (size_t)(L[1].out_p - L[1].c->out_buf);
                if (rc == 1) {
                    pf_ring_lane_close_block(R, &L[0]);
                    if (!L[0].active) {
                        pf_ring_try_chain(R);
                        /* Drain one consume item if ring is nearly full before refilling lane */
                        int rz = atomic_load_explicit(&R->retire_z, memory_order_relaxed);
                        int nd = atomic_load_explicit(&R->next_dec, memory_order_relaxed);
                        if (nd - rz >= R->ring_slots - 4) pf_ring_try_consume(R, t);
                        if (!pf_ring_try_acquire_lane(R, &L[0])) break;
                    }
                } else if (rc == 2) {
                    pf_ring_lane_close_block(R, &L[1]);
                    if (!L[1].active) {
                        pf_ring_try_chain(R);
                        int rz = atomic_load_explicit(&R->retire_z, memory_order_relaxed);
                        int nd = atomic_load_explicit(&R->next_dec, memory_order_relaxed);
                        if (nd - rz >= R->ring_slots - 4) pf_ring_try_consume(R, t);
                        if (!pf_ring_try_acquire_lane(R, &L[1])) break;
                    }
                } else if (rc == -1) {
                    L[0].c->err = -1; L[0].active = false;
                    atomic_store_explicit(&L[0].sl->state, RS_DECODED, memory_order_release);
                    break;
                } else if (rc == -2) {
                    L[1].c->err = -1; L[1].active = false;
                    atomic_store_explicit(&L[1].sl->state, RS_DECODED, memory_order_release);
                    break;
                } else {
                    for (int i = 0; i < 2; i++) {
                        if (L[i].in_p > L[i].in_safe) {
                            pf_ring_lane_finish_single(R, &L[i]);
                            pf_ring_try_chain(R);
                        } else if (L[i].out_p >= L[i].out_safe) {
                            if (pf_ensure_out_cap(L[i].c, L[i].out_pos + 65536u) != 0) {
                                L[i].c->err = -1; L[i].active = false;
                                atomic_store_explicit(&L[i].sl->state, RS_DECODED, memory_order_release);
                            } else {
                                L[i].out_p = L[i].c->out_buf + L[i].out_pos;
                                L[i].out_safe = L[i].c->out_buf + (L[i].c->out_cap - 320u);
                            }
                        }
                    }
                }
            }
            continue;
        }

        if (L[0].active || L[1].active) {
            /* Before falling back to 1-lane decode, try to free a ring slot via consume
             * (or scan ahead if the ring has room) so we can pair into 2-lane decode. */
            if (pf_ring_try_consume(R, t)) continue;
            int rz = atomic_load_explicit(&R->retire_z, memory_order_acquire);
            int nd = atomic_load_explicit(&R->next_dec, memory_order_relaxed);
            if (nd < R->n_zones && nd < rz + R->ring_slots && pf_ring_try_scan(R, t, &tmp_huff)) continue;
            pf_ring_try_chain(R);
            pf_ring_lane *AL = L[0].active ? &L[0] : &L[1];
            if (nd < R->n_zones) {
                /* Step just one block (~32 KB) in 1-lane mode when the block has
                 * single-literal entries (pf_u8_fast_block) so we make forward
                 * progress without dumping the entire 4 MiB zone out of 2-lane ILP. */
                if (!AL->in_block) {
                    if (!pf_ring_lane_open_block(R, AL)) { pf_ring_try_chain(R); continue; }
                }
                if ((uint32_t)AL->hp->lit_min_len * 2u > PF_LIT_BITS) {
                    int rc1 = pf_u8_fast_block(AL->hp, &AL->in_p, AL->in_safe, &AL->out_p, AL->out_safe, &AL->bb, &AL->cnt);
                    AL->out_pos = (size_t)(AL->out_p - AL->c->out_buf);
                    if (rc1 == 1) {
                        pf_ring_lane_close_block(R, AL);
                        if (!AL->active) pf_ring_try_chain(R);
                    } else if (rc1 < 0) {
                        AL->c->err = -1; AL->active = false;
                        atomic_store_explicit(&AL->sl->state, RS_DECODED, memory_order_release);
                    } else if (AL->in_p > AL->in_safe) {
                        pf_ring_lane_finish_single(R, AL);
                        pf_ring_try_chain(R);
                    } else if (AL->out_p >= AL->out_safe) {
                        if (pf_ensure_out_cap(AL->c, AL->out_pos + 65536u) != 0) {
                            AL->c->err = -1; AL->active = false;
                            atomic_store_explicit(&AL->sl->state, RS_DECODED, memory_order_release);
                        } else {
                            AL->out_p = AL->c->out_buf + AL->out_pos;
                            AL->out_safe = AL->c->out_buf + (AL->c->out_cap - 320u);
                        }
                    }
                    continue;
                }
            }
            pf_ring_lane_finish_single(R, AL);
            pf_ring_try_chain(R);
            continue;
        }

        /* Nothing to do right now: try consume/scan once more, else yield briefly. */
        if (pf_ring_try_consume(R, t)) continue;
        if (pf_ring_try_scan(R, t, &tmp_huff)) continue;
        pf_ring_try_chain(R);
        if (atomic_load_explicit(&R->retire_z, memory_order_acquire) >= R->n_zones) break;
#ifdef _WIN32
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    if (L[0].active) pf_ring_lane_finish_single(R, &L[0]);
    if (L[1].active) pf_ring_lane_finish_single(R, &L[1]);
    return NULL;
}

static int pf_ring_run(const bp_par_flate_opts *opts, int nthreads, uint64_t *total_out_bytes) {
    size_t comp_len = opts->src_len - 2u;
    size_t z_stride = 3u * 1024u * 1024u;
    if (opts->pass_chunk_idx) {
        z_stride = opts->chunk_comp_bytes ? opts->chunk_comp_bytes : (512u * 1024u);
    } else if (comp_len >= 256u * 1024u * 1024u) {
        z_stride = 4u * 1024u * 1024u;
    } else if (comp_len < 64u * 1024u * 1024u) {
        z_stride = 1024u * 1024u;
    }
    int n_zones = (int)((comp_len + z_stride - 1u) / z_stride);
    if (n_zones < nthreads * 2) return 1; /* too small for ring, use wave path */
    /* Avoid tiny tail zone */
    if (n_zones > 1 && comp_len - (size_t)(n_zones - 1) * z_stride < 256u * 1024u) n_zones--;

    pf_ring_ctx *R = (pf_ring_ctx *)calloc(1, sizeof(pf_ring_ctx));
    if (!R) return -1;
    R->src = opts->src;
    R->src_len = opts->src_len;
    R->bit_limit = opts->src_len * 8u;
    R->use_pread = opts->use_pread && (opts->fd >= 0);
    R->pass_chunk_idx = opts->pass_chunk_idx;
    R->fd = opts->fd;
    R->file_off = opts->file_off;
    R->nthreads = nthreads;
    R->n_zones = n_zones;
    R->z_stride = z_stride;
    R->ring_slots = (opts->num_threads <= 8) ? 16 : ((opts->num_threads <= 12) ? 20 : PF_RING_SLOTS);
    R->on_chunk = opts->on_chunk;
    R->user_ctx = opts->ctx;
    if (opts->stream_slice_align > 0 && opts->stream_slice_align <= 524288u) {
        size_t target = 262144u;
        R->stream_slice_align = opts->stream_slice_align;
        R->stream_slice_cap = (opts->stream_slice_align <= target)
            ? ((target / opts->stream_slice_align) * opts->stream_slice_align)
            : opts->stream_slice_align;
    }

    R->z_target_bit = (size_t *)malloc((size_t)n_zones * sizeof(size_t));
    R->z_cand_bit   = (size_t *)calloc((size_t)n_zones, sizeof(size_t));
    R->z_cand_found = (uint8_t *)calloc((size_t)n_zones, sizeof(uint8_t));
    R->z_scan_state = (_Atomic int *)calloc((size_t)n_zones, sizeof(_Atomic int));
    if (!R->z_target_bit || !R->z_cand_bit || !R->z_cand_found || !R->z_scan_state) {
        free(R->z_target_bit); free(R->z_cand_bit); free(R->z_cand_found); free(R->z_scan_state);
        free(R);
        return -1;
    }
    R->z_target_bit[0] = 16u;
    R->z_cand_bit[0] = 16u;
    R->z_cand_found[0] = 1u;
    atomic_store_explicit(&R->z_scan_state[0], 1, memory_order_relaxed);
    for (int z = 1; z < n_zones; z++) {
        R->z_target_bit[z] = 16u + (size_t)z * z_stride * 8u;
    }

    for (int t = 0; t < nthreads; t++) {
        uint8_t *rmap = (uint8_t *)malloc(65536u + 4u);
        if (!rmap) {
            for (int j = 0; j < t; j++) { free(R->worker_rmap[j]); free(R->worker_slice[j]); }
            free(R->z_target_bit); free(R->z_cand_bit); free(R->z_cand_found); free(R->z_scan_state);
            free(R);
            return -1;
        }
        for (int v = 0; v < 256; v++) rmap[v] = (uint8_t)v;
        memset(rmap + 65536u, 0, 4u);
        R->worker_rmap[t] = rmap;
        if (R->stream_slice_cap > 0) R->worker_slice[t] = (uint8_t *)malloc(R->stream_slice_cap);
        if (R->use_pread) {
            R->worker_scan[t] = (uint8_t *)malloc((PF_SEARCH_BITS >> 3) + 8192u);
            if (!R->worker_scan[t]) {
                for (int j = 0; j <= t; j++) { free(R->worker_rmap[j]); free(R->worker_slice[j]); free(R->worker_scan[j]); }
                free(R->z_target_bit); free(R->z_cand_bit); free(R->z_cand_found); free(R->z_scan_state);
                free(R);
                return -1;
            }
        }
    }
    R->chain_rmap = (uint8_t *)malloc(65536u + 4u);
    if (!R->chain_rmap) {
        for (int j = 0; j < nthreads; j++) { free(R->worker_rmap[j]); free(R->worker_slice[j]); free(R->worker_scan[j]); }
        free(R->z_target_bit); free(R->z_cand_bit); free(R->z_cand_found); free(R->z_scan_state);
        free(R);
        return -1;
    }
    for (int v = 0; v < 256; v++) R->chain_rmap[v] = (uint8_t)v;
    memset(R->chain_rmap + 65536u, 0, 4u);

    pthread_mutex_init(&R->chain_mu, NULL);
    atomic_store_explicit(&R->next_scan, 1, memory_order_relaxed);
    atomic_store_explicit(&R->next_dec, 0, memory_order_relaxed);
    atomic_store_explicit(&R->next_cons, 0, memory_order_relaxed);
    atomic_store_explicit(&R->chain_z, 0, memory_order_relaxed);
    atomic_store_explicit(&R->retire_z, 0, memory_order_relaxed);
    atomic_store_explicit(&R->err, 0, memory_order_relaxed);
    atomic_store_explicit(&R->stream_ended, 0, memory_order_relaxed);
    R->cur_expected_bit = 16u;

    pthread_t tids[PF_MAX_THREADS];
    pf_ring_worker_arg wargs[PF_MAX_THREADS];
    for (int t = 1; t < nthreads; t++) {
        wargs[t].R = R; wargs[t].t = t;
        if (pthread_create(&tids[t], NULL, pf_ring_worker_main, &wargs[t]) != 0) {
            atomic_store_explicit(&R->err, -1, memory_order_release);
            for (int j = 1; j < t; j++) pthread_join(tids[j], NULL);
            goto cleanup;
        }
    }
    wargs[0].R = R; wargs[0].t = 0;
    pf_ring_worker_main(&wargs[0]);
    for (int t = 1; t < nthreads; t++) pthread_join(tids[t], NULL);

cleanup:;
    int rc = atomic_load_explicit(&R->err, memory_order_acquire);
    uint64_t out_bytes = R->global_out;
    pthread_mutex_destroy(&R->chain_mu);
    for (int i = 0; i < PF_RING_SLOTS; i++) {
        free(R->slots[i].c.spec_raw);
        free(R->slots[i].c.out_raw);
        free(R->slots[i].in_buf);
    }
    for (int t = 0; t < nthreads; t++) {
        free(R->worker_rmap[t]);
        free(R->worker_slice[t]);
        free(R->worker_scan[t]);
    }
    free(R->chain_rmap);
    free(R->z_target_bit); free(R->z_cand_bit); free(R->z_cand_found); free(R->z_scan_state);
    free(R);
    if (total_out_bytes) *total_out_bytes = out_bytes;
    return rc;
}

/* ==================== Public Entry Point ==================== */

int bp_par_flate_run(const bp_par_flate_opts *opts, uint64_t *total_out_bytes) {
    if (total_out_bytes) *total_out_bytes = 0;
    if (!opts || opts->src_len < 6u) return 1;
    if (!opts->use_pread && !opts->src) return -1;
    if (opts->use_pread && opts->fd < 0) return -1;

    int nthreads = opts->num_threads;
    if (nthreads > PF_MAX_THREADS) nthreads = PF_MAX_THREADS;
    if (nthreads < 2) return 1;

    uint8_t hdr[2];
    if (opts->use_pread) {
        if (pf_pread_exact(opts->fd, hdr, 2, opts->file_off) != 2) return -1;
    } else {
        hdr[0] = opts->src[0];
        hdr[1] = opts->src[1];
    }

    uint8_t cmf = hdr[0], flg = hdr[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u ||
        (((uint32_t)cmf * 256u + (uint32_t)flg) % 31u) != 0u ||
        (flg & 0x20u) != 0u) {
        return 1;
    }

    size_t chunk_comp = opts->chunk_comp_bytes ? opts->chunk_comp_bytes : PF_DEFAULT_CHUNK_COMP;
    if (opts->src_len < chunk_comp * 2u) return 1;

    pthread_once(&pf_fixed_once, pf_init_fixed_trees);

    /* Barrier-free continuous zone ring for large streams (mmap or pread)
     * with unordered chunk consumers (giant images) or ordered ring consumers
     * (pass_chunk_idx with on_wave == NULL). */
    if ((opts->src || (opts->use_pread && opts->fd >= 0)) &&
        (!opts->pass_chunk_idx || !opts->on_wave) &&
        opts->work_steal && nthreads >= 4 && opts->src_len >= 16u * 1024u * 1024u) {
        int rrc = pf_ring_run(opts, nthreads, total_out_bytes);
        if (rrc == 0) return 0;
        if (rrc < 0) return -1;
    }

    pf_pool *pool = (pf_pool *)calloc(1, sizeof(pf_pool));
    if (!pool) return -1;

    bool use_ws = opts->work_steal && (nthreads >= 4);
    /* Four chunks per thread (capped at two banks): the chasing decoder runs
     * at the same per-byte speed as the speculative decoder, so every chunk
     * gets equal compressed size (thread 0 included); more small work units
     * shorten the tail wait at each wave barrier. */
    int n_chunks = use_ws ? (nthreads * 4) : nthreads;
    int max_chunks = (opts->pass_chunk_idx && chunk_comp <= 96u * 1024u)
                     ? (chunk_comp <= 64u * 1024u ? 16 : 24)
                     : (PF_MAX_CHUNKS / 2);
    if (n_chunks > max_chunks) n_chunks = max_chunks;
    /* Two disjoint banks for large streamed images. The worker that finishes
     * decoding first can process the previous bank with its own scratch. */
    bool pipeline = use_ws && opts->stream_slice_align && !opts->pass_chunk_idx &&
                    chunk_comp >= 1024u * 1024u && n_chunks <= PF_MAX_CHUNKS / 2;
    /* Share the configured compressed chunk budget between the banks. */
    if (pipeline) chunk_comp /= 2;
    pool->chunks = pool->storage;

    pool->num_threads = nthreads;
    pool->work_steal = use_ws;
    pool->pass_chunk_idx = opts->pass_chunk_idx;
    if (opts->stream_slice_align > 0 && !opts->pass_chunk_idx && opts->stream_slice_align <= 524288u) {
        size_t target = 262144u;
        size_t cap = (opts->stream_slice_align <= target)
            ? ((target / opts->stream_slice_align) * opts->stream_slice_align)
            : opts->stream_slice_align;
        pool->stream_slice_align = opts->stream_slice_align;
        pool->stream_slice_cap = cap;
    }
    pool->fd = opts->use_pread ? opts->fd : -1;
    pool->file_end_off = opts->file_off + opts->src_len;
    pool->on_chunk = opts->on_chunk;
    pool->user_ctx = opts->ctx;

    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->cond_work, NULL);
    pthread_cond_init(&pool->cond_main, NULL);
    pthread_cond_init(&pool->cond_bar, NULL);

    for (int k = 0; k < n_chunks; k++) {
        pool->chunks[k].thread_idx = k;
        if (pipeline) pool->storage[n_chunks + k].thread_idx = k;
    }
    for (int t = 0; t < nthreads; t++) {
        uint8_t *rmap = (uint8_t *)malloc(65536u + 4u);
        if (!rmap) {
            for (int j = 0; j < t; j++) { free(pool->worker_rmap[j]); free(pool->worker_slice[j]); }
            pthread_mutex_destroy(&pool->mu);
            pthread_cond_destroy(&pool->cond_work);
            pthread_cond_destroy(&pool->cond_main);
            pthread_cond_destroy(&pool->cond_bar);
            free(pool);
            return -1;
        }
        for (int v = 0; v < 256; v++) rmap[v] = (uint8_t)v;
        memset(rmap + 65536u, 0, 4u);
        pool->worker_rmap[t] = rmap;
        if (pool->stream_slice_cap > 0) {
            pool->worker_slice[t] = (uint8_t *)malloc(pool->stream_slice_cap);
        }
    }

    size_t sub_chunk = use_ws ? ((chunk_comp * 2u) / 3u) : chunk_comp;
    /* 64 KB sub-chunks keep the per-wave decode/scan buffers cache-friendly
     * and lower peak RSS without changing the parallel schedule. */
    if (sub_chunk < 32u * 1024u) sub_chunk = 32u * 1024u;
    /* Thread 0 decodes the wave's first chunk from a real dictionary with the
     * same u8 decoder kernel at the same speed as the speculative chunks, so
     * it gets the same compressed size as every other chunk. */
    size_t t0_chunk = use_ws ? (sub_chunk / 4u) : (sub_chunk + sub_chunk / 4u);
    if (t0_chunk < 64u * 1024u) t0_chunk = sub_chunk < (64u * 1024u) ? sub_chunk : (64u * 1024u);
    size_t wave_comp_bytes = t0_chunk + (size_t)(n_chunks - 1) * sub_chunk;
    size_t wave_in_cap = wave_comp_bytes + PF_TAIL_BYTES + 256u * 1024u;

    pf_async_reader reader;
    memset(&reader, 0, sizeof(reader));
    bool use_async_reader = false;
    uint8_t *pread_fallback = NULL;

    if (opts->use_pread) {
        reader.fd = opts->fd;
        reader.file_off = opts->file_off;
        reader.src_len = opts->src_len;
        reader.buf_cap = wave_in_cap;
        reader.bufs[0] = (uint8_t *)malloc(wave_in_cap);
        reader.bufs[1] = (uint8_t *)malloc(wave_in_cap);
        pthread_mutex_init(&reader.mu, NULL);
        pthread_cond_init(&reader.cond_req, NULL);
        pthread_cond_init(&reader.cond_done, NULL);
        if (reader.bufs[0] && reader.bufs[1] &&
            pthread_create(&reader.tid, NULL, pf_reader_thread, &reader) == 0) {
            use_async_reader = true;
            pf_reader_request(&reader, 2u, 0);
        } else {
            free(reader.bufs[0]);
            free(reader.bufs[1]);
            pthread_mutex_destroy(&reader.mu);
            pthread_cond_destroy(&reader.cond_req);
            pthread_cond_destroy(&reader.cond_done);
            pread_fallback = (uint8_t *)malloc(wave_in_cap);
            if (!pread_fallback) {
                for (int t = 0; t < nthreads; t++) { free(pool->worker_rmap[t]); free(pool->worker_slice[t]); }
                pthread_mutex_destroy(&pool->mu);
                pthread_cond_destroy(&pool->cond_work);
                pthread_cond_destroy(&pool->cond_main);
                pthread_cond_destroy(&pool->cond_bar);
                free(pool);
                return -1;
            }
        }
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512u * 1024u);

    pf_worker_arg wargs[PF_MAX_THREADS];
    int spawned = 0;
    for (int t = 1; t < nthreads; t++) {
        wargs[t].pool = pool;
        wargs[t].t = t;
        if (pthread_create(&pool->tids[t], &attr, pf_worker_main, &wargs[t]) != 0) {
            break;
        }
        spawned++;
    }
    pthread_attr_destroy(&attr);

    if (spawned != nthreads - 1) {
        pthread_mutex_lock(&pool->mu);
        pool->phase = PF_PHASE_EXIT;
        pthread_cond_broadcast(&pool->cond_work);
        pthread_mutex_unlock(&pool->mu);
        for (int t = 1; t <= spawned; t++) pthread_join(pool->tids[t], NULL);
        if (use_async_reader) {
            pthread_mutex_lock(&reader.mu);
            reader.stop = true;
            pthread_cond_signal(&reader.cond_req);
            pthread_mutex_unlock(&reader.mu);
            pthread_join(reader.tid, NULL);
            free(reader.bufs[0]);
            free(reader.bufs[1]);
            pthread_mutex_destroy(&reader.mu);
            pthread_cond_destroy(&reader.cond_req);
            pthread_cond_destroy(&reader.cond_done);
        }
        free(pread_fallback);
        for (int t = 0; t < nthreads; t++) { free(pool->worker_rmap[t]); free(pool->worker_slice[t]); }
        pthread_mutex_destroy(&pool->mu);
        pthread_cond_destroy(&pool->cond_work);
        pthread_cond_destroy(&pool->cond_main);
        pthread_cond_destroy(&pool->cond_bar);
        free(pool);
        return -1;
    }

    uint64_t global_bit = 16ULL;
    uint64_t global_out = 0;
    uint64_t total_bits_limit = (uint64_t)opts->src_len * 8ULL;
    int final_rc = 0;
    int cur_slot = 0;

    for (;;) {
        size_t wave_byte_off = (size_t)(global_bit >> 3);
        if (wave_byte_off >= opts->src_len) {
            final_rc = -1;
            break;
        }
        size_t rem_bytes = opts->src_len - wave_byte_off;

        if (opts->use_pread) {
            if (use_async_reader) {
                size_t got_off = 0;
                ssize_t got = pf_reader_wait(&reader, &got_off);
                if (got < 0) { final_rc = -1; break; }
                if (got > 0 && wave_byte_off >= got_off && wave_byte_off < got_off + (size_t)got) {
                    size_t delta = wave_byte_off - got_off;
                    size_t avail = (size_t)got - delta;
                    size_t min_need = rem_bytes < (wave_comp_bytes + PF_TAIL_BYTES)
                                        ? rem_bytes : (wave_comp_bytes + PF_TAIL_BYTES);
                    if (avail >= min_need) {
                        pool->wave_buf = reader.bufs[cur_slot] + delta;
                        pool->wave_buf_len = avail;
                    } else {
                        size_t read_len = rem_bytes < wave_in_cap ? rem_bytes : wave_in_cap;
                        ssize_t r2 = pf_pread_exact(opts->fd, reader.bufs[cur_slot], read_len,
                                                    opts->file_off + wave_byte_off);
                        if (r2 <= 0) { final_rc = -1; break; }
                        pool->wave_buf = reader.bufs[cur_slot];
                        pool->wave_buf_len = (size_t)r2;
                    }
                } else {
                    size_t read_len = rem_bytes < wave_in_cap ? rem_bytes : wave_in_cap;
                    ssize_t r2 = pf_pread_exact(opts->fd, reader.bufs[cur_slot], read_len,
                                                opts->file_off + wave_byte_off);
                    if (r2 <= 0) { final_rc = -1; break; }
                    pool->wave_buf = reader.bufs[cur_slot];
                    pool->wave_buf_len = (size_t)r2;
                }
                pool->file_buf_base_off = opts->file_off + wave_byte_off;

                /* Prefetch next wave asynchronously while workers decode current wave! */
                int next_slot = 1 - cur_slot;
                size_t next_prefetch_off = wave_byte_off + wave_comp_bytes;
                if (next_prefetch_off < opts->src_len) {
                    pf_reader_request(&reader, next_prefetch_off, next_slot);
                } else {
                    pf_reader_request(&reader, opts->src_len, next_slot);
                }
            } else {
                size_t read_len = rem_bytes < wave_in_cap ? rem_bytes : wave_in_cap;
                ssize_t got = pf_pread_exact(opts->fd, pread_fallback, read_len,
                                             opts->file_off + wave_byte_off);
                if (got <= 0) { final_rc = -1; break; }
                pool->wave_buf = pread_fallback;
                pool->wave_buf_len = (size_t)got;
                pool->file_buf_base_off = opts->file_off + wave_byte_off;
            }
        } else {
            pool->wave_buf = opts->src + wave_byte_off;
            pool->wave_buf_len = rem_bytes;
            pool->file_buf_base_off = 0;
        }

        size_t start_rel_bit = (size_t)(global_bit & 7ULL);
        int k_act = 1;
        size_t min_tail = sub_chunk < (256u * 1024u) ? sub_chunk : (256u * 1024u);
        if (rem_bytes <= t0_chunk + min_tail) {
            k_act = 1;
        } else {
            for (int k = 1; k < n_chunks; k++) {
                size_t cand_off = t0_chunk + (size_t)(k - 1) * sub_chunk;
                if (cand_off + min_tail < rem_bytes) {
                    k_act = k + 1;
                } else {
                    break;
                }
            }
        }
        pool->k_act = k_act;
        pool->t_act = (k_act < nthreads) ? k_act : nthreads;

        size_t wave_target_byte = t0_chunk + (size_t)(k_act - 1) * sub_chunk;
        if (wave_target_byte > rem_bytes) wave_target_byte = rem_bytes;
        pool->wave_target_bit = wave_target_byte * 8u;
        if (k_act == n_chunks && wave_comp_bytes > pool->wave_buf_len) {
            pool->wave_target_bit = pool->wave_buf_len * 8u;
        }

        pool->chunks[0].cand_found = true;
        pool->chunks[0].cand_bit = start_rel_bit;
        for (int k = 1; k < k_act; k++) {
            pool->chunks[k].target_bit = start_rel_bit + (t0_chunk + (size_t)(k - 1) * sub_chunk) * 8u;
        }

        atomic_store_explicit(&pool->next_find, 1, memory_order_relaxed);
        atomic_store_explicit(&pool->next_dec, 1, memory_order_relaxed);
        if (pool->t_act > 1) pool->wave_bar_target = pool->bar_gen + 1u;
        pf_dispatch_phase(pool, PF_PHASE_DECODE);
        /* Workers have joined. Only the previous wave is visible to the
         * consumer; global_out still describes that wave, not the new one. */
        if (pool->consume_count) {
            if (pool->consume_err) { final_rc = -1; break; }
            int rc = opts->on_wave ? opts->on_wave(global_out, opts->ctx) : 0;
            if (rc) { final_rc = rc == 2 ? 0 : -1; break; }
            pool->consume_count = 0;
        }

        size_t cur_expected_bit = start_rel_bit;
        bool wave_stream_end = false;
        size_t wave_end_rel_bit = 0;

        for (int k = 0; k < k_act; k++) {
            pf_chunk_state *c = &pool->chunks[k];
            if (wave_stream_end) {
                c->absorbed = true;
                continue;
            }
            if (k > 0 && (!c->cand_found || c->cand_bit < cur_expected_bit)) {
                c->absorbed = true;
                continue;
            }
            if (k > 0 && c->cand_bit > cur_expected_bit) {
                final_rc = -1;
                break;
            }
            if (c->err != 0) {
                final_rc = -1;
                break;
            }

            c->prev_win_copy_len = pool->prev_win_len;
            if (pool->prev_win_len > 0) {
                memcpy(c->prev_win_copy, pool->prev_win, pool->prev_win_len);
            }

            c->global_off = global_out;
            global_out += (uint64_t)c->out_len;

            if (c->out_len >= PF_WIN_SIZE) {
                size_t tail_off = c->out_len - PF_WIN_SIZE;
                if (c->used_zng && tail_off >= c->spec_prefix_len) {
                    memcpy(pool->prev_win, c->out_buf + tail_off, PF_WIN_SIZE);
                } else {
                    uint8_t *rmap = pool->worker_rmap[0];
                    size_t wvs = PF_WIN_SIZE - c->prev_win_copy_len;
                    if (wvs > 0) memset(rmap + 0x8000u, 0, wvs);
                    if (c->prev_win_copy_len > 0) {
                        memcpy(rmap + 0x8000u + wvs, c->prev_win_copy, c->prev_win_copy_len);
                    }
                    if (c->used_zng) {
                        for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                            size_t idx = tail_off + i;
                            pool->prev_win[i] = (idx < c->spec_prefix_len) ? rmap[c->spec_buf[idx]] : c->out_buf[idx];
                        }
                    } else {
                        const uint16_t *tp = c->spec_buf + tail_off;
                        uint8_t *pw = pool->prev_win;
                        for (size_t i = 0; i < PF_WIN_SIZE; i += 8u) {
                            uint64_t o = (uint64_t)rmap[tp[i + 0u]]
                                       | ((uint64_t)rmap[tp[i + 1u]] << 8)
                                       | ((uint64_t)rmap[tp[i + 2u]] << 16)
                                       | ((uint64_t)rmap[tp[i + 3u]] << 24)
                                       | ((uint64_t)rmap[tp[i + 4u]] << 32)
                                       | ((uint64_t)rmap[tp[i + 5u]] << 40)
                                       | ((uint64_t)rmap[tp[i + 6u]] << 48)
                                       | ((uint64_t)rmap[tp[i + 7u]] << 56);
                            memcpy(pw + i, &o, 8u);
                        }
                    }
                }
                pool->prev_win_len = PF_WIN_SIZE;
            } else if (c->out_len > 0) {
                size_t keep = PF_WIN_SIZE - c->out_len;
                if (keep > pool->prev_win_len) keep = pool->prev_win_len;
                if (keep > 0) {
                    memmove(pool->prev_win, pool->prev_win + pool->prev_win_len - keep, keep);
                }
                if (c->used_zng) {
                    for (size_t i = 0; i < c->out_len; i++) {
                        pool->prev_win[keep + i] = (i < c->spec_prefix_len)
                            ? pf_resolve_elem(c->spec_buf[i], c->prev_win_copy, c->prev_win_copy_len)
                            : c->out_buf[i];
                    }
                } else {
                    for (size_t i = 0; i < c->out_len; i++) {
                        pool->prev_win[keep + i] = pf_resolve_elem(c->spec_buf[i],
                                                                 c->prev_win_copy, c->prev_win_copy_len);
                    }
                }
                pool->prev_win_len = keep + c->out_len;
            }

            cur_expected_bit = c->end_bit;
            wave_end_rel_bit = c->end_bit;
            if (c->hit_stream_end) {
                wave_stream_end = true;
            }
        }

        if (final_rc != 0) break;

        pool->consume = pool->chunks;
        pool->consume_count = k_act;
        pool->consume_err = 0;
        atomic_store_explicit(&pool->next_cons, 0, memory_order_relaxed);
        /* Never queue the last or a partial wave: drain it synchronously.
         * The dictionary above was copied before either bank can be reused. */
        if (pipeline && !wave_stream_end && k_act == n_chunks &&
            rem_bytes > 2 * wave_comp_bytes + PF_TAIL_BYTES) {
            pool->chunks = pool->chunks == pool->storage ? pool->storage + n_chunks : pool->storage;
        } else {
            pf_dispatch_phase(pool, PF_PHASE_CONSUME);
            pool->consume_count = 0;
            if (pool->consume_err) { final_rc = -1; break; }
            int rc = opts->on_wave ? opts->on_wave(global_out, opts->ctx) : 0;
            if (rc) { final_rc = rc == 2 ? 0 : -1; break; }
        }

        size_t keep_out = chunk_comp * 16u;
        if (keep_out < 1u * 1024u * 1024u) keep_out = 1u * 1024u * 1024u;
        if (keep_out > 12u * 1024u * 1024u) keep_out = 12u * 1024u * 1024u;
        size_t keep_spec = keep_out / 2u;
        /* Trim the idle bank only, never the queued output. */
        for (int k = 0; k < n_chunks; k++) {
            pf_chunk_state *c = &pool->chunks[k];
            if (c->out_cap > keep_out * 2u) {
                uint8_t *shrunk = (uint8_t *)realloc(c->out_raw, PF_WIN_SIZE + keep_out + 32u);
                if (shrunk) { c->out_raw = shrunk; c->out_buf = shrunk + PF_WIN_SIZE; c->out_cap = keep_out; }
            }
            if (c->spec_cap > keep_spec * 2u) {
                uint16_t *shrunk = (uint16_t *)realloc(c->spec_raw, (PF_WIN_SIZE + keep_spec + 32u) * sizeof(uint16_t));
                if (shrunk) { c->spec_raw = shrunk; c->spec_buf = shrunk + PF_WIN_SIZE; c->spec_cap = keep_spec; }
            }
        }

        cur_slot = 1 - cur_slot;
        if (wave_stream_end) break;

        global_bit = (uint64_t)wave_byte_off * 8ULL + (uint64_t)wave_end_rel_bit;
        if (global_bit >= total_bits_limit) {
            final_rc = -1;
            break;
        }
    }

    if (use_async_reader) {
        size_t dummy_off = 0;
        /* Drain any in-flight prefetch before stopping */
        pthread_mutex_lock(&reader.mu);
        bool busy = reader.has_req || !reader.has_ready;
        pthread_mutex_unlock(&reader.mu);
        if (busy && final_rc == 0) {
            (void)pf_reader_wait(&reader, &dummy_off);
        }
        pthread_mutex_lock(&reader.mu);
        reader.stop = true;
        pthread_cond_signal(&reader.cond_req);
        pthread_mutex_unlock(&reader.mu);
        pthread_join(reader.tid, NULL);
        free(reader.bufs[0]);
        free(reader.bufs[1]);
        pthread_mutex_destroy(&reader.mu);
        pthread_cond_destroy(&reader.cond_req);
        pthread_cond_destroy(&reader.cond_done);
    }
    free(pread_fallback);

    pthread_mutex_lock(&pool->mu);
    pool->phase = PF_PHASE_EXIT;
    pthread_cond_broadcast(&pool->cond_work);
    pthread_mutex_unlock(&pool->mu);

    for (int t = 1; t < nthreads; t++) {
        pthread_join(pool->tids[t], NULL);
    }

    for (int k = 0; k < (pipeline ? 2 * n_chunks : n_chunks); k++) {
        free(pool->storage[k].spec_raw);
        free(pool->storage[k].out_raw);
    }
    for (int t = 0; t < nthreads; t++) {
        free(pool->worker_rmap[t]);
        free(pool->worker_slice[t]);
    }
    pthread_mutex_destroy(&pool->mu);
    pthread_cond_destroy(&pool->cond_work);
    pthread_cond_destroy(&pool->cond_main);
    pthread_cond_destroy(&pool->cond_bar);
    free(pool);

    if (total_out_bytes) *total_out_bytes = global_out;
    return final_rc;
}

int bp_fast_zlib_inflate_into(const uint8_t *src, size_t src_len,
                              uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (!src || !dst || !out_len || src_len < 6u) return -1;
    uint8_t cmf = src[0], flg = src[1];
    if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) return 1;
    if ((((unsigned)cmf << 8) | (unsigned)flg) % 31u != 0u) return 1;
    if (flg & 0x20u) return 1; /* preset dictionary -> fallback */

    pthread_once(&pf_fixed_once, pf_init_fixed_trees);

    const uint8_t *buf = src + 2u;
    size_t buf_len = src_len - 2u;
    size_t bit_limit = buf_len * 8u;
    size_t pos = 0;
    size_t out_pos = 0;

    pf_huff_pair dyn_huff;

    for (;;) {
        if (pos + 3u > bit_limit) return -1;
        uint32_t hdr = pf_read_bits(buf, buf_len, &pos, bit_limit, 3);
        if (hdr == UINT32_MAX) return -1;
        unsigned bfinal = hdr & 1u;
        unsigned btype  = (hdr >> 1) & 3u;
        if (btype == 3u) return -1;

        if (btype == 0u) {
            size_t byte_p = (pos + 7u) >> 3;
            if (byte_p + 4u > buf_len) return -1;
            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
            if (slen != (uint16_t)(~snlen)) return -1;
            byte_p += 4u;
            if (byte_p + (size_t)slen > buf_len) return -1;
            if (out_pos + (size_t)slen > dst_cap) return 1;
            memcpy(dst + out_pos, buf + byte_p, slen);
            out_pos += slen;
            pos = (byte_p + (size_t)slen) * 8u;
        } else {
            const pf_huff_pair *hp = &pf_fixed_huff_lit2;
            if (btype == 2u) {
                if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &dyn_huff) != 0) {
                    return -1;
                }
                pf_pack_lit_pairs(dyn_huff.ltab, dyn_huff.lit_min_len);
                hp = &dyn_huff;
            }

            const uint32_t * restrict ltab = hp->ltab;
            const uint32_t * restrict dtab = hp->dtab;
            const uint8_t *in_p = buf + (pos >> 3);
            const uint8_t *in_end = buf + buf_len;
            const uint8_t *in_safe_end = (buf_len >= 16u) ? (in_end - 16u) : buf;
            unsigned bit_rem = (unsigned)(pos & 7u);
            uint64_t bb = 0;
            int cnt = 0;
            if (in_p + 8 <= in_end) {
                if (bit_rem == 0u) {
                    bb = pf_load_le64(in_p);
                    in_p += 7;
                    cnt = 56;
                } else {
                    bb = pf_load_le64(in_p) >> bit_rem;
                    in_p += 8;
                    cnt = 64 - (int)bit_rem;
                }
            } else {
                size_t rem = (in_p < in_end) ? (size_t)(in_end - in_p) : 0;
                uint64_t w = 0;
                for (size_t i = 0; i < rem; i++) w |= (uint64_t)in_p[i] << (i * 8u);
                bb = w >> bit_rem;
                in_p += rem;
                cnt = (int)(rem * 8u) - (int)bit_rem;
                if (cnt < 0) cnt = 0;
            }

            uint8_t *out_p = dst + out_pos;
            uint8_t *out_safe_end = dst + ((dst_cap >= 320u) ? (dst_cap - 320u) : 0u);
            int frc = pf_u8_checked_fast_block(hp, &in_p, in_safe_end, dst, &out_p, out_safe_end, &bb, &cnt);
            if (PF_UNLIKELY(frc < 0)) return -1;
            out_pos = (size_t)(out_p - dst);
            if (frc > 0) goto single_block_done;
            if (cnt < 64) bb &= (1ULL << cnt) - 1ULL;

            /* Careful tail near end of input or output buffer */
            for (;;) {
                if (cnt < 56) {
                    if (in_p + 8 <= in_end) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    } else {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                }
                uint32_t te = pf_lookup_lit(ltab, bb);
                if (te == 0) return -1;
                if (te & PF_ENTRY_LIT) {
                    int tlen = (int)(uint8_t)te;
                    if (cnt < tlen) return -1;
                    bb >>= tlen;
                    cnt -= tlen;
                    unsigned nlit = (te >> 24) & 3u;
                    if (nlit == 0u) nlit = 1u;
                    if (out_pos + (size_t)nlit > dst_cap) return 1;
                    dst[out_pos++] = (uint8_t)(te >> 8);
                    if (nlit == 2u) dst[out_pos++] = (uint8_t)(te >> 16);
                } else if (te & PF_ENTRY_EOB) {
                    int tlen = (int)(uint8_t)te;
                    if (cnt < tlen) return -1;
                    bb >>= tlen;
                    cnt -= tlen;
                    break;
                } else {
                    uint32_t ltot = (uint8_t)te;
                    uint32_t llen = (uint8_t)(te >> 8);
                    uint32_t lex = ltot - llen;
                    uint32_t lbase = te >> 16;
                    if (cnt < (int)ltot) return -1;
                    uint32_t mlen = lbase + (uint32_t)((bb >> llen) & ((1ULL << lex) - 1ULL));
                    bb >>= ltot;
                    cnt -= (int)ltot;
                    if (hp->dist_nz == 0) return -1;
                    if (cnt < 28) {
                        while (cnt <= 56 && in_p < in_end) {
                            bb |= (uint64_t)(*in_p++) << cnt;
                            cnt += 8;
                        }
                    }
                    uint32_t de = pf_lookup_dist(dtab, bb);
                    if (de == 0) return -1;
                    uint32_t dtot = (uint8_t)de;
                    uint32_t dlen = (uint8_t)(de >> 8);
                    uint32_t dex = dtot - dlen;
                    uint32_t dbase = de >> 16;
                    if (cnt < (int)dtot) return -1;
                    uint32_t dist = dbase + (uint32_t)((bb >> dlen) & ((1ULL << dex) - 1ULL));
                    bb >>= dtot;
                    cnt -= (int)dtot;
                    if (dist > out_pos) return -1;
                    if (out_pos + mlen > dst_cap) return 1;
                    uint8_t *dst_p = dst + out_pos;
                    const uint8_t *src_p = dst_p - dist;
                    for (uint32_t k = 0; k < mlen; k++) dst_p[k] = src_p[k];
                    out_pos += mlen;
                }
            }
single_block_done:
            pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
        }

        if (bfinal) {
            *out_len = out_pos;
            return 0;
        }
    }
}
