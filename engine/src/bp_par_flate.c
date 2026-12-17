#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bp_par_flate.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__AVX2__)
#include <immintrin.h>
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
#define PF_DEFAULT_CHUNK_COMP (1024u * 1024u)
#define PF_SEARCH_BITS        (256u * 1024u * 8u)
#define PF_TAIL_BYTES         (1024u * 1024u)
#define PF_WIN_SIZE           32768u
#define PF_LIT_BITS           11
#define PF_LIT_SIZE           (1u << PF_LIT_BITS)
#define PF_LIT_MASK           (PF_LIT_SIZE - 1u)
#define PF_LIT_MAX            (PF_LIT_SIZE + 2560u)
#define PF_DIST_BITS          9
#define PF_DIST_SIZE          (1u << PF_DIST_BITS)
#define PF_DIST_MASK          (PF_DIST_SIZE - 1u)
#define PF_DIST_MAX           (PF_DIST_SIZE + 1024u)
#define PF_MARKER_BIT         0x8000u

#define PF_ENTRY_LIT          0x80000000u
#define PF_ENTRY_SUB          0x40000000u
#define PF_ENTRY_EOB          0x20000000u

#if defined(__GNUC__) || defined(__clang__)
#define PF_LIKELY(x)   __builtin_expect(!!(x), 1)
#define PF_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define PF_LIKELY(x)   (x)
#define PF_UNLIKELY(x) (x)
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
    memset(h->table, 0, sizeof(h->table));
    for (int sym = 0; sym < num_syms; sym++) {
        int len = lens[sym];
        if (len == 0) continue;
        uint32_t c = nc[len]++;
        uint32_t rev = 0;
        for (int k = 0; k < len; k++) rev = (rev << 1) | ((c >> k) & 1u);
        uint16_t entry = (uint16_t)(((uint32_t)sym << 4) | (uint32_t)len);
        uint32_t step = 1u << len;
        for (uint32_t idx = rev; idx < 128u; idx += step) {
            h->table[idx] = entry;
        }
    }
    return 0;
}

typedef struct pf_lit_huff {
    uint32_t table[PF_LIT_MAX];
    int      non_zero;
} pf_lit_huff;

typedef struct pf_dist_huff {
    uint32_t table[PF_DIST_MAX];
    int      non_zero;
} pf_dist_huff;

static inline uint32_t pf_bitrev(uint32_t c, int len) {
    uint32_t rev = 0;
    for (int k = 0; k < len; k++) rev = (rev << 1) | ((c >> k) & 1u);
    return rev;
}

static inline uint32_t pf_encode_litlen(int sym, int len) {
    if (sym < 256) {
        return PF_ENTRY_LIT | ((uint32_t)sym << 8) | (uint32_t)len;
    }
    if (sym == 256) {
        return PF_ENTRY_EOB | (uint32_t)len;
    }
    if (sym <= 285) {
        int lidx = sym - 257;
        return ((uint32_t)pf_len_base[lidx] << 16) |
               ((uint32_t)pf_len_extra[lidx] << 8) | (uint32_t)len;
    }
    return 0u;
}

static inline uint32_t pf_encode_dist(int dsym, int len) {
    if (dsym <= 29) {
        return ((uint32_t)pf_dist_base[dsym] << 16) |
               ((uint32_t)pf_dist_extra[dsym] << 8) | (uint32_t)len;
    }
    return 0u;
}

static int pf_huff_build_common(uint32_t *table, size_t max_entries, int fast_bits,
                                const uint8_t *lens, int num_syms,
                                int mode, bool is_dist, int *non_zero_out) {
    uint16_t bl_count[16] = {0};
    for (int i = 0; i < num_syms; i++) {
        uint8_t l = lens[i];
        if (l > 15u) return -1;
        bl_count[l]++;
    }
    bl_count[0] = 0;

    int left = 1, max_len = 0, non_zero = 0;
    for (int l = 1; l <= 15; l++) {
        if (bl_count[l] > 0) max_len = l;
        non_zero += bl_count[l];
        left = (left << 1) - bl_count[l];
        if (left < 0) return -1;
    }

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
    memset(table, 0, (size_t)fast_size * sizeof(uint32_t));
    if (non_zero == 0) return 0;

    uint32_t nc[16] = {0};
    uint32_t code = 0;
    for (int b = 1; b <= 15; b++) {
        code = (code + bl_count[b - 1]) << 1;
        nc[b] = code;
    }

    uint8_t sub_max_len[PF_LIT_SIZE];
    if (max_len > fast_bits) {
        memset(sub_max_len, 0, fast_size);
    }

    uint32_t codes[288];
    for (int sym = 0; sym < num_syms; sym++) {
        int len = lens[sym];
        if (len == 0) { codes[sym] = 0; continue; }
        uint32_t c = nc[len]++;
        uint32_t rev = pf_bitrev(c, len);
        codes[sym] = rev;
        if (len <= fast_bits) {
            uint32_t entry = is_dist ? pf_encode_dist(sym, len) : pf_encode_litlen(sym, len);
            uint32_t step = 1u << len;
            for (uint32_t idx = rev; idx < fast_size; idx += step) {
                table[idx] = entry;
            }
        } else {
            uint32_t pfx = rev & fast_mask;
            if ((uint8_t)len > sub_max_len[pfx]) sub_max_len[pfx] = (uint8_t)len;
        }
    }

    if (max_len > fast_bits) {
        uint32_t next_sub = fast_size;
        uint32_t sub_flag = is_dist ? PF_ENTRY_LIT : PF_ENTRY_SUB;
        for (uint32_t pfx = 0; pfx < fast_size; pfx++) {
            uint8_t sml = sub_max_len[pfx];
            if (sml == 0) continue;
            uint32_t sb = (uint32_t)(sml - fast_bits);
            uint32_t sz = 1u << sb;
            if (next_sub + sz > max_entries) return -1;
            table[pfx] = sub_flag | (next_sub << 16) | sb;
            memset(table + next_sub, 0, sz * sizeof(uint32_t));
            next_sub += sz;
        }
        for (int sym = 0; sym < num_syms; sym++) {
            int len = lens[sym];
            if (len <= fast_bits) continue;
            uint32_t rev = codes[sym];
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

static pf_lit_huff  pf_fixed_lit;
static pf_dist_huff pf_fixed_dist;
static pthread_once_t pf_fixed_once = PTHREAD_ONCE_INIT;

static void pf_init_fixed_trees(void) {
    uint8_t lit_lens[288];
    uint8_t dist_lens[32];
    for (int i = 0; i <= 143; i++) lit_lens[i] = 8;
    for (int i = 144; i <= 255; i++) lit_lens[i] = 9;
    for (int i = 256; i <= 279; i++) lit_lens[i] = 7;
    for (int i = 280; i <= 287; i++) lit_lens[i] = 8;
    for (int i = 0; i < 32; i++) dist_lens[i] = 5;
    pf_huff_build_common(pf_fixed_lit.table, PF_LIT_MAX, PF_LIT_BITS,
                         lit_lens, 288, 2, false, &pf_fixed_lit.non_zero);
    pf_huff_build_common(pf_fixed_dist.table, PF_DIST_MAX, PF_DIST_BITS,
                         dist_lens, 32, 1, true, &pf_fixed_dist.non_zero);
}

static int pf_parse_dynamic_trees(const uint8_t *buf, size_t buf_len,
                                  size_t *bit_pos, size_t bit_limit,
                                  pf_lit_huff *lit_h, pf_dist_huff *dist_h) {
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

    if (lens[256] == 0) return -1;
    if (pf_huff_build_common(lit_h->table, PF_LIT_MAX, PF_LIT_BITS,
                             lens, hlit, 2, false, &lit_h->non_zero) != 0) return -1;
    if (pf_huff_build_common(dist_h->table, PF_DIST_MAX, PF_DIST_BITS,
                             lens + hlit, hdist, 1, true, &dist_h->non_zero) != 0) return -1;
    return 0;
}

/* ==================== RFC 1951 Block Finder ==================== */

static inline uint32_t pf_lookup_lit(const uint32_t *tab, uint64_t bb) {
    uint32_t e = tab[bb & PF_LIT_MASK];
    if (PF_UNLIKELY(e & PF_ENTRY_SUB)) {
        uint32_t sb = e & 15u;
        uint32_t soff = (e >> 16) & 0x3FFFu;
        e = tab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
    }
    return e;
}

static inline uint32_t pf_lookup_dist(const uint32_t *tab, uint64_t bb) {
    uint32_t e = tab[bb & PF_DIST_MASK];
    if (PF_UNLIKELY(e & PF_ENTRY_LIT)) {
        uint32_t sb = e & 15u;
        uint32_t soff = (e >> 16) & 0x3FFFu;
        e = tab[soff + ((bb >> PF_DIST_BITS) & ((1u << sb) - 1u))];
    }
    return e;
}

static bool pf_verify_block(const uint8_t *buf, size_t buf_len, size_t pos, size_t bit_limit,
                            int max_blocks, size_t max_verify_bytes,
                            pf_lit_huff *lit_h, pf_dist_huff *dist_h) {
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

        const pf_lit_huff *lh = &pf_fixed_lit;
        const pf_dist_huff *dh = &pf_fixed_dist;
        if (btype == 2u) {
            if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, lit_h, dist_h) != 0) {
                return false;
            }
            lh = lit_h;
            dh = dist_h;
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
            uint32_t e = pf_lookup_lit(lh->table, bb);
            if (e == 0) return false;
            int len = (int)(e & 15u);
            if (cnt < len) return false;
            bb >>= len;
            cnt -= len;
            if (e & PF_ENTRY_LIT) {
                out_bytes++;
            } else if (e & PF_ENTRY_EOB) {
                break;
            } else {
                uint32_t lex = (e >> 8) & 15u;
                uint32_t lbase = (e >> 16) & 511u;
                if (cnt < (int)lex) return false;
                uint32_t ex = (uint32_t)(bb & ((1ULL << lex) - 1ULL));
                bb >>= lex;
                cnt -= (int)lex;
                if (dh->non_zero == 0) return false;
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
                uint32_t de = pf_lookup_dist(dh->table, bb);
                if (de == 0) return false;
                int dlen = (int)(de & 15u);
                uint32_t dex = (de >> 8) & 15u;
                if (cnt < dlen + (int)dex) return false;
                bb >>= dlen + (int)dex;
                cnt -= dlen + (int)dex;
                out_bytes += lbase + ex;
            }
            if (out_bytes >= max_verify_bytes) return true;
        }
        pos = (size_t)(in_p - buf) * 8u - (size_t)cnt;
        if (bfinal) return true;
    }
    return true;
}

static bool pf_find_deflate_block(const uint8_t *buf, size_t buf_len,
                                  size_t b_start, size_t b_end, size_t *found_bit,
                                  pf_lit_huff *lit_h, pf_dist_huff *dist_h) {
    size_t bit_limit = buf_len * 8u;
    if (b_end > bit_limit) b_end = bit_limit;
    if (b_start >= b_end) return false;

    for (size_t b = b_start; b < b_end; b++) {
        uint64_t w = pf_peek57(buf, buf_len, b);
        uint32_t hdr = (uint32_t)(w & 7u);
        if (hdr == 4u) {
            uint32_t hlit_raw  = (uint32_t)((w >> 3) & 31u);
            uint32_t hdist_raw = (uint32_t)((w >> 8) & 31u);
            if (hlit_raw > 29u || hdist_raw > 29u) continue;
            if (pf_verify_block(buf, buf_len, b, bit_limit, 2, 16384u, lit_h, dist_h)) {
                *found_bit = b;
                return true;
            }
        } else if (hdr == 0u) {
            size_t byte_p = (b + 10u) >> 3;
            unsigned pad_bits = (unsigned)(byte_p * 8u - (b + 3u));
            if (((w >> 3) & ((1ULL << pad_bits) - 1ULL)) != 0) continue;
            if (byte_p + 4u > buf_len) continue;
            uint16_t slen  = (uint16_t)(buf[byte_p] | ((uint16_t)buf[byte_p + 1] << 8));
            uint16_t snlen = (uint16_t)(buf[byte_p + 2] | ((uint16_t)buf[byte_p + 3] << 8));
            if (slen == (uint16_t)(~snlen) && slen >= 128u &&
                byte_p + 4u + (size_t)slen + 4u <= buf_len) {
                if (pf_verify_block(buf, buf_len, (byte_p + 4u + (size_t)slen) * 8u,
                                    bit_limit, 2, 4096u, lit_h, dist_h)) {
                    *found_bit = b;
                    return true;
                }
            }
        }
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

    uint16_t *spec_buf;
    size_t    spec_cap;
    size_t    spec_prefix_len;

    uint8_t  *out_buf;
    size_t    out_cap;
    size_t    out_len;

    pf_lit_huff  lit_h;
    pf_dist_huff dist_h;
    uint8_t      dict_tmp[PF_WIN_SIZE];

    uint8_t   prev_win_copy[PF_WIN_SIZE];
    size_t    prev_win_copy_len;
    uint8_t  *resolve_map;
    uint64_t  global_off;
} pf_chunk_state;

static int pf_ensure_spec_cap(pf_chunk_state *c, size_t need) {
    if (need <= c->spec_cap) return 0;
    size_t ncap = c->spec_cap ? c->spec_cap : (256u * 1024u);
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
        ncap *= 2u;
    }
    uint16_t *nb = (uint16_t *)realloc(c->spec_buf, ncap * sizeof(uint16_t));
    if (!nb) return -1;
    c->spec_buf = nb;
    c->spec_cap = ncap;
    return 0;
}

static int pf_ensure_out_cap(pf_chunk_state *c, size_t need) {
    if (need <= c->out_cap) return 0;
    size_t ncap = c->out_cap ? c->out_cap : (4u * 1024u * 1024u);
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
        ncap *= 2u;
    }
    uint8_t *nb = (uint8_t *)realloc(c->out_buf, ncap);
    if (!nb) return -1;
    c->out_buf = nb;
    c->out_cap = ncap;
    return 0;
}

/* ==================== Zlib-NG / Zlib Block-Mode Decoder ==================== */

static int pf_zng_decode_from(pf_chunk_state *c,
                              const uint8_t *buf, size_t buf_len,
                              size_t start_bit, size_t out_start_pos,
                              const uint8_t *dict, size_t dict_len,
                              const size_t *stop_bits, int stop_start_idx, int n_stops,
                              bool is_last_thread, size_t wave_target_bit,
                              int fd, size_t file_buf_base_off, size_t file_end_off) {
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
    if (!is_last_thread && stop_idx < n_stops && stop_bits[stop_idx] > 0) {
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

/* ==================== Blazing-Fast Speculative Inflate ==================== */

static int pf_spec_and_zng_decode(pf_chunk_state *c,
                                  const uint8_t *buf, size_t buf_len,
                                  size_t start_bit,
                                  const size_t *stop_bits, int n_stops,
                                  bool is_last_thread, size_t wave_target_bit,
                                  int fd, size_t file_buf_base_off, size_t file_end_off) {
    size_t bit_limit = buf_len * 8u;
    size_t pos = start_bit;
    size_t out_pos = 0;
    int64_t last_marker_pos = -1;
    bool track_markers = true;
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
            const pf_lit_huff *lh = &pf_fixed_lit;
            const pf_dist_huff *dh = &pf_fixed_dist;
            if (btype == 2u) {
                if (pf_parse_dynamic_trees(buf, buf_len, &pos, bit_limit, &c->lit_h, &c->dist_h) != 0) {
                    return -1;
                }
                lh = &c->lit_h;
                dh = &c->dist_h;
            }

            if (pf_ensure_spec_cap(c, out_pos + 65536u) != 0) return -1;

            const uint32_t * restrict ltab = lh->table;
            const uint32_t * restrict dtab = dh->table;
            const uint8_t *in_p = buf + (pos >> 3);
            const uint8_t *in_end = buf + buf_len;
            const uint8_t *in_safe_end = (buf_len >= 16u) ? (in_end - 16u) : buf;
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

            if (track_markers && out_pos >= 98304u &&
                last_marker_pos >= (int64_t)out_pos - (int64_t)PF_WIN_SIZE) {
                track_markers = false;
            }

            if (!track_markers && out_pos >= PF_WIN_SIZE) {
                uint16_t *spec = c->spec_buf;
                uint16_t *out_p = spec + out_pos;
                uint16_t *out_safe_end = spec + ((c->spec_cap >= 280u) ? (c->spec_cap - 280u) : 0u);
                while (in_p <= in_safe_end) {
                    if (PF_UNLIKELY(out_p >= out_safe_end)) {
                        out_pos = (size_t)(out_p - spec);
                        if (pf_ensure_spec_cap(c, out_pos + 65536u) != 0) return -1;
                        spec = c->spec_buf;
                        out_p = spec + out_pos;
                        out_safe_end = spec + (c->spec_cap - 280u);
                    }
                    if (cnt < 56) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    }
                    uint32_t e = ltab[bb & PF_LIT_MASK];
                    if (PF_LIKELY((int32_t)e < 0)) {
                        int len = (int)(e & 15u);
                        bb >>= len;
                        cnt -= len;
                        *out_p++ = (uint8_t)(e >> 8);
                        e = ltab[bb & PF_LIT_MASK];
                        if ((int32_t)e < 0) {
                            len = (int)(e & 15u);
                            bb >>= len;
                            cnt -= len;
                            *out_p++ = (uint8_t)(e >> 8);
                            e = ltab[bb & PF_LIT_MASK];
                            if ((int32_t)e < 0) {
                                len = (int)(e & 15u);
                                bb >>= len;
                                cnt -= len;
                                *out_p++ = (uint8_t)(e >> 8);
                                continue;
                            }
                        }
                    }
                    if (PF_UNLIKELY(e & PF_ENTRY_SUB)) {
                        uint32_t sb = e & 15u;
                        uint32_t soff = (e >> 16) & 0x3FFFu;
                        e = ltab[soff + ((bb >> PF_LIT_BITS) & ((1u << sb) - 1u))];
                        if ((int32_t)e < 0) {
                            int len = (int)(e & 15u);
                            bb >>= len;
                            cnt -= len;
                            *out_p++ = (uint8_t)(e >> 8);
                            continue;
                        }
                    }
                    if (PF_UNLIKELY(e == 0)) return -1;
                    if (PF_UNLIKELY(e & PF_ENTRY_EOB)) {
                        int len = (int)(e & 15u);
                        bb >>= len;
                        cnt -= len;
                        out_pos = (size_t)(out_p - spec);
                        goto block_done;
                    }
                    int llen = (int)(e & 15u);
                    uint32_t lex = (e >> 8) & 15u;
                    uint32_t lbase = (e >> 16) & 511u;
                    bb >>= llen;
                    cnt -= llen;
                    uint32_t mlen = lbase + (uint32_t)(bb & ((1ULL << lex) - 1ULL));
                    bb >>= lex;
                    cnt -= (int)lex;

                    if (PF_UNLIKELY(dh->non_zero == 0)) return -1;
                    if (cnt < 28) {
                        bb |= pf_load_le64(in_p) << cnt;
                        in_p += (63 - cnt) >> 3;
                        cnt |= 56;
                    }
                    uint32_t de = dtab[bb & PF_DIST_MASK];
                    if (PF_UNLIKELY(de & PF_ENTRY_LIT)) {
                        uint32_t sb = de & 15u;
                        uint32_t soff = (de >> 16) & 0x3FFFu;
                        de = dtab[soff + ((bb >> PF_DIST_BITS) & ((1u << sb) - 1u))];
                    }
                    if (PF_UNLIKELY(de == 0)) return -1;
                    int dlen = (int)(de & 15u);
                    uint32_t dex = (de >> 8) & 15u;
                    uint32_t dbase = (de >> 16) & 0x7FFFu;
                    bb >>= dlen;
                    cnt -= dlen;
                    uint32_t dist = dbase + (uint32_t)(bb & ((1ULL << dex) - 1ULL));
                    bb >>= dex;
                    cnt -= (int)dex;

                    const uint16_t *src_p = out_p - dist;
                    if (PF_LIKELY(dist >= 8u && mlen <= 8u)) {
                        memcpy(out_p, src_p, 16u);
                    } else if (dist >= mlen) {
                        memcpy(out_p, src_p, (size_t)mlen * sizeof(uint16_t));
                    } else if (dist == 1u) {
                        uint16_t v0 = src_p[0];
                        for (uint32_t k = 0; k < mlen; k++) out_p[k] = v0;
                    } else {
                        for (uint32_t k = 0; k < mlen; k++) out_p[k] = src_p[k];
                    }
                    out_p += mlen;
                }
                out_pos = (size_t)(out_p - spec);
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
                int len = (int)(e & 15u);
                if (PF_UNLIKELY(cnt < len)) return -1;
                bb >>= len;
                cnt -= len;
                if (e & PF_ENTRY_LIT) {
                    c->spec_buf[out_pos++] = (uint8_t)(e >> 8);
                } else if (e & PF_ENTRY_EOB) {
                    break;
                } else {
                    uint32_t lex = (e >> 8) & 15u;
                    uint32_t lbase = (e >> 16) & 511u;
                    if (PF_UNLIKELY(cnt < (int)lex)) return -1;
                    uint32_t ex = (uint32_t)(bb & ((1ULL << lex) - 1ULL));
                    bb >>= lex;
                    cnt -= (int)lex;
                    uint32_t mlen = lbase + ex;

                    if (PF_UNLIKELY(dh->non_zero == 0)) return -1;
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
                    int dlen = (int)(de & 15u);
                    uint32_t dex = (de >> 8) & 15u;
                    uint32_t dbase = (de >> 16) & 0x7FFFu;
                    if (PF_UNLIKELY(cnt < dlen + (int)dex)) return -1;
                    bb >>= dlen;
                    cnt -= dlen;
                    uint32_t dist = dbase + (uint32_t)(bb & ((1ULL << dex) - 1ULL));
                    bb >>= dex;
                    cnt -= (int)dex;

                    int64_t sidx = (int64_t)out_pos - (int64_t)dist;
                    if (PF_UNLIKELY(sidx < -(int64_t)PF_WIN_SIZE)) return -1;

                    uint16_t *dst_p = c->spec_buf + out_pos;
                    if (sidx >= 0) {
                        const uint16_t *src_p = c->spec_buf + sidx;
                        if (!track_markers || sidx > last_marker_pos) {
                            if (dist >= 8u && mlen <= 8u) {
                                memcpy(dst_p, src_p, 16u);
                            } else if (dist >= mlen) {
                                memcpy(dst_p, src_p, (size_t)mlen * sizeof(uint16_t));
                            } else {
                                for (uint32_t k = 0; k < mlen; k++) dst_p[k] = src_p[k];
                            }
                        } else {
                            uint16_t or_acc = 0;
                            for (uint32_t k = 0; k < mlen; k++) {
                                uint16_t v = src_p[k];
                                or_acc |= v;
                                dst_p[k] = v;
                            }
                            if (or_acc & PF_MARKER_BIT) {
                                last_marker_pos = (int64_t)(out_pos + mlen - 1u);
                            }
                        }
                        out_pos += mlen;
                    } else {
                        for (uint32_t k = 0; k < mlen; k++, sidx++) {
                            uint16_t v;
                            if (sidx < 0) {
                                v = (uint16_t)(PF_MARKER_BIT | (uint32_t)((int64_t)PF_WIN_SIZE + sidx));
                                last_marker_pos = (int64_t)out_pos;
                            } else {
                                v = c->spec_buf[sidx];
                                if (v & PF_MARKER_BIT) last_marker_pos = (int64_t)out_pos;
                            }
                            c->spec_buf[out_pos++] = v;
                        }
                    }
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

        if (track_markers && out_pos >= PF_WIN_SIZE &&
            (last_marker_pos < 0 || (int64_t)out_pos - last_marker_pos >= (int64_t)PF_WIN_SIZE)) {
            for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                c->dict_tmp[i] = (uint8_t)c->spec_buf[out_pos - PF_WIN_SIZE + i];
            }
            size_t prefix_len = (last_marker_pos >= 0) ? (size_t)(last_marker_pos + 1) : 0u;
            c->spec_prefix_len = prefix_len;
            if (pf_ensure_out_cap(c, out_pos + 128u * 1024u) != 0) return -1;
            for (size_t i = prefix_len; i < out_pos; i++) {
                c->out_buf[i] = (uint8_t)c->spec_buf[i];
            }
            return pf_zng_decode_from(c, buf, buf_len, pos, out_pos,
                                      c->dict_tmp, PF_WIN_SIZE,
                                      stop_bits, stop_idx, n_stops,
                                      is_last_thread, wave_target_bit,
                                      fd, file_buf_base_off, file_end_off);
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
    pthread_t      tids[PF_MAX_THREADS];
    pf_chunk_state chunks[PF_MAX_THREADS];

    const uint8_t *wave_buf;
    size_t         wave_buf_len;
    size_t         wave_target_bit;
    size_t         stop_bits[PF_MAX_THREADS];
    uint8_t        prev_win[PF_WIN_SIZE];
    size_t         prev_win_len;
    int            fd;
    size_t         file_buf_base_off;
    size_t         file_end_off;
    bp_par_flate_chunk_fn on_chunk;
    void          *user_ctx;
    int            consume_err;

    pthread_mutex_t mu;
    pthread_cond_t  cond_work;
    pthread_cond_t  cond_main;
    pthread_cond_t  cond_bar;
    pf_phase        phase;
    uint64_t        job_seq;
    int             bar_arrived;
    uint64_t        bar_gen;
    int             done_count;
} pf_pool;

static void pf_barrier_wait(pf_pool *pool) {
    pthread_mutex_lock(&pool->mu);
    uint64_t g = pool->bar_gen;
    pool->bar_arrived++;
    if (pool->bar_arrived == pool->t_act) {
        for (int i = 0; i < pool->t_act; i++) {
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

static void pf_run_decode_task(pf_pool *pool, int t) {
    pf_chunk_state *c = &pool->chunks[t];
    c->absorbed = false;
    c->hit_stream_end = false;
    c->used_zng = false;
    c->err = 0;
    c->end_bit = 0;
    c->spec_prefix_len = 0;
    c->out_len = 0;

    if (t > 0) {
        size_t b_start = c->target_bit;
        size_t b_end = b_start + PF_SEARCH_BITS;
        size_t max_b = (t + 1 < pool->t_act) ? pool->chunks[t + 1].target_bit : pool->wave_target_bit;
        if (b_end > max_b) b_end = max_b;
        c->cand_found = pf_find_deflate_block(pool->wave_buf, pool->wave_buf_len,
                                              b_start, b_end, &c->cand_bit,
                                              &c->lit_h, &c->dist_h);
    }

    pf_barrier_wait(pool);

    if (t > 0 && !c->cand_found) return;

    size_t local_stops[PF_MAX_THREADS] = {0};
    for (int i = 0; i < pool->t_act; i++) local_stops[i] = pool->stop_bits[i];

    int first_stop_idx = t + 1;
    while (first_stop_idx < pool->t_act && local_stops[first_stop_idx] == 0) {
        first_stop_idx++;
    }
    bool is_last_active = (first_stop_idx >= pool->t_act);

    if (t == 0) {
        c->err = pf_zng_decode_from(c, pool->wave_buf, pool->wave_buf_len,
                                    c->cand_bit, 0,
                                    pool->prev_win, pool->prev_win_len,
                                    local_stops, first_stop_idx, pool->t_act,
                                    (pool->t_act == 1) || is_last_active,
                                    pool->wave_target_bit,
                                    pool->fd, pool->file_buf_base_off, pool->file_end_off);
    } else {
        c->err = pf_spec_and_zng_decode(c, pool->wave_buf, pool->wave_buf_len,
                                        c->cand_bit,
                                        local_stops, pool->t_act,
                                        (t == pool->t_act - 1) || is_last_active,
                                        pool->wave_target_bit,
                                        pool->fd, pool->file_buf_base_off, pool->file_end_off);
    }
}

static inline uint8_t pf_resolve_elem(uint16_t v, const uint8_t *win, size_t win_len) {
    if (!(v & PF_MARKER_BIT)) return (uint8_t)v;
    size_t widx = (size_t)(v & 0x7FFFu);
    size_t win_valid_start = PF_WIN_SIZE - win_len;
    if (widx < win_valid_start || widx >= PF_WIN_SIZE) return 0;
    return win[widx - win_valid_start];
}

static void pf_run_consume_task(pf_pool *pool, int t) {
    pf_chunk_state *c = &pool->chunks[t];
    if (c->absorbed || c->out_len == 0) return;

    const uint8_t *final_ptr = NULL;
    if (c->used_zng && c->spec_prefix_len == 0) {
        final_ptr = c->out_buf;
    } else {
        uint8_t *map = c->resolve_map;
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
            for (size_t i = 0; i < n; i++) dst[i] = map[src[i]];
            final_ptr = c->out_buf;
        } else {
            const uint16_t *src = c->spec_buf;
            uint8_t *dst = (uint8_t *)c->spec_buf;
            size_t n = c->out_len;
            size_t i = 0;
#if defined(__AVX2__)
            const __m256i hi_mask = _mm256_set1_epi16((short)0x8000);
            for (; i + 32u <= n; i += 32u) {
                __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i));
                __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 16u));
                __m256i vor = _mm256_or_si256(v0, v1);
                if (PF_LIKELY(_mm256_testz_si256(vor, hi_mask))) {
                    /* All 32 elements are literal bytes (0..255): pack in 3 instructions! */
                    __m256i p = _mm256_packus_epi16(v0, v1);
                    p = _mm256_permute4x64_epi64(p, 0xD8);
                    _mm256_storeu_si256((__m256i *)(dst + i), p);
                } else {
                    for (size_t k = 0; k < 32u; k++) dst[i + k] = map[src[i + k]];
                }
            }
#endif
            for (; i + 8u <= n; i += 8u) {
                uint64_t w0 = pf_load_le64((const uint8_t *)(src + i));
                uint64_t w1 = pf_load_le64((const uint8_t *)(src + i + 4u));
                uint32_t p0 = (uint32_t)map[w0 & 0xFFFFu]
                            | ((uint32_t)map[(w0 >> 16) & 0xFFFFu] << 8)
                            | ((uint32_t)map[(w0 >> 32) & 0xFFFFu] << 16)
                            | ((uint32_t)map[w0 >> 48] << 24);
                uint32_t p1 = (uint32_t)map[w1 & 0xFFFFu]
                            | ((uint32_t)map[(w1 >> 16) & 0xFFFFu] << 8)
                            | ((uint32_t)map[(w1 >> 32) & 0xFFFFu] << 16)
                            | ((uint32_t)map[w1 >> 48] << 24);
                uint64_t out64 = (uint64_t)p0 | ((uint64_t)p1 << 32);
                memcpy(dst + i, &out64, 8u);
            }
            for (; i < n; i++) dst[i] = map[src[i]];
            final_ptr = dst;
        }
    }

    if (pool->on_chunk) {
        if (pool->on_chunk(t, c->global_off, final_ptr, c->out_len, pool->user_ctx) != 0) {
            pthread_mutex_lock(&pool->mu);
            pool->consume_err = -1;
            pthread_mutex_unlock(&pool->mu);
        }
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

    pf_pool *pool = (pf_pool *)calloc(1, sizeof(pf_pool));
    if (!pool) return -1;

    pool->num_threads = nthreads;
    pool->fd = opts->use_pread ? opts->fd : -1;
    pool->file_end_off = opts->file_off + opts->src_len;
    pool->on_chunk = opts->on_chunk;
    pool->user_ctx = opts->ctx;

    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->cond_work, NULL);
    pthread_cond_init(&pool->cond_main, NULL);
    pthread_cond_init(&pool->cond_bar, NULL);

    for (int t = 0; t < nthreads; t++) {
        pool->chunks[t].thread_idx = t;
        if (t > 0) {
            uint8_t *rmap = (uint8_t *)malloc(65536u);
            if (!rmap) {
                for (int k = 1; k < t; k++) free(pool->chunks[k].resolve_map);
                pthread_mutex_destroy(&pool->mu);
                pthread_cond_destroy(&pool->cond_work);
                pthread_cond_destroy(&pool->cond_main);
                pthread_cond_destroy(&pool->cond_bar);
                free(pool);
                return -1;
            }
            for (int v = 0; v < 256; v++) rmap[v] = (uint8_t)v;
            pool->chunks[t].resolve_map = rmap;
        }
    }

    /* Thread 0 runs Z_NO_FLUSH + Z_BLOCK slightly faster than spec_inflate (~1.16x) */
    size_t t0_chunk = chunk_comp + chunk_comp / 6u;
    size_t wave_comp_bytes = t0_chunk + (size_t)(nthreads - 1) * chunk_comp;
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
                for (int t = 1; t < nthreads; t++) free(pool->chunks[t].resolve_map);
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
        for (int t = 1; t < nthreads; t++) free(pool->chunks[t].resolve_map);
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
        int t_act = 1;
        if (rem_bytes <= t0_chunk + 256u * 1024u) {
            t_act = 1;
        } else {
            for (int t = 1; t < nthreads; t++) {
                size_t cand_off = t0_chunk + (size_t)(t - 1) * chunk_comp;
                if (cand_off + 256u * 1024u < rem_bytes) {
                    t_act = t + 1;
                } else {
                    break;
                }
            }
        }
        pool->t_act = t_act;

        size_t wave_target_byte = t0_chunk + (size_t)(t_act - 1) * chunk_comp;
        if (wave_target_byte > rem_bytes) wave_target_byte = rem_bytes;
        pool->wave_target_bit = wave_target_byte * 8u;
        if (t_act == nthreads && wave_comp_bytes > pool->wave_buf_len) {
            pool->wave_target_bit = pool->wave_buf_len * 8u;
        }

        pool->chunks[0].cand_found = true;
        pool->chunks[0].cand_bit = start_rel_bit;
        for (int t = 1; t < t_act; t++) {
            pool->chunks[t].target_bit = start_rel_bit + (t0_chunk + (size_t)(t - 1) * chunk_comp) * 8u;
        }

        pf_dispatch_phase(pool, PF_PHASE_DECODE);

        size_t cur_expected_bit = start_rel_bit;
        bool wave_stream_end = false;
        size_t wave_end_rel_bit = 0;

        for (int t = 0; t < t_act; t++) {
            pf_chunk_state *c = &pool->chunks[t];
            if (wave_stream_end) {
                c->absorbed = true;
                continue;
            }
            if (t > 0 && (!c->cand_found || c->cand_bit < cur_expected_bit)) {
                c->absorbed = true;
                continue;
            }
            if (t > 0 && c->cand_bit > cur_expected_bit) {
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
                if (c->used_zng) {
                    for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                        size_t idx = tail_off + i;
                        pool->prev_win[i] = (idx < c->spec_prefix_len)
                            ? pf_resolve_elem(c->spec_buf[idx], c->prev_win_copy, c->prev_win_copy_len)
                            : c->out_buf[idx];
                    }
                } else {
                    for (size_t i = 0; i < PF_WIN_SIZE; i++) {
                        pool->prev_win[i] = pf_resolve_elem(c->spec_buf[tail_off + i],
                                                            c->prev_win_copy, c->prev_win_copy_len);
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

        pool->consume_err = 0;
        pf_dispatch_phase(pool, PF_PHASE_CONSUME);
        if (pool->consume_err != 0) {
            final_rc = -1;
            break;
        }

        if (opts->on_wave) {
            int wrc = opts->on_wave(global_out, opts->ctx);
            if (wrc == 2) {
                final_rc = 0;
                break;
            }
            if (wrc != 0) {
                final_rc = -1;
                break;
            }
        }

        for (int t = 0; t < t_act; t++) {
            pf_chunk_state *c = &pool->chunks[t];
            if (c->out_cap > 24u * 1024u * 1024u) {
                uint8_t *shrunk = (uint8_t *)realloc(c->out_buf, 12u * 1024u * 1024u);
                if (shrunk) { c->out_buf = shrunk; c->out_cap = 12u * 1024u * 1024u; }
            }
            if (c->spec_cap > 12u * 1024u * 1024u) {
                uint16_t *shrunk = (uint16_t *)realloc(c->spec_buf, 6u * 1024u * 1024u * sizeof(uint16_t));
                if (shrunk) { c->spec_buf = shrunk; c->spec_cap = 6u * 1024u * 1024u; }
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

    for (int t = 0; t < nthreads; t++) {
        free(pool->chunks[t].spec_buf);
        free(pool->chunks[t].out_buf);
        free(pool->chunks[t].resolve_map);
    }
    pthread_mutex_destroy(&pool->mu);
    pthread_cond_destroy(&pool->cond_work);
    pthread_cond_destroy(&pool->cond_main);
    pthread_cond_destroy(&pool->cond_bar);
    free(pool);

    if (total_out_bytes) *total_out_bytes = global_out;
    return final_rc;
}
