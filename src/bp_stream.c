/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "bp_internal.h"
#if defined(__linux__) && defined(__GLIBC__)
#include <malloc.h>
#endif
#include "bp_par_flate.h"
#include "bp_pool.h"
#include "bp_jpx.h"
#include "bp_fax.h"
#include "bp_jbig2.h"
#include "bp_icc.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#ifdef BP_HAVE_LIBJPEG
#include <setjmp.h>
#include <jpeglib.h>

typedef struct bp_jpeg_err_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf jmp;
} bp_jpeg_err_mgr;

static void bp_jpeg_err_exit(j_common_ptr cinfo) {
    bp_jpeg_err_mgr *em = (bp_jpeg_err_mgr *)cinfo->err;
    longjmp(em->jmp, 1);
}

static void bp_jpeg_emit_msg(j_common_ptr cinfo, int msg_level) {
    (void)cinfo;
    (void)msg_level;
}

static uint8_t *bp_jpeg_decode_rgb_fast(const uint8_t *src, size_t src_len,
                                        int target_w, int target_h,
                                        int *out_w, int *out_h) {
    struct jpeg_decompress_struct cinfo;
    bp_jpeg_err_mgr jerr;
    uint8_t *volatile out = NULL;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = bp_jpeg_err_exit;
    jerr.pub.emit_message = bp_jpeg_emit_msg;
    if (setjmp(jerr.jmp)) {
        jpeg_destroy_decompress(&cinfo);
        free(out);
        return NULL;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, src, (unsigned long)src_len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }
    if (cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_ISLOW;
    if (target_w > 0 && target_h > 0) {
        /* Downscale in IDCT while preserving >= 2x oversampling for box filtering. */
        if ((int)cinfo.image_width >= target_w * 8 && (int)cinfo.image_height >= target_h * 8) {
            cinfo.scale_num = 1; cinfo.scale_denom = 4;
        } else if ((int)cinfo.image_width >= target_w * 4 && (int)cinfo.image_height >= target_h * 4) {
            cinfo.scale_num = 1; cinfo.scale_denom = 2;
        }
    }
    jpeg_start_decompress(&cinfo);
    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    if (w <= 0 || h <= 0 || cinfo.output_components != 3 ||
        (uint64_t)w * (uint64_t)h > (uint64_t)128 * 1024 * 1024) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }
    size_t row_stride = (size_t)w * 3u;
    out = (uint8_t *)malloc(row_stride * (size_t)h);
    if (!out) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }
    JSAMPROW rows[16];
    while ((int)cinfo.output_scanline < h) {
        int cur = (int)cinfo.output_scanline;
        int n = h - cur;
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) rows[i] = out + (size_t)(cur + i) * row_stride;
        jpeg_read_scanlines(&cinfo, rows, (JDIMENSION)n);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    *out_w = w;
    *out_h = h;
    return out;
}
#endif

#ifdef BP_USE_ZLIB_NG
#include <zlib-ng.h>
typedef zng_stream bp_zstream;
#define bp_inflateInit(s)      zng_inflateInit(s)
#define bp_inflateInit2(s, w)  zng_inflateInit2((s), (w))
#define bp_inflate(s, f)       zng_inflate((s), (f))
#define bp_inflateEnd(s)       zng_inflateEnd(s)
#else
#include <zlib.h>
typedef z_stream bp_zstream;
#define bp_inflateInit(s)      inflateInit(s)
#define bp_inflateInit2(s, w)  inflateInit2((s), (w))
#define bp_inflate(s, f)       inflate((s), (f))
#define bp_inflateEnd(s)       inflateEnd(s)
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "../third_party/stb_image.h"

#include <limits.h>

static ssize_t bp_pread_exact(int fd, uint8_t *dst, size_t want, size_t off) {
    return (ssize_t)bp_pread_fd(fd, dst, want, (uint64_t)off);
}

/* ==================== Flate Decompression ==================== */

static int bp_flate_run(const uint8_t *src, size_t src_len, int window_bits,
                        uint8_t **dst_out, size_t *dst_len_out) {
    if (window_bits == 0 && src_len >= 6) {
        /* Fast path: zlib-wrapped stream decoded by the table-driven inflater.
         * Any stream it does not accept (odd headers, preset dict, truncation)
         * falls through to the zlib engine below. */
        size_t fcap = 4096;
        if (src_len > 1024) {
            size_t est = src_len <= (SIZE_MAX / 4) ? src_len * 4 : SIZE_MAX;
            fcap = est < (16ULL * 1024ULL * 1024ULL) ? est : (16ULL * 1024ULL * 1024ULL);
            if (fcap < 4096) fcap = 4096;
        }
        for (int attempt = 0; attempt < 16; attempt++) {
            uint8_t *fdst = (uint8_t *)malloc(fcap);
            if (!fdst) break;
            size_t fout = 0;
            int frc = bp_fast_zlib_inflate_into(src, src_len, fdst, fcap, &fout);
            if (frc == 0) {
                *dst_out = fdst;
                *dst_len_out = fout;
                return 0;
            }
            free(fdst);
            if (frc == 1 && fcap <= SIZE_MAX / 2) { fcap *= 2; continue; }
            break;
        }
    }
    bp_zstream zs;
    memset(&zs, 0, sizeof(zs));

    int init_rc = (window_bits == 0) ? bp_inflateInit(&zs) : bp_inflateInit2(&zs, window_bits);
    if (init_rc != Z_OK) return -1;

    size_t cap = 4096;
    if (src_len > 1024) {
        size_t est = src_len <= (SIZE_MAX / 4) ? src_len * 4 : SIZE_MAX;
        cap = est < (16ULL * 1024ULL * 1024ULL) ? est : (16ULL * 1024ULL * 1024ULL);
        if (cap < 4096) cap = 4096;
    }

    uint8_t *dst = (uint8_t *)malloc(cap);
    if (!dst) {
        bp_inflateEnd(&zs);
        return -1;
    }

    size_t in_pos = 0;
    size_t out_pos = 0;
    int status = 0;

    for (;;) {
        if (zs.avail_in == 0 && in_pos < src_len) {
            size_t rem = src_len - in_pos;
            uint32_t chunk = rem > 0x40000000u ? 0x40000000u : (uint32_t)rem;
            zs.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            zs.avail_in = chunk;
            in_pos += chunk;
        }

        if (out_pos == cap) {
            if (cap > SIZE_MAX / 2) {
                status = -1;
                break;
            }
            size_t new_cap = cap * 2;
            uint8_t *ndst = (uint8_t *)realloc(dst, new_cap);
            if (!ndst) {
                status = -1;
                break;
            }
            dst = ndst;
            cap = new_cap;
        }

        size_t out_rem = cap - out_pos;
        uint32_t out_chunk = out_rem > 0x40000000u ? 0x40000000u : (uint32_t)out_rem;
        zs.next_out = (Bytef *)(dst + out_pos);
        zs.avail_out = out_chunk;

        int ret = bp_inflate(&zs, Z_NO_FLUSH);
        out_pos += (size_t)(out_chunk - zs.avail_out);

        if (ret == Z_STREAM_END) {
            status = 0;
            break;
        }
        if (ret == Z_OK) {
            if (zs.avail_out == 0) continue;
            if (in_pos < src_len) continue;
            /* All input consumed without Z_STREAM_END */
            status = (out_pos > 0) ? 0 : -1;
            break;
        }
        if (ret == Z_BUF_ERROR) {
            if (zs.avail_out == 0) continue;
            if (in_pos < src_len) continue;
            /* Truncated stream recovery if we produced bytes */
            status = (out_pos > 0) ? 0 : -1;
            break;
        }
        if (ret == Z_DATA_ERROR) {
            /* Return -2 to signal caller to retry raw deflate when window_bits==0 */
            status = (window_bits == 0 && out_pos == 0) ? -2 : (out_pos > 0 ? 0 : -1);
            break;
        }
        status = -1;
        break;
    }

    bp_inflateEnd(&zs);
    if (status != 0) {
        free(dst);
        return status;
    }
    *dst_out = dst;
    *dst_len_out = out_pos;
    return 0;
}

int bp_flate_decompress(const uint8_t *src, size_t src_len, uint8_t **dst_out, size_t *dst_len_out) {
    if (!dst_out || !dst_len_out) return -1;
    *dst_out = NULL;
    *dst_len_out = 0;

    if (!src || src_len == 0) {
        uint8_t *empty = (uint8_t *)malloc(1);
        if (!empty) return -1;
        empty[0] = 0;
        *dst_out = empty;
        *dst_len_out = 0;
        return 0;
    }

    int rc = bp_flate_run(src, src_len, 0, dst_out, dst_len_out);
    if (rc == -2) {
        rc = bp_flate_run(src, src_len, -15, dst_out, dst_len_out);
    }
    return rc == 0 ? 0 : -1;
}

/* ==================== Streaming Flate Reader ==================== */

#define BP_FLATE_IN_CHUNK (256u * 1024u)

struct bp_flate_stream {
    bp_doc *doc;
    size_t off;
    size_t len;
    size_t in_pos;
    size_t total_out;
    uint8_t *in_buf;
    bool use_pread;
    bool raw_tried;
    bool eof;
    bp_zstream zs;
    bool zs_init;
};

int64_t bp_doc_read_bytes(bp_doc *doc, uint8_t *dst, size_t want, size_t off) {
    if (!doc || !dst) return -1;
    if (off > doc->data_len) return -1;
    size_t avail = doc->data_len - off;
    if (want > avail) want = avail;
    if (want == 0) return 0;
    if (doc->owns_mmap && doc->fd >= 0) {
        ssize_t r = bp_pread_exact(doc->fd, dst, want, off);
        return (r < 0) ? -1 : (int64_t)r;
    }
    memcpy(dst, doc->data + off, want);
    return (int64_t)want;
}

bp_flate_stream *bp_flate_stream_open(bp_doc *doc, size_t off, size_t len) {
    if (!doc || off > doc->data_len || len > doc->data_len - off) return NULL;
    bp_flate_stream *fs = (bp_flate_stream *)calloc(1, sizeof(bp_flate_stream));
    if (!fs) return NULL;
    fs->doc = doc;
    fs->off = off;
    fs->len = len;
    fs->use_pread = (doc->owns_mmap && doc->fd >= 0);
    if (fs->use_pread && len > 0) {
        size_t cap = len < BP_FLATE_IN_CHUNK ? len : BP_FLATE_IN_CHUNK;
        fs->in_buf = (uint8_t *)malloc(cap);
        if (!fs->in_buf) {
            free(fs);
            return NULL;
        }
    }
    if (len == 0) {
        fs->eof = true;
        return fs;
    }
    if (bp_inflateInit(&fs->zs) != Z_OK) {
        free(fs->in_buf);
        free(fs);
        return NULL;
    }
    fs->zs_init = true;
    return fs;
}

int64_t bp_flate_stream_read(bp_flate_stream *fs, uint8_t *dst, size_t dst_cap, bool *eof_out) {
    if (eof_out) *eof_out = true;
    if (!fs || !dst || dst_cap == 0) return 0;
    if (fs->eof) {
        if (eof_out) *eof_out = true;
        return 0;
    }

    size_t produced = 0;
    while (produced < dst_cap) {
        if (fs->zs.avail_in == 0 && fs->in_pos < fs->len) {
            size_t rem = fs->len - fs->in_pos;
            if (fs->use_pread) {
                size_t chunk = rem > BP_FLATE_IN_CHUNK ? BP_FLATE_IN_CHUNK : rem;
                ssize_t r = bp_pread_exact(fs->doc->fd, fs->in_buf, chunk, fs->off + fs->in_pos);
                if (r <= 0) {
                    fs->eof = true;
                    break;
                }
                fs->zs.next_in = (Bytef *)fs->in_buf;
                fs->zs.avail_in = (uInt)r;
                fs->in_pos += (size_t)r;
            } else {
                uInt chunk = rem > 0x40000000u ? 0x40000000u : (uInt)rem;
                fs->zs.next_in = (Bytef *)(uintptr_t)(fs->doc->data + fs->off + fs->in_pos);
                fs->zs.avail_in = chunk;
                fs->in_pos += chunk;
            }
        }

        size_t out_rem = dst_cap - produced;
        uInt out_chunk = out_rem > 0x40000000u ? 0x40000000u : (uInt)out_rem;
        fs->zs.next_out = (Bytef *)(dst + produced);
        fs->zs.avail_out = out_chunk;

        int ret = bp_inflate(&fs->zs, Z_NO_FLUSH);
        size_t got = (size_t)(out_chunk - fs->zs.avail_out);
        produced += got;
        fs->total_out += got;

        if (ret == Z_STREAM_END) {
            fs->eof = true;
            break;
        }
        if (ret == Z_OK) {
            if (fs->zs.avail_out == 0) continue;
            if (fs->in_pos < fs->len) continue;
            fs->eof = true;
            break;
        }
        if (ret == Z_BUF_ERROR) {
            if (fs->zs.avail_out == 0) continue;
            if (fs->in_pos < fs->len) continue;
            fs->eof = true;
            break;
        }
        if (ret == Z_DATA_ERROR && !fs->raw_tried && fs->total_out == 0) {
            bp_inflateEnd(&fs->zs);
            memset(&fs->zs, 0, sizeof(fs->zs));
            if (bp_inflateInit2(&fs->zs, -15) != Z_OK) {
                fs->zs_init = false;
                fs->eof = true;
                return -1;
            }
            fs->raw_tried = true;
            fs->in_pos = 0;
            fs->zs.avail_in = 0;
            continue;
        }
        fs->eof = true;
        if (produced == 0) return -1;
        break;
    }

    if (eof_out) *eof_out = fs->eof;
    return (int64_t)produced;
}

void bp_flate_stream_close(bp_flate_stream *fs) {
    if (!fs) return;
    if (fs->zs_init) bp_inflateEnd(&fs->zs);
    free(fs->in_buf);
    free(fs);
}

/* ==================== Other Stream Filters ==================== */

static int bp_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint8_t *bp_decode_ascii_hex(const uint8_t *src, size_t src_len, size_t *out_len) {
    size_t cap = src_len / 2 + 1;
    uint8_t *dst = (uint8_t *)malloc(cap ? cap : 1);
    if (!dst) return NULL;

    size_t n = 0;
    int hi = -1;
    for (size_t i = 0; i < src_len; i++) {
        uint8_t c = src[i];
        if (c == '>') break;
        int v = bp_hex_val(c);
        if (v < 0) continue;
        if (hi < 0) {
            hi = v;
        } else {
            dst[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    if (hi >= 0) {
        dst[n++] = (uint8_t)(hi << 4);
    }
    *out_len = n;
    return dst;
}

static uint8_t *bp_decode_ascii85(const uint8_t *src, size_t src_len, size_t *out_len) {
    size_t cap = (src_len / 5 + 1) * 4 + 4;
    uint8_t *dst = (uint8_t *)malloc(cap ? cap : 1);
    if (!dst) return NULL;

    size_t n = 0;
    uint32_t tuple[5];
    int count = 0;

    for (size_t i = 0; i < src_len; i++) {
        uint8_t c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0') {
            continue;
        }
        if (c == '~') {
            if (i + 1 < src_len && src[i + 1] == '>') break;
            break;
        }
        if (c == 'z') {
            if (count != 0) continue;
            if (n + 4 > cap) {
                size_t ncap = cap * 2 + 4;
                uint8_t *nd = (uint8_t *)realloc(dst, ncap);
                if (!nd) { free(dst); return NULL; }
                dst = nd; cap = ncap;
            }
            dst[n++] = 0; dst[n++] = 0; dst[n++] = 0; dst[n++] = 0;
            continue;
        }
        if (c < '!' || c > 'u') continue;
        tuple[count++] = (uint32_t)(c - '!');
        if (count == 5) {
            uint64_t val = 0;
            for (int k = 0; k < 5; k++) val = val * 85u + tuple[k];
            if (n + 4 > cap) {
                size_t ncap = cap * 2 + 4;
                uint8_t *nd = (uint8_t *)realloc(dst, ncap);
                if (!nd) { free(dst); return NULL; }
                dst = nd; cap = ncap;
            }
            dst[n++] = (uint8_t)(val >> 24);
            dst[n++] = (uint8_t)(val >> 16);
            dst[n++] = (uint8_t)(val >> 8);
            dst[n++] = (uint8_t)(val);
            count = 0;
        }
    }

    if (count > 1) {
        for (int k = count; k < 5; k++) tuple[k] = 84u;
        uint64_t val = 0;
        for (int k = 0; k < 5; k++) val = val * 85u + tuple[k];
        if (n + 4 > cap) {
            size_t ncap = cap + 8;
            uint8_t *nd = (uint8_t *)realloc(dst, ncap);
            if (!nd) { free(dst); return NULL; }
            dst = nd; cap = ncap;
        }
        for (int k = 0; k < count - 1; k++) {
            dst[n++] = (uint8_t)(val >> (24 - k * 8));
        }
    }

    *out_len = n;
    return dst;
}

static uint8_t *bp_decode_run_length(const uint8_t *src, size_t src_len, size_t *out_len) {
    size_t cap = src_len * 2 + 16;
    if (cap < 256) cap = 256;
    uint8_t *dst = (uint8_t *)malloc(cap);
    if (!dst) return NULL;

    size_t n = 0;
    size_t i = 0;
    while (i < src_len) {
        uint8_t b = src[i++];
        if (b == 128) break;
        if (b < 128) {
            size_t count = (size_t)b + 1;
            if (i + count > src_len) count = src_len - i;
            if (n + count > cap) {
                size_t ncap = (cap * 2 > n + count) ? cap * 2 : n + count + 256;
                uint8_t *nd = (uint8_t *)realloc(dst, ncap);
                if (!nd) { free(dst); return NULL; }
                dst = nd; cap = ncap;
            }
            memcpy(dst + n, src + i, count);
            n += count;
            i += count;
        } else {
            if (i >= src_len) break;
            uint8_t val = src[i++];
            size_t count = (size_t)(257 - b);
            if (n + count > cap) {
                size_t ncap = (cap * 2 > n + count) ? cap * 2 : n + count + 256;
                uint8_t *nd = (uint8_t *)realloc(dst, ncap);
                if (!nd) { free(dst); return NULL; }
                dst = nd; cap = ncap;
            }
            memset(dst + n, val, count);
            n += count;
        }
    }
    *out_len = n;
    return dst;
}

static uint8_t *bp_decode_lzw(const uint8_t *src, size_t src_len, int early_change, size_t *out_len) {
    size_t cap = src_len * 3 + 256;
    if (cap < 4096) cap = 4096;
    uint8_t *dst = (uint8_t *)malloc(cap);
    if (!dst) return NULL;

    int16_t prefix[4096];
    uint8_t suffix[4096];
    uint16_t length[4096];
    uint8_t stack[4096];

    for (int i = 0; i < 256; i++) {
        prefix[i] = -1;
        suffix[i] = (uint8_t)i;
        length[i] = 1;
    }

    int next_code = 258;
    int code_bits = 9;
    int prev_code = -1;
    uint8_t first_char = 0;

    uint32_t bit_buf = 0;
    int bit_cnt = 0;
    size_t in_pos = 0;
    size_t out_pos = 0;

    for (;;) {
        while (bit_cnt < code_bits && in_pos < src_len) {
            bit_buf = (bit_buf << 8) | src[in_pos++];
            bit_cnt += 8;
        }
        if (bit_cnt < code_bits) break;

        int code = (int)((bit_buf >> (bit_cnt - code_bits)) & ((1u << code_bits) - 1u));
        bit_cnt -= code_bits;

        if (code == 256) {
            next_code = 258;
            code_bits = 9;
            prev_code = -1;
            continue;
        }
        if (code == 257) break;

        if (prev_code < 0) {
            if (code >= 256) break;
            if (out_pos + 1 > cap) {
                size_t ncap = cap * 2;
                uint8_t *nd = (uint8_t *)realloc(dst, ncap);
                if (!nd) { free(dst); return NULL; }
                dst = nd; cap = ncap;
            }
            dst[out_pos++] = (uint8_t)code;
            prev_code = code;
            first_char = (uint8_t)code;
            continue;
        }

        int sp = 0;
        if (code < next_code) {
            int cur = code;
            while (cur >= 0 && sp < 4096) {
                stack[sp++] = suffix[cur];
                cur = prefix[cur];
            }
            first_char = stack[sp - 1];
        } else if (code == next_code) {
            stack[sp++] = first_char;
            int cur = prev_code;
            while (cur >= 0 && sp < 4096) {
                stack[sp++] = suffix[cur];
                cur = prefix[cur];
            }
            first_char = stack[sp - 1];
        } else {
            break;
        }

        if (out_pos + (size_t)sp > cap) {
            size_t ncap = cap * 2;
            while (ncap < out_pos + (size_t)sp) ncap *= 2;
            uint8_t *nd = (uint8_t *)realloc(dst, ncap);
            if (!nd) { free(dst); return NULL; }
            dst = nd; cap = ncap;
        }
        for (int k = sp - 1; k >= 0; k--) {
            dst[out_pos++] = stack[k];
        }

        if (next_code < 4096) {
            prefix[next_code] = (int16_t)prev_code;
            suffix[next_code] = first_char;
            length[next_code] = (uint16_t)(length[prev_code] + 1);
            next_code++;
            int thresh = (1 << code_bits) - (early_change ? 1 : 0);
            if (next_code >= thresh && code_bits < 12) {
                code_bits++;
            }
        }
        prev_code = code;
    }

    *out_len = out_pos;
    return dst;
}

/* ==================== Predictors (TIFF 2 & PNG 10..15) ==================== */

static inline uint8_t bp_paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = (int)a + (int)b - (int)c;
    int pa = p - (int)a; if (pa < 0) pa = -pa;
    int pb = p - (int)b; if (pb < 0) pb = -pb;
    int pc = p - (int)c; if (pc < 0) pc = -pc;
    if (pa <= pb && pa <= pc) return a;
    return (pb <= pc) ? b : c;
}

/* src and dst (and prev) may alias: bp_apply_predictor() unfilters in place,
 * with dst up to one byte below src. */
static void bp_unfilter_png_row(uint8_t ftype, const uint8_t *src,
                                const uint8_t *prev, uint8_t *dst,
                                size_t row_bytes, size_t bpp) {
    switch (ftype) {
        default:
        case 0: /* None */
            if (dst != src) memmove(dst, src, row_bytes);
            break;
        case 1: /* Sub */
            if (bpp == 3 && row_bytes >= 3) {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                if (row_bytes >= 16 && (dst >= src || dst + 16 <= src)) {
                    const uint8x16_t vzero = vdupq_n_u8(0);
#if defined(__aarch64__)
                    static const uint8_t s_b9[16] = {9,10,11, 9,10,11, 9,10,11, 9,10,11, 15,15,15,15};
                    const uint8x16_t vb9 = vld1q_u8(s_b9);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t s = vld1q_u8(src + i);
                        s = vaddq_u8(s, vextq_u8(vzero, s, 13));
                        s = vaddq_u8(s, vextq_u8(vzero, s, 10));
                        uint8x16_t v = vaddq_u8(s, carry);
                        carry = vaddq_u8(carry, vqtbl1q_u8(s, vb9));
                        vst1q_u8(dst + i, v);
                    }
#else
                    static const uint8_t s_m3[16] = {0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0,0,0,0,0};
                    const uint8x16_t vm3 = vld1q_u8(s_m3);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t v = vaddq_u8(vld1q_u8(src + i), carry);
                        v = vaddq_u8(v, vextq_u8(vzero, v, 13));
                        v = vaddq_u8(v, vextq_u8(vzero, v, 10));
                        vst1q_u8(dst + i, v);
                        carry = vandq_u8(vextq_u8(v, vzero, 9), vm3);
                    }
#endif
                }
#endif
                uint8_t r = (i >= 3) ? dst[i - 3] : 0;
                uint8_t g = (i >= 3) ? dst[i - 2] : 0;
                uint8_t b = (i >= 3) ? dst[i - 1] : 0;
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (uint8_t)(r + src[i]);
                    g = (uint8_t)(g + src[i + 1]);
                    b = (uint8_t)(b + src[i + 2]);
                    dst[i] = r;
                    dst[i + 1] = g;
                    dst[i + 2] = b;
                }
                for (; i < row_bytes; i++) dst[i] = (uint8_t)(src[i] + dst[i - 3]);
            } else if (bpp == 4 && row_bytes >= 4) {
                uint8_t r = 0, g = 0, b = 0, a = 0;
                size_t i = 0;
                for (; i + 4 <= row_bytes; i += 4) {
                    r = (uint8_t)(r + src[i]);
                    g = (uint8_t)(g + src[i + 1]);
                    b = (uint8_t)(b + src[i + 2]);
                    a = (uint8_t)(a + src[i + 3]);
                    dst[i] = r;
                    dst[i + 1] = g;
                    dst[i + 2] = b;
                    dst[i + 3] = a;
                }
                for (; i < row_bytes; i++) dst[i] = (uint8_t)(src[i] + dst[i - 4]);
            } else {
                for (size_t i = 0; i < bpp && i < row_bytes; i++) dst[i] = src[i];
                for (size_t i = bpp; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + dst[i - bpp]);
                }
            }
            break;
        case 2: /* Up */
            if (!prev) {
                if (dst != src) memmove(dst, src, row_bytes);
            } else {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                if (dst >= src || dst + 16 <= src) {
                    for (; i + 16 <= row_bytes; i += 16) {
                        vst1q_u8(dst + i, vaddq_u8(vld1q_u8(src + i), vld1q_u8(prev + i)));
                    }
                }
#endif
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + prev[i]);
                }
            }
            break;
        case 3: /* Average */
            if (bpp == 3 && prev && row_bytes >= 3) {
                uint8_t r = (uint8_t)(src[0] + (prev[0] >> 1));
                uint8_t g = (uint8_t)(src[1] + (prev[1] >> 1));
                uint8_t b = (uint8_t)(src[2] + (prev[2] >> 1));
                dst[0] = r; dst[1] = g; dst[2] = b;
                size_t i = 3;
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (uint8_t)(src[i]     + (((unsigned)r + (unsigned)prev[i])     >> 1));
                    g = (uint8_t)(src[i + 1] + (((unsigned)g + (unsigned)prev[i + 1]) >> 1));
                    b = (uint8_t)(src[i + 2] + (((unsigned)b + (unsigned)prev[i + 2]) >> 1));
                    dst[i] = r; dst[i + 1] = g; dst[i + 2] = b;
                }
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + (((unsigned)dst[i - 3] + (unsigned)prev[i]) >> 1));
                }
            } else {
                for (size_t i = 0; i < row_bytes; i++) {
                    uint8_t a = (i >= bpp) ? dst[i - bpp] : 0;
                    uint8_t b = prev ? prev[i] : 0;
                    dst[i] = (uint8_t)(src[i] + (((int)a + (int)b) >> 1));
                }
            }
            break;
        case 4: /* Paeth */
            if (bpp == 3 && prev && row_bytes >= 6) {
                int ar = (int)(uint8_t)(src[0] + prev[0]);
                int ag = (int)(uint8_t)(src[1] + prev[1]);
                int ab = (int)(uint8_t)(src[2] + prev[2]);
                int cr = prev[0], cg = prev[1], cb = prev[2];
                dst[0] = (uint8_t)ar; dst[1] = (uint8_t)ag; dst[2] = (uint8_t)ab;
                size_t i = 3;
                for (; i + 3 <= row_bytes; i += 3) {
                    int br = prev[i],     bg = prev[i + 1], bb = prev[i + 2];
                    int sr = src[i],      sg = src[i + 1],  sb = src[i + 2];

                    int dbr = br - cr, dar = ar - cr;
                    int par = dbr < 0 ? -dbr : dbr;
                    int pbr = dar < 0 ? -dar : dar;
                    int dcr = dbr + dar;
                    int pcr = dcr < 0 ? -dcr : dcr;
                    int prr = (par <= pbr && par <= pcr) ? ar : (pbr <= pcr ? br : cr);
                    ar = (sr + prr) & 0xFF;
                    cr = br;

                    int dbg = bg - cg, dag = ag - cg;
                    int pag = dbg < 0 ? -dbg : dbg;
                    int pbg = dag < 0 ? -dag : dag;
                    int dcg = dbg + dag;
                    int pcg = dcg < 0 ? -dcg : dcg;
                    int prg = (pag <= pbg && pag <= pcg) ? ag : (pbg <= pcg ? bg : cg);
                    ag = (sg + prg) & 0xFF;
                    cg = bg;

                    int dbb = bb - cb, dab = ab - cb;
                    int pab = dbb < 0 ? -dbb : dbb;
                    int pbb = dab < 0 ? -dab : dab;
                    int dcb = dbb + dab;
                    int pcb = dcb < 0 ? -dcb : dcb;
                    int prb = (pab <= pbb && pab <= pcb) ? ab : (pbb <= pcb ? bb : cb);
                    ab = (sb + prb) & 0xFF;
                    cb = bb;

                    dst[i]     = (uint8_t)ar;
                    dst[i + 1] = (uint8_t)ag;
                    dst[i + 2] = (uint8_t)ab;
                }
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + bp_paeth(dst[i - 3], prev[i], prev[i - 3]));
                }
                break;
            }
            for (size_t i = 0; i < row_bytes; i++) {
                uint8_t a = (i >= bpp) ? dst[i - bpp] : 0;
                uint8_t b = prev ? prev[i] : 0;
                uint8_t c = (i >= bpp && prev) ? prev[i - bpp] : 0;
                dst[i] = (uint8_t)(src[i] + bp_paeth(a, b, c));
            }
            break;
    }
}

/* Disjoint fast path (src, prev, dst never alias): lets the compiler keep
 * loads/stores in registers without reload stalls on Average and Paeth. */
static void bp_unfilter_png_row_disjoint(uint8_t ftype, const uint8_t * restrict src,
                                         const uint8_t * restrict prev, uint8_t * restrict dst,
                                         size_t row_bytes, size_t bpp) {
    switch (ftype) {
        default:
        case 0: /* None */
            memcpy(dst, src, row_bytes);
            break;
        case 1: /* Sub */
            if (bpp == 3 && row_bytes >= 3) {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                if (row_bytes >= 16) {
                    const uint8x16_t vzero = vdupq_n_u8(0);
#if defined(__aarch64__)
                    static const uint8_t s_b9[16] = {9,10,11, 9,10,11, 9,10,11, 9,10,11, 15,15,15,15};
                    const uint8x16_t vb9 = vld1q_u8(s_b9);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t s = vld1q_u8(src + i);
                        s = vaddq_u8(s, vextq_u8(vzero, s, 13));
                        s = vaddq_u8(s, vextq_u8(vzero, s, 10));
                        uint8x16_t v = vaddq_u8(s, carry);
                        carry = vaddq_u8(carry, vqtbl1q_u8(s, vb9));
                        vst1q_u8(dst + i, v);
                    }
#else
                    static const uint8_t s_m3[16] = {0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0,0,0,0,0};
                    const uint8x16_t vm3 = vld1q_u8(s_m3);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t v = vaddq_u8(vld1q_u8(src + i), carry);
                        v = vaddq_u8(v, vextq_u8(vzero, v, 13));
                        v = vaddq_u8(v, vextq_u8(vzero, v, 10));
                        vst1q_u8(dst + i, v);
                        carry = vandq_u8(vextq_u8(v, vzero, 9), vm3);
                    }
#endif
                }
#endif
                uint8_t r = (i >= 3) ? dst[i - 3] : 0;
                uint8_t g = (i >= 3) ? dst[i - 2] : 0;
                uint8_t b = (i >= 3) ? dst[i - 1] : 0;
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (uint8_t)(r + src[i]);
                    g = (uint8_t)(g + src[i + 1]);
                    b = (uint8_t)(b + src[i + 2]);
                    dst[i] = r; dst[i + 1] = g; dst[i + 2] = b;
                }
                for (; i < row_bytes; i++) dst[i] = (uint8_t)(src[i] + dst[i - 3]);
            } else {
                bp_unfilter_png_row(ftype, src, prev, dst, row_bytes, bpp);
            }
            break;
        case 2: /* Up */
            if (!prev) {
                memcpy(dst, src, row_bytes);
            } else {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                for (; i + 32 <= row_bytes; i += 32) {
                    vst1q_u8(dst + i,      vaddq_u8(vld1q_u8(src + i),      vld1q_u8(prev + i)));
                    vst1q_u8(dst + i + 16, vaddq_u8(vld1q_u8(src + i + 16), vld1q_u8(prev + i + 16)));
                }
                for (; i + 16 <= row_bytes; i += 16) {
                    vst1q_u8(dst + i, vaddq_u8(vld1q_u8(src + i), vld1q_u8(prev + i)));
                }
#endif
                for (; i < row_bytes; i++) dst[i] = (uint8_t)(src[i] + prev[i]);
            }
            break;
        case 3: /* Average */
            if (bpp == 3 && prev && row_bytes >= 6) {
                unsigned r = (uint8_t)(src[0] + (prev[0] >> 1));
                unsigned g = (uint8_t)(src[1] + (prev[1] >> 1));
                unsigned b = (uint8_t)(src[2] + (prev[2] >> 1));
                dst[0] = (uint8_t)r; dst[1] = (uint8_t)g; dst[2] = (uint8_t)b;
                size_t i = 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
                {
                    uint32_t a32 = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
                    uint8x8_t av = vreinterpret_u8_u32(vdup_n_u32(a32));
                    const uint32x2_t z32 = vdup_n_u32(0);
                    for (; i + 4 <= row_bytes; i += 3) {
                        uint8x8_t bv = vreinterpret_u8_u32(vld1_lane_u32((const uint32_t *)(prev + i), z32, 0));
                        uint8x8_t sv = vreinterpret_u8_u32(vld1_lane_u32((const uint32_t *)(src + i), z32, 0));
                        av = vadd_u8(sv, vhadd_u8(av, bv));
                        vst1_lane_u32((uint32_t *)(dst + i), vreinterpret_u32_u8(av), 0);
                    }
                }
#else
                for (; i + 6 <= row_bytes; i += 6) {
                    r = (src[i]     + ((r + prev[i])     >> 1)) & 0xFFu;
                    g = (src[i + 1] + ((g + prev[i + 1]) >> 1)) & 0xFFu;
                    b = (src[i + 2] + ((b + prev[i + 2]) >> 1)) & 0xFFu;
                    dst[i] = (uint8_t)r; dst[i + 1] = (uint8_t)g; dst[i + 2] = (uint8_t)b;
                    r = (src[i + 3] + ((r + prev[i + 3]) >> 1)) & 0xFFu;
                    g = (src[i + 4] + ((g + prev[i + 4]) >> 1)) & 0xFFu;
                    b = (src[i + 5] + ((b + prev[i + 5]) >> 1)) & 0xFFu;
                    dst[i + 3] = (uint8_t)r; dst[i + 4] = (uint8_t)g; dst[i + 5] = (uint8_t)b;
                }
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (src[i]     + ((r + prev[i])     >> 1)) & 0xFFu;
                    g = (src[i + 1] + ((g + prev[i + 1]) >> 1)) & 0xFFu;
                    b = (src[i + 2] + ((b + prev[i + 2]) >> 1)) & 0xFFu;
                    dst[i] = (uint8_t)r; dst[i + 1] = (uint8_t)g; dst[i + 2] = (uint8_t)b;
                }
#endif
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + (((unsigned)dst[i - 3] + (unsigned)prev[i]) >> 1));
                }
            } else {
                bp_unfilter_png_row(ftype, src, prev, dst, row_bytes, bpp);
            }
            break;
        case 4: /* Paeth */
            if (bpp == 3 && prev && row_bytes >= 6) {
                int ar = (int)(uint8_t)(src[0] + prev[0]);
                int ag = (int)(uint8_t)(src[1] + prev[1]);
                int ab = (int)(uint8_t)(src[2] + prev[2]);
                dst[0] = (uint8_t)ar; dst[1] = (uint8_t)ag; dst[2] = (uint8_t)ab;
                size_t i = 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
                {
                    int16_t a_init[4] = { (int16_t)ar, (int16_t)ag, (int16_t)ab, 0 };
                    int16x4_t av = vld1_s16(a_init);
                    const int16x8_t mask255q = vdupq_n_s16(255);
                    const int16x4_t mask255 = vdup_n_s16(255);
                    static const uint8_t s_sh0[16] = {0,1,2,15, 3,4,5,15, 6,7,8,15, 9,10,11,15};
                    static const uint8_t s_pack12[16] = {0,1,2, 4,5,6, 8,9,10, 12,13,14, 15,15,15,15};
                    const uint8x16_t sh0 = vld1q_u8(s_sh0);
                    const uint8x16_t pack12 = vld1q_u8(s_pack12);
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t pb = vqtbl1q_u8(vld1q_u8(prev + i), sh0);
                        uint8x16_t pc = vqtbl1q_u8(vld1q_u8(prev + i - 3), sh0);
                        uint8x16_t ps = vqtbl1q_u8(vld1q_u8(src + i), sh0);
                        int16x8_t bv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(pb)));
                        int16x8_t cv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(pc)));
                        int16x8_t sv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(ps)));
                        int16x8_t e01 = vsubq_s16(cv01, bv01);
                        int16x8_t l01 = vaddq_s16(cv01, vaddq_s16(e01, e01));
                        int16x8_t ge01 = vreinterpretq_s16_u16(vcgeq_s16(bv01, cv01));
                        int16x8_t mid01 = vshrq_n_s16(vaddq_s16(vaddq_s16(vaddq_s16(cv01, cv01), e01), ge01), 1);
                        int16x8_t dlo01 = vminq_s16(bv01, l01), dhi01 = vmaxq_s16(bv01, l01);
                        int16x8_t clo01 = vandq_s16(vaddq_s16(vminq_s16(bv01, cv01), sv01), mask255q);
                        int16x8_t chi01 = vandq_s16(vaddq_s16(vmaxq_s16(bv01, cv01), sv01), mask255q);

                        int16x8_t bv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(pb)));
                        int16x8_t cv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(pc)));
                        int16x8_t sv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(ps)));
                        int16x8_t e23 = vsubq_s16(cv23, bv23);
                        int16x8_t l23 = vaddq_s16(cv23, vaddq_s16(e23, e23));
                        int16x8_t ge23 = vreinterpretq_s16_u16(vcgeq_s16(bv23, cv23));
                        int16x8_t mid23 = vshrq_n_s16(vaddq_s16(vaddq_s16(vaddq_s16(cv23, cv23), e23), ge23), 1);
                        int16x8_t dlo23 = vminq_s16(bv23, l23), dhi23 = vmaxq_s16(bv23, l23);
                        int16x8_t clo23 = vandq_s16(vaddq_s16(vminq_s16(bv23, cv23), sv23), mask255q);
                        int16x8_t chi23 = vandq_s16(vaddq_s16(vmaxq_s16(bv23, cv23), sv23), mask255q);

                        #define BP_PSTEP4(SV, DLO, DHI, MID, CLO, CHI, OUT) do { \
                            uint16x4_t in_r = vand_u16(vcgt_s16(av, (DLO)), vclt_s16(av, (DHI))); \
                            int16x4_t bc_s = vbsl_s16(vcle_s16(av, (MID)), (CLO), (CHI)); \
                            int16x4_t a_s = vand_s16(vadd_s16(av, (SV)), mask255); \
                            av = vbsl_s16(in_r, bc_s, a_s); \
                            (OUT) = av; \
                        } while (0)
                        int16x4_t a0, a1, a2, a3;
                        BP_PSTEP4(vget_low_s16(sv01),  vget_low_s16(dlo01),  vget_low_s16(dhi01),  vget_low_s16(mid01),  vget_low_s16(clo01),  vget_low_s16(chi01),  a0);
                        BP_PSTEP4(vget_high_s16(sv01), vget_high_s16(dlo01), vget_high_s16(dhi01), vget_high_s16(mid01), vget_high_s16(clo01), vget_high_s16(chi01), a1);
                        BP_PSTEP4(vget_low_s16(sv23),  vget_low_s16(dlo23),  vget_low_s16(dhi23),  vget_low_s16(mid23),  vget_low_s16(clo23),  vget_low_s16(chi23),  a2);
                        BP_PSTEP4(vget_high_s16(sv23), vget_high_s16(dlo23), vget_high_s16(dhi23), vget_high_s16(mid23), vget_high_s16(clo23), vget_high_s16(chi23), a3);
                        #undef BP_PSTEP4
                        uint8x16_t out_rgba = vcombine_u8(vmovn_u16(vreinterpretq_u16_s16(vcombine_s16(a0, a1))),
                                                          vmovn_u16(vreinterpretq_u16_s16(vcombine_s16(a2, a3))));
                        vst1q_u8(dst + i, vqtbl1q_u8(out_rgba, pack12));
                    }
                }
#else
                int cr = prev[0], cg = prev[1], cb = prev[2];
                for (; i + 3 <= row_bytes; i += 3) {
                    int br = prev[i],     bg = prev[i + 1], bb = prev[i + 2];
                    int sr = src[i],      sg = src[i + 1],  sb = src[i + 2];

                    int dbr = br - cr, dar = ar - cr;
                    int par = dbr < 0 ? -dbr : dbr;
                    int pbr = dar < 0 ? -dar : dar;
                    int dcr = dbr + dar;
                    int pcr = dcr < 0 ? -dcr : dcr;
                    int prr = (par <= pbr && par <= pcr) ? ar : (pbr <= pcr ? br : cr);
                    ar = (sr + prr) & 0xFF;
                    cr = br;

                    int dbg = bg - cg, dag = ag - cg;
                    int pag = dbg < 0 ? -dbg : dbg;
                    int pbg = dag < 0 ? -dag : dag;
                    int dcg = dbg + dag;
                    int pcg = dcg < 0 ? -dcg : dcg;
                    int prg = (pag <= pbg && pag <= pcg) ? ag : (pbg <= pcg ? bg : cg);
                    ag = (sg + prg) & 0xFF;
                    cg = bg;

                    int dbb = bb - cb, dab = ab - cb;
                    int pab = dbb < 0 ? -dbb : dbb;
                    int pbb = dab < 0 ? -dab : dab;
                    int dcb = dbb + dab;
                    int pcb = dcb < 0 ? -dcb : dcb;
                    int prb = (pab <= pbb && pab <= pcb) ? ab : (pbb <= pcb ? bb : cb);
                    ab = (sb + prb) & 0xFF;
                    cb = bb;

                    dst[i]     = (uint8_t)ar;
                    dst[i + 1] = (uint8_t)ag;
                    dst[i + 2] = (uint8_t)ab;
                }
#endif
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + bp_paeth(dst[i - 3], prev[i], prev[i - 3]));
                }
            } else {
                bp_unfilter_png_row(ftype, src, prev, dst, row_bytes, bpp);
            }
            break;
    }
}

/* Fused PNG unfilter + u16 vertical accumulator update (single pass over row_bytes). */
static void bp_unfilter_png_row_disjoint_vacc(uint8_t ftype, const uint8_t * restrict src,
                                              const uint8_t * restrict prev, uint8_t * restrict dst,
                                              uint16_t * restrict acc, size_t row_bytes, size_t bpp) {
    switch (ftype) {
        default:
        case 0: /* None */
#if defined(__ARM_NEON) || defined(__aarch64__)
        {
            size_t i = 0;
            for (; i + 32 <= row_bytes; i += 32) {
                uint8x16_t v0 = vld1q_u8(src + i);
                uint8x16_t v1 = vld1q_u8(src + i + 16u);
                vst1q_u8(dst + i, v0);
                vst1q_u8(dst + i + 16u, v1);
                vst1q_u16(acc + i,       vaddw_u8(vld1q_u16(acc + i),       vget_low_u8(v0)));
                vst1q_u16(acc + i + 8u,  vaddw_u8(vld1q_u16(acc + i + 8u),  vget_high_u8(v0)));
                vst1q_u16(acc + i + 16u, vaddw_u8(vld1q_u16(acc + i + 16u), vget_low_u8(v1)));
                vst1q_u16(acc + i + 24u, vaddw_u8(vld1q_u16(acc + i + 24u), vget_high_u8(v1)));
            }
            for (; i + 16 <= row_bytes; i += 16) {
                uint8x16_t v = vld1q_u8(src + i);
                vst1q_u8(dst + i, v);
                vst1q_u16(acc + i,      vaddw_u8(vld1q_u16(acc + i),      vget_low_u8(v)));
                vst1q_u16(acc + i + 8u, vaddw_u8(vld1q_u16(acc + i + 8u), vget_high_u8(v)));
            }
            for (; i < row_bytes; i++) { uint8_t v = src[i]; dst[i] = v; acc[i] = (uint16_t)(acc[i] + v); }
            break;
        }
#else
            memcpy(dst, src, row_bytes);
            for (size_t i = 0; i < row_bytes; i++) acc[i] = (uint16_t)(acc[i] + src[i]);
            break;
#endif
        case 1: /* Sub */
            if (bpp == 3 && row_bytes >= 3) {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                if (row_bytes >= 16) {
                    const uint8x16_t vzero = vdupq_n_u8(0);
#if defined(__aarch64__)
                    static const uint8_t s_b9[16] = {9,10,11, 9,10,11, 9,10,11, 9,10,11, 15,15,15,15};
                    const uint8x16_t vb9 = vld1q_u8(s_b9);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t s = vld1q_u8(src + i);
                        s = vaddq_u8(s, vextq_u8(vzero, s, 13));
                        s = vaddq_u8(s, vextq_u8(vzero, s, 10));
                        uint8x16_t v = vaddq_u8(s, carry);
                        carry = vaddq_u8(carry, vqtbl1q_u8(s, vb9));
                        vst1q_u8(dst + i, v);
                        vst1q_u16(acc + i, vaddw_u8(vld1q_u16(acc + i), vget_low_u8(v)));
                        uint16x4_t hi4 = vget_low_u16(vmovl_u8(vget_high_u8(v)));
                        vst1_u16(acc + i + 8u, vadd_u16(vld1_u16(acc + i + 8u), hi4));
                    }
#else
                    static const uint8_t s_m3[16] = {0xFF,0xFF,0xFF,0,0,0,0,0,0,0,0,0,0,0,0,0};
                    const uint8x16_t vm3 = vld1q_u8(s_m3);
                    uint8x16_t carry = vzero;
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t v = vaddq_u8(vld1q_u8(src + i), carry);
                        v = vaddq_u8(v, vextq_u8(vzero, v, 13));
                        v = vaddq_u8(v, vextq_u8(vzero, v, 10));
                        vst1q_u8(dst + i, v);
                        carry = vandq_u8(vextq_u8(v, vzero, 9), vm3);
                        vst1q_u16(acc + i, vaddw_u8(vld1q_u16(acc + i), vget_low_u8(v)));
                        uint16x4_t hi4 = vget_low_u16(vmovl_u8(vget_high_u8(v)));
                        vst1_u16(acc + i + 8u, vadd_u16(vld1_u16(acc + i + 8u), hi4));
                    }
#endif
                }
#endif
                uint8_t r = (i >= 3) ? dst[i - 3] : 0;
                uint8_t g = (i >= 3) ? dst[i - 2] : 0;
                uint8_t b = (i >= 3) ? dst[i - 1] : 0;
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (uint8_t)(r + src[i]);
                    g = (uint8_t)(g + src[i + 1]);
                    b = (uint8_t)(b + src[i + 2]);
                    dst[i] = r; dst[i + 1] = g; dst[i + 2] = b;
                    acc[i]     = (uint16_t)(acc[i]     + r);
                    acc[i + 1] = (uint16_t)(acc[i + 1] + g);
                    acc[i + 2] = (uint16_t)(acc[i + 2] + b);
                }
                for (; i < row_bytes; i++) {
                    uint8_t v = (uint8_t)(src[i] + dst[i - 3]);
                    dst[i] = v; acc[i] = (uint16_t)(acc[i] + v);
                }
            } else {
                bp_unfilter_png_row_disjoint(ftype, src, prev, dst, row_bytes, bpp);
                for (size_t i = 0; i < row_bytes; i++) acc[i] = (uint16_t)(acc[i] + dst[i]);
            }
            break;
        case 2: /* Up */
            if (!prev) {
                bp_unfilter_png_row_disjoint_vacc(0, src, NULL, dst, acc, row_bytes, bpp);
            } else {
                size_t i = 0;
#if defined(__ARM_NEON) || defined(__aarch64__)
                for (; i + 32 <= row_bytes; i += 32) {
                    uint8x16_t v0 = vaddq_u8(vld1q_u8(src + i), vld1q_u8(prev + i));
                    uint8x16_t v1 = vaddq_u8(vld1q_u8(src + i + 16u), vld1q_u8(prev + i + 16u));
                    vst1q_u8(dst + i, v0);
                    vst1q_u8(dst + i + 16u, v1);
                    vst1q_u16(acc + i,       vaddw_u8(vld1q_u16(acc + i),       vget_low_u8(v0)));
                    vst1q_u16(acc + i + 8u,  vaddw_u8(vld1q_u16(acc + i + 8u),  vget_high_u8(v0)));
                    vst1q_u16(acc + i + 16u, vaddw_u8(vld1q_u16(acc + i + 16u), vget_low_u8(v1)));
                    vst1q_u16(acc + i + 24u, vaddw_u8(vld1q_u16(acc + i + 24u), vget_high_u8(v1)));
                }
                for (; i + 16 <= row_bytes; i += 16) {
                    uint8x16_t v = vaddq_u8(vld1q_u8(src + i), vld1q_u8(prev + i));
                    vst1q_u8(dst + i, v);
                    vst1q_u16(acc + i,      vaddw_u8(vld1q_u16(acc + i),      vget_low_u8(v)));
                    vst1q_u16(acc + i + 8u, vaddw_u8(vld1q_u16(acc + i + 8u), vget_high_u8(v)));
                }
#endif
                for (; i < row_bytes; i++) {
                    uint8_t v = (uint8_t)(src[i] + prev[i]);
                    dst[i] = v; acc[i] = (uint16_t)(acc[i] + v);
                }
            }
            break;
        case 3: /* Average */
            if (bpp == 3 && prev && row_bytes >= 6) {
                unsigned r = (uint8_t)(src[0] + (prev[0] >> 1));
                unsigned g = (uint8_t)(src[1] + (prev[1] >> 1));
                unsigned b = (uint8_t)(src[2] + (prev[2] >> 1));
                dst[0] = (uint8_t)r; dst[1] = (uint8_t)g; dst[2] = (uint8_t)b;
                size_t i = 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
                {
                    uint32_t a32 = (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
                    uint8x8_t av = vreinterpret_u8_u32(vdup_n_u32(a32));
                    static const uint8_t s_avg_sh0[16] = {0,1,2,15, 3,4,5,15, 6,7,8,15, 9,10,11,15};
                    static const uint8_t s_avg_pack12[16] = {0,1,2, 4,5,6, 8,9,10, 12,13,14, 15,15,15,15};
                    const uint8x16_t sh0 = vld1q_u8(s_avg_sh0);
                    const uint8x16_t pack12 = vld1q_u8(s_avg_pack12);
                    acc[0] = (uint16_t)(acc[0] + dst[0]);
                    acc[1] = (uint16_t)(acc[1] + dst[1]);
                    acc[2] = (uint16_t)(acc[2] + dst[2]);
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t pb = vqtbl1q_u8(vld1q_u8(prev + i), sh0);
                        uint8x16_t ps = vqtbl1q_u8(vld1q_u8(src + i), sh0);
                        uint8x8_t b0 = vget_low_u8(pb),  b1 = vext_u8(b0, b0, 4);
                        uint8x8_t b2 = vget_high_u8(pb), b3 = vext_u8(b2, b2, 4);
                        uint8x8_t s0 = vget_low_u8(ps),  s1 = vext_u8(s0, s0, 4);
                        uint8x8_t s2 = vget_high_u8(ps), s3 = vext_u8(s2, s2, 4);
                        uint8x8_t a0 = vadd_u8(s0, vhadd_u8(av, b0));
                        uint8x8_t a1 = vadd_u8(s1, vhadd_u8(a0, b1));
                        uint8x8_t a2 = vadd_u8(s2, vhadd_u8(a1, b2));
                        uint8x8_t a3 = vadd_u8(s3, vhadd_u8(a2, b3));
                        av = a3;
                        uint8x8_t a01 = vreinterpret_u8_u32(vzip1_u32(vreinterpret_u32_u8(a0), vreinterpret_u32_u8(a1)));
                        uint8x8_t a23 = vreinterpret_u8_u32(vzip1_u32(vreinterpret_u32_u8(a2), vreinterpret_u32_u8(a3)));
                        uint8x16_t out12 = vqtbl1q_u8(vcombine_u8(a01, a23), pack12);
                        vst1q_u8(dst + i, out12);
                        vst1q_u16(acc + i, vaddw_u8(vld1q_u16(acc + i), vget_low_u8(out12)));
                        uint16x4_t hi4 = vget_low_u16(vmovl_u8(vget_high_u8(out12)));
                        vst1_u16(acc + i + 8u, vadd_u16(vld1_u16(acc + i + 8u), hi4));
                    }
                    for (; i < row_bytes; i++) {
                        uint8_t v = (uint8_t)(src[i] + (((unsigned)dst[i - 3] + (unsigned)prev[i]) >> 1));
                        dst[i] = v; acc[i] = (uint16_t)(acc[i] + v);
                    }
                }
#else
                for (; i + 3 <= row_bytes; i += 3) {
                    r = (src[i]     + ((r + prev[i])     >> 1)) & 0xFFu;
                    g = (src[i + 1] + ((g + prev[i + 1]) >> 1)) & 0xFFu;
                    b = (src[i + 2] + ((b + prev[i + 2]) >> 1)) & 0xFFu;
                    dst[i] = (uint8_t)r; dst[i + 1] = (uint8_t)g; dst[i + 2] = (uint8_t)b;
                }
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + (((unsigned)dst[i - 3] + (unsigned)prev[i]) >> 1));
                }
                for (size_t j = 0; j < row_bytes; j++) acc[j] = (uint16_t)(acc[j] + dst[j]);
#endif
            } else {
                bp_unfilter_png_row_disjoint(ftype, src, prev, dst, row_bytes, bpp);
                for (size_t i = 0; i < row_bytes; i++) acc[i] = (uint16_t)(acc[i] + dst[i]);
            }
            break;
        case 4: /* Paeth */
            if (bpp == 3 && prev && row_bytes >= 6) {
                int ar = (int)(uint8_t)(src[0] + prev[0]);
                int ag = (int)(uint8_t)(src[1] + prev[1]);
                int ab = (int)(uint8_t)(src[2] + prev[2]);
                int cr = prev[0], cg = prev[1], cb = prev[2];
                dst[0] = (uint8_t)ar; dst[1] = (uint8_t)ag; dst[2] = (uint8_t)ab;
                size_t i = 3;
#if defined(__ARM_NEON) || defined(__aarch64__)
                {
                    (void)cr; (void)cg; (void)cb;
                    int16_t a_init[4] = { (int16_t)ar, (int16_t)ag, (int16_t)ab, 0 };
                    int16x4_t av = vld1_s16(a_init);
                    const int16x8_t mask255q = vdupq_n_s16(255);
                    const int16x4_t mask255 = vdup_n_s16(255);
                    static const uint8_t s_sh0[16] = {0,1,2,15, 3,4,5,15, 6,7,8,15, 9,10,11,15};
                    static const uint8_t s_pack12[16] = {0,1,2, 4,5,6, 8,9,10, 12,13,14, 15,15,15,15};
                    const uint8x16_t sh0 = vld1q_u8(s_sh0);
                    const uint8x16_t pack12 = vld1q_u8(s_pack12);
                    acc[0] = (uint16_t)(acc[0] + dst[0]);
                    acc[1] = (uint16_t)(acc[1] + dst[1]);
                    acc[2] = (uint16_t)(acc[2] + dst[2]);
                    for (; i + 16 <= row_bytes; i += 12) {
                        uint8x16_t pb = vqtbl1q_u8(vld1q_u8(prev + i), sh0);
                        uint8x16_t pc = vqtbl1q_u8(vld1q_u8(prev + i - 3), sh0);
                        uint8x16_t ps = vqtbl1q_u8(vld1q_u8(src + i), sh0);
                        int16x8_t bv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(pb)));
                        int16x8_t cv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(pc)));
                        int16x8_t sv01 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(ps)));
                        int16x8_t e01 = vsubq_s16(cv01, bv01);
                        int16x8_t l01 = vaddq_s16(cv01, vaddq_s16(e01, e01));
                        int16x8_t ge01 = vreinterpretq_s16_u16(vcgeq_s16(bv01, cv01));
                        int16x8_t mid01 = vshrq_n_s16(vaddq_s16(vaddq_s16(vaddq_s16(cv01, cv01), e01), ge01), 1);
                        int16x8_t dlo01 = vminq_s16(bv01, l01), dhi01 = vmaxq_s16(bv01, l01);
                        int16x8_t clo01 = vandq_s16(vaddq_s16(vminq_s16(bv01, cv01), sv01), mask255q);
                        int16x8_t chi01 = vandq_s16(vaddq_s16(vmaxq_s16(bv01, cv01), sv01), mask255q);

                        int16x8_t bv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(pb)));
                        int16x8_t cv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(pc)));
                        int16x8_t sv23 = vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(ps)));
                        int16x8_t e23 = vsubq_s16(cv23, bv23);
                        int16x8_t l23 = vaddq_s16(cv23, vaddq_s16(e23, e23));
                        int16x8_t ge23 = vreinterpretq_s16_u16(vcgeq_s16(bv23, cv23));
                        int16x8_t mid23 = vshrq_n_s16(vaddq_s16(vaddq_s16(vaddq_s16(cv23, cv23), e23), ge23), 1);
                        int16x8_t dlo23 = vminq_s16(bv23, l23), dhi23 = vmaxq_s16(bv23, l23);
                        int16x8_t clo23 = vandq_s16(vaddq_s16(vminq_s16(bv23, cv23), sv23), mask255q);
                        int16x8_t chi23 = vandq_s16(vaddq_s16(vmaxq_s16(bv23, cv23), sv23), mask255q);

                        #define BP_PSTEP4V(SV, DLO, DHI, MID, CLO, CHI, OUT) do { \
                            uint16x4_t in_r = vand_u16(vcgt_s16(av, (DLO)), vclt_s16(av, (DHI))); \
                            int16x4_t bc_s = vbsl_s16(vcle_s16(av, (MID)), (CLO), (CHI)); \
                            int16x4_t a_s = vand_s16(vadd_s16(av, (SV)), mask255); \
                            av = vbsl_s16(in_r, bc_s, a_s); \
                            (OUT) = av; \
                        } while (0)
                        int16x4_t a0, a1, a2, a3;
                        BP_PSTEP4V(vget_low_s16(sv01),  vget_low_s16(dlo01),  vget_low_s16(dhi01),  vget_low_s16(mid01),  vget_low_s16(clo01),  vget_low_s16(chi01),  a0);
                        BP_PSTEP4V(vget_high_s16(sv01), vget_high_s16(dlo01), vget_high_s16(dhi01), vget_high_s16(mid01), vget_high_s16(clo01), vget_high_s16(chi01), a1);
                        BP_PSTEP4V(vget_low_s16(sv23),  vget_low_s16(dlo23),  vget_low_s16(dhi23),  vget_low_s16(mid23),  vget_low_s16(clo23),  vget_low_s16(chi23),  a2);
                        BP_PSTEP4V(vget_high_s16(sv23), vget_high_s16(dlo23), vget_high_s16(dhi23), vget_high_s16(mid23), vget_high_s16(clo23), vget_high_s16(chi23), a3);
                        #undef BP_PSTEP4V
                        uint8x16_t out_rgba = vcombine_u8(vmovn_u16(vreinterpretq_u16_s16(vcombine_s16(a0, a1))),
                                                          vmovn_u16(vreinterpretq_u16_s16(vcombine_s16(a2, a3))));
                        uint8x16_t out12 = vqtbl1q_u8(out_rgba, pack12);
                        vst1q_u8(dst + i, out12);
                        vst1q_u16(acc + i, vaddw_u8(vld1q_u16(acc + i), vget_low_u8(out12)));
                        uint16x4_t hi4 = vget_low_u16(vmovl_u8(vget_high_u8(out12)));
                        vst1_u16(acc + i + 8u, vadd_u16(vld1_u16(acc + i + 8u), hi4));
                    }
                    for (; i < row_bytes; i++) {
                        uint8_t v = (uint8_t)(src[i] + bp_paeth(dst[i - 3], prev[i], prev[i - 3]));
                        dst[i] = v; acc[i] = (uint16_t)(acc[i] + v);
                    }
                }
#else
                for (; i + 3 <= row_bytes; i += 3) {
                    int br = prev[i], bg = prev[i + 1], bb = prev[i + 2];
                    int sr = src[i],  sg = src[i + 1],  sb = src[i + 2];
                    int dbr = br - cr, dar = ar - cr;
                    int par = dbr < 0 ? -dbr : dbr, pbr = dar < 0 ? -dar : dar;
                    int dcr = dbr + dar, pcr = dcr < 0 ? -dcr : dcr;
                    int prr = (par <= pbr && par <= pcr) ? ar : (pbr <= pcr ? br : cr);
                    ar = (sr + prr) & 0xFF; cr = br;
                    int dbg = bg - cg, dag = ag - cg;
                    int pag = dbg < 0 ? -dbg : dbg, pbg = dag < 0 ? -dag : dag;
                    int dcg = dbg + dag, pcg = dcg < 0 ? -dcg : dcg;
                    int prg = (pag <= pbg && pag <= pcg) ? ag : (pbg <= pcg ? bg : cg);
                    ag = (sg + prg) & 0xFF; cg = bg;
                    int dbb = bb - cb, dab = ab - cb;
                    int pab = dbb < 0 ? -dbb : dbb, pbb = dab < 0 ? -dab : dab;
                    int dcb = dbb + dab, pcb = dcb < 0 ? -dcb : dcb;
                    int prb = (pab <= pbb && pab <= pcb) ? ab : (pbb <= pcb ? bb : cb);
                    ab = (sb + prb) & 0xFF; cb = bb;
                    dst[i] = (uint8_t)ar; dst[i + 1] = (uint8_t)ag; dst[i + 2] = (uint8_t)ab;
                }
                for (; i < row_bytes; i++) {
                    dst[i] = (uint8_t)(src[i] + bp_paeth(dst[i - 3], prev[i], prev[i - 3]));
                }
                for (size_t j = 0; j < row_bytes; j++) acc[j] = (uint16_t)(acc[j] + dst[j]);
#endif
            } else {
                bp_unfilter_png_row_disjoint(ftype, src, prev, dst, row_bytes, bpp);
                for (size_t i = 0; i < row_bytes; i++) acc[i] = (uint16_t)(acc[i] + dst[i]);
            }
            break;
    }
}

static void bp_apply_tiff_row(uint8_t *row, size_t row_bytes, size_t columns, int colors, int bpc) {
    if (bpc == 8) {
        size_t stride = (size_t)colors;
        for (size_t i = stride; i < row_bytes; i++) {
            row[i] = (uint8_t)(row[i] + row[i - stride]);
        }
    } else if (bpc == 16) {
        size_t stride = (size_t)colors * 2;
        for (size_t i = stride; i + 1 < row_bytes; i += 2) {
            uint16_t cur = ((uint16_t)row[i] << 8) | row[i + 1];
            uint16_t prv = ((uint16_t)row[i - stride] << 8) | row[i - stride + 1];
            uint16_t sum = (uint16_t)(cur + prv);
            row[i] = (uint8_t)(sum >> 8);
            row[i + 1] = (uint8_t)(sum & 0xFFu);
        }
    } else if (bpc == 1 || bpc == 2 || bpc == 4) {
        uint8_t mask = (uint8_t)((1u << bpc) - 1u);
        int ppb = 8 / bpc;
        uint8_t prev[64];
        if (colors > 64) return;
        memset(prev, 0, (size_t)colors);
        size_t total_samples = columns * (size_t)colors;
        for (size_t s = 0; s < total_samples; s++) {
            size_t byte_idx = s / (size_t)ppb;
            if (byte_idx >= row_bytes) break;
            int shift = (ppb - 1 - (int)(s % (size_t)ppb)) * bpc;
            uint8_t val = (row[byte_idx] >> shift) & mask;
            size_t c = s % (size_t)colors;
            uint8_t sum = (uint8_t)((val + prev[c]) & mask);
            prev[c] = sum;
            row[byte_idx] = (uint8_t)((row[byte_idx] & ~(mask << shift)) | (sum << shift));
        }
    }
}

static uint8_t *bp_apply_predictor(uint8_t *buf, size_t *len_io, const bp_val *parms,
                                   bp_doc *doc, bp_arena *arena) {
    if (!buf || !parms || parms->type != BP_VAL_DICT) return buf;

    int predictor = (int)bp_val_int(bp_dict_get_resolved(doc, arena, parms, "Predictor"), 1);
    if (predictor <= 1) return buf;

    int colors = (int)bp_val_int(bp_dict_get_resolved(doc, arena, parms, "Colors"), 1);
    int bpc = (int)bp_val_int(bp_dict_get_resolved(doc, arena, parms, "BitsPerComponent"), 8);
    int64_t columns = bp_val_int(bp_dict_get_resolved(doc, arena, parms, "Columns"), 1);

    if (colors < 1 || bpc < 1 || columns < 1) return buf;
    size_t row_bits = (size_t)columns * (size_t)colors * (size_t)bpc;
    size_t row_bytes = (row_bits + 7u) / 8u;
    if (row_bytes == 0) return buf;

    size_t len = *len_io;

    if (predictor == 2) {
        size_t n_rows = len / row_bytes;
        for (size_t r = 0; r < n_rows; r++) {
            bp_apply_tiff_row(buf + r * row_bytes, row_bytes, (size_t)columns, colors, bpc);
        }
        return buf;
    }

    if (predictor >= 10) {
        size_t bpp = ((size_t)colors * (size_t)bpc + 7u) / 8u;
        if (bpp < 1) bpp = 1;
        size_t stride = row_bytes + 1;
        size_t n_rows = len / stride;
        size_t rem = len % stride;

        /* In-place unfiltering: dst offset (r * row_bytes) is always <= src offset (r * (row_bytes + 1) + 1) */
        for (size_t r = 0; r < n_rows; r++) {
            const uint8_t *src_row = buf + r * stride;
            uint8_t ftype = src_row[0];
            uint8_t *dst_row = buf + r * row_bytes;
            const uint8_t *prev = (r > 0) ? (buf + (r - 1) * row_bytes) : NULL;
            bp_unfilter_png_row(ftype, src_row + 1, prev, dst_row, row_bytes, bpp);
        }
        size_t out_len = n_rows * row_bytes;
        if (rem > 1) {
            size_t tail_bytes = rem - 1;
            const uint8_t *src_row = buf + n_rows * stride;
            uint8_t *dst_row = buf + out_len;
            const uint8_t *prev = (n_rows > 0) ? (buf + (n_rows - 1) * row_bytes) : NULL;
            bp_unfilter_png_row(src_row[0], src_row + 1, prev, dst_row, tail_bytes, bpp);
            out_len += tail_bytes;
        }
        *len_io = out_len;
        return buf;
    }

    return buf;
}

/* ==================== Stream Decoder ==================== */

static bool bp_name_eq(const bp_val *v, const char *a, const char *b) {
    if (!v || v->type != BP_VAL_NAME) return false;
    return strcmp(v->u.str.s, a) == 0 || (b && strcmp(v->u.str.s, b) == 0);
}

/* Shallow-resolve a DecodeParms dictionary: indirect values inside it (for example
 * /K 7 0 R or /JBIG2Globals 8 0 R) are replaced by their objects in an arena copy.
 * Fax and JBIG2 decoders receive this dictionary without a document handle. */
static const bp_val *bp_resolve_params_dict(bp_doc *doc, bp_arena *arena, const bp_val *p) {
    if (!p || p->type != BP_VAL_DICT) return NULL;
    bool has_ref = false;
    for (int i = 0; i < p->u.dict.len; i++) {
        if (p->u.dict.kvs[i].val && p->u.dict.kvs[i].val->type == BP_VAL_REF) {
            has_ref = true;
            break;
        }
    }
    if (!has_ref || !arena) return p;
    bp_val *copy = (bp_val *)bp_arena_alloc(arena, sizeof(bp_val));
    bp_dict_kv *kvs = (bp_dict_kv *)bp_arena_alloc(arena, sizeof(bp_dict_kv) * (size_t)p->u.dict.len);
    if (!copy || !kvs) return p;
    memset(copy, 0, sizeof(*copy));
    copy->type = BP_VAL_DICT;
    copy->u.dict.kvs = kvs;
    copy->u.dict.len = p->u.dict.len;
    copy->u.dict.cap = p->u.dict.len;
    for (int i = 0; i < p->u.dict.len; i++) {
        kvs[i].key = p->u.dict.kvs[i].key;
        bp_val *rv = bp_resolve(doc, arena, p->u.dict.kvs[i].val);
        kvs[i].val = rv ? rv : p->u.dict.kvs[i].val;
    }
    return copy;
}

static bool bp_filter_is_fax(const bp_val *f) {
    return bp_name_eq(f, "CCITTFaxDecode", "CCF") || bp_name_eq(f, "FaxDecode", NULL);
}

static bool bp_filter_is_jbig2(const bp_val *f) {
    return bp_name_eq(f, "JBIG2Decode", NULL) || bp_name_eq(f, "JB2Decode", NULL);
}

static bool bp_filter_is_jpx(const bp_val *f) {
    return bp_name_eq(f, "JPXDecode", NULL);
}

/* Output size of the packed 1-bit decoders (PDF polarity). */
static bool bp_packed1_size(int width, int height, size_t *out_len) {
    if (width <= 0 || height <= 0) return false;
    size_t row_bytes = ((size_t)width + 7u) / 8u;
    if ((uint64_t)height > SIZE_MAX / row_bytes) return false;
    *out_len = row_bytes * (size_t)height;
    return true;
}

#define BP_STREAM_MAX_DECODE_DEPTH 8

static uint8_t *bp_decode_stream_depth(bp_doc *doc, bp_arena *arena, const bp_val *stm_val,
                                       size_t *out_len, int depth, int *jpx_comps_out,
                                       int jpx_target_max, int *jpx_w_out, int *jpx_h_out) {
    if (out_len) *out_len = 0;
    if (jpx_w_out) *jpx_w_out = 0;
    if (jpx_h_out) *jpx_h_out = 0;
    if (!doc || !stm_val || stm_val->type != BP_VAL_STREAM) return NULL;

    size_t off = stm_val->u.stream.data_off;
    size_t len = stm_val->u.stream.data_len;
    const uint8_t *mem = stm_val->u.stream.mem_data;
    if (!mem && (off > doc->data_len || len > doc->data_len - off)) return NULL;

    const bp_val *dict = stm_val->u.stream.dict;
    bp_val *filter_val = dict ? bp_dict_get_resolved(doc, arena, dict, "Filter") : NULL;
    bp_val *dp_val = dict ? bp_dict_get_resolved(doc, arena, dict, "DecodeParms") : NULL;
    if (!dp_val && dict) dp_val = bp_dict_get_resolved(doc, arena, dict, "DP");

    const bp_val *filters[16];
    const bp_val *parms[16];
    int n_filters = 0;

    if (filter_val) {
        if (filter_val->type == BP_VAL_NAME) {
            filters[0] = filter_val;
            parms[0] = (dp_val && dp_val->type == BP_VAL_DICT) ? dp_val : NULL;
            n_filters = 1;
        } else if (filter_val->type == BP_VAL_ARRAY) {
            for (int i = 0; i < filter_val->u.arr.len && n_filters < 16; i++) {
                bp_val *fv = bp_resolve(doc, arena, filter_val->u.arr.items[i]);
                if (!fv || fv->type != BP_VAL_NAME) continue;
                bp_val *pv = NULL;
                if (dp_val) {
                    if (dp_val->type == BP_VAL_ARRAY && i < dp_val->u.arr.len) {
                        pv = bp_resolve(doc, arena, dp_val->u.arr.items[i]);
                    } else if (dp_val->type == BP_VAL_DICT && i == 0) {
                        pv = dp_val;
                    }
                }
                filters[n_filters] = fv;
                parms[n_filters] = (pv && pv->type == BP_VAL_DICT) ? pv : NULL;
                n_filters++;
            }
        }
    }

    uint8_t *cur = (uint8_t *)malloc(len ? len : 1);
    if (!cur) return NULL;
    if (len > 0) {
        if (mem) {
            memcpy(cur, mem, len);
        } else if (doc->owns_mmap && doc->fd >= 0 && len > 1024u * 1024u) {
            if (bp_pread_exact(doc->fd, cur, len, off) != (ssize_t)len) {
                free(cur);
                return NULL;
            }
        } else {
            memcpy(cur, doc->data + off, len);
        }
    }
    size_t cur_len = len;

    /* Encrypted payloads are decrypted before their PDF filters run. This
     * happens on a private copy, so the mapped file and caller memory are
     * never modified and no plaintext temporary file is created. */
    if (doc->encrypted &&
        !bp_crypt_decrypt_stream_data(doc, arena, stm_val, &cur, &cur_len)) {
        free(cur);
        return NULL;
    }

    for (int i = 0; i < n_filters; i++) {
        const bp_val *f = filters[i];
        const bp_val *p = parms[i];
        uint8_t *next = NULL;
        size_t next_len = 0;

        if (bp_name_eq(f, "FlateDecode", "Fl")) {
            if (bp_flate_decompress(cur, cur_len, &next, &next_len) != 0) {
                free(cur);
                return NULL;
            }
            free(cur);
            cur = bp_apply_predictor(next, &next_len, p, doc, arena);
            cur_len = next_len;
        } else if (bp_name_eq(f, "ASCIIHexDecode", "AHx")) {
            next = bp_decode_ascii_hex(cur, cur_len, &next_len);
            free(cur);
            if (!next) return NULL;
            cur = next;
            cur_len = next_len;
        } else if (bp_name_eq(f, "ASCII85Decode", "A85")) {
            next = bp_decode_ascii85(cur, cur_len, &next_len);
            free(cur);
            if (!next) return NULL;
            cur = next;
            cur_len = next_len;
        } else if (bp_name_eq(f, "RunLengthDecode", "RL")) {
            next = bp_decode_run_length(cur, cur_len, &next_len);
            free(cur);
            if (!next) return NULL;
            cur = next;
            cur_len = next_len;
        } else if (bp_name_eq(f, "LZWDecode", "LZW")) {
            int early = 1;
            if (p) {
                early = (int)bp_val_int(bp_dict_get_resolved(doc, arena, p, "EarlyChange"), 1);
            }
            next = bp_decode_lzw(cur, cur_len, early != 0, &next_len);
            free(cur);
            if (!next) return NULL;
            cur = bp_apply_predictor(next, &next_len, p, doc, arena);
            cur_len = next_len;
        } else if (bp_name_eq(f, "DCTDecode", "DCT")) {
            /* Pass through JPEG bytes untouched for bp_render_image_xobject */
            continue;
        } else if (bp_filter_is_fax(f)) {
            const bp_val *rp = bp_resolve_params_dict(doc, arena, p);
            int fw = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Width"), 0);
            int fh = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Height"), 0);
            if (fw <= 0) fw = (int)bp_val_int(bp_dict_get_resolved(doc, arena, rp, "Columns"), 1728);
            if (fh <= 0) fh = (int)bp_val_int(bp_dict_get_resolved(doc, arena, rp, "Rows"), 0);
            size_t out_sz = 0;
            if (!bp_packed1_size(fw, fh, &out_sz)) { free(cur); return NULL; }
            uint8_t *out = bp_fax_decode(cur, cur_len, fw, fh, rp);
            free(cur);
            if (!out) return NULL;
            cur = out;
            cur_len = out_sz;
        } else if (bp_filter_is_jbig2(f)) {
            const bp_val *rp = bp_resolve_params_dict(doc, arena, p);
            int jw = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Width"), 0);
            int jh = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Height"), 0);
            if (jw <= 0) jw = (int)bp_val_int(bp_dict_get_resolved(doc, arena, rp, "Columns"), 0);
            if (jh <= 0) jh = (int)bp_val_int(bp_dict_get_resolved(doc, arena, rp, "Rows"), 0);
            size_t out_sz = 0;
            if (!bp_packed1_size(jw, jh, &out_sz)) { free(cur); return NULL; }
            uint8_t *gbuf = NULL;
            size_t glen = 0;
            bp_val *gval = bp_dict_get_resolved(doc, arena, rp, "JBIG2Globals");
            if (gval && gval->type == BP_VAL_STREAM) {
                if (depth >= BP_STREAM_MAX_DECODE_DEPTH) { free(cur); return NULL; }
                gbuf = bp_decode_stream_depth(doc, arena, gval, &glen, depth + 1, NULL, 0, NULL, NULL);
                if (!gbuf) { free(cur); return NULL; }
            }
            uint8_t *out = bp_jbig2_decode(cur, cur_len, jw, jh,
                                           glen ? gbuf : NULL, glen);
            free(gbuf);
            free(cur);
            if (!out) return NULL;
            cur = out;
            cur_len = out_sz;
        } else if (bp_filter_is_jpx(f)) {
            int jw = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Width"), 0);
            int jh = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Height"), 0);
            int comps = 0;
            int ow = jw, oh = jh;
            int target_lim = jpx_target_max > 0 ? jpx_target_max : (jw > jh ? jw : jh);
            uint8_t *out = bp_jpx_decode_target(cur, cur_len, jw, jh, target_lim,
                                                &ow, &oh, &comps);
            free(cur);
            if (!out) return NULL;
            if (jw <= 0 || jh <= 0 || ow <= 0 || oh <= 0 || comps <= 0 || comps > 16 ||
                (uint64_t)ow > SIZE_MAX / (uint64_t)oh) {
                free(out);
                return NULL;
            }
            size_t npx = (size_t)ow * (size_t)oh;
            if ((uint64_t)npx > SIZE_MAX / (uint64_t)comps) {
                free(out);
                return NULL;
            }
            cur = out;
            cur_len = npx * (size_t)comps;
            if (jpx_comps_out) *jpx_comps_out = comps;
            if (jpx_w_out) *jpx_w_out = ow;
            if (jpx_h_out) *jpx_h_out = oh;
        } else {
            /* Unknown/unsupported filter: keep current bytes */
            continue;
        }
    }

    if (out_len) *out_len = cur_len;
    return cur;
}

uint8_t *bp_decode_stream(bp_doc *doc, bp_arena *arena, const bp_val *stm_val, size_t *out_len) {
    return bp_decode_stream_depth(doc, arena, stm_val, out_len, 0, NULL, 0, NULL, NULL);
}

/* ==================== ColorSpace & Image Metadata ==================== */

typedef enum bp_cs_type {
    BP_CS_GRAY = 0,
    BP_CS_RGB,
    BP_CS_CMYK,
    BP_CS_LAB,
    BP_CS_INDEXED,
    BP_CS_CALRGB
} bp_cs_type;

typedef struct bp_image_info {
    int64_t img_w;
    int64_t img_h;
    int bpc;
    int comps;
    bp_cs_type cs_type;
    bp_cs_type base_cs;
    bool is_mask;
    int hival;
    uint8_t palette[256 * 3];
    double dmin[4];
    double dmax[4];
    double lab_range[4];
    double cal_gamma[3];
    double cal_mat[9];
    double cal_wp[3];
    bool is_default_decode;
    bool cs_missing;
    bool is_icc;       /* ColorSpace is ICCBased; cs_type is the /Alternate or N fallback */
    bool is_tint_cs;   /* ColorSpace is Separation or DeviceN (tint transform to alternate) */

    bool is_dct;
    bool is_flate;
    bool is_raw;
    bool is_fax;
    bool is_jbig2;
    bool is_jpx;
    int predictor;
    int pred_colors;
    int pred_bpc;
    int64_t pred_cols;
} bp_image_info;

static void bp_cmyk_to_rgb(float c, float m, float y, float k, float *r, float *g, float *b) {
    c = bp_clampf(c, 0.0f, 1.0f);
    m = bp_clampf(m, 0.0f, 1.0f);
    y = bp_clampf(y, 0.0f, 1.0f);
    k = bp_clampf(k, 0.0f, 1.0f);
    float c1 = 1.0f - c, m1 = 1.0f - m, y1 = 1.0f - y, k1 = 1.0f - k;
    float rr, gg, bb, x;
    x = c1 * m1 * y1 * k1; rr = x; gg = x; bb = x;
    x = c1 * m1 * y1 * k;  rr += 0.1373f * x; gg += 0.1216f * x; bb += 0.1255f * x;
    x = c1 * m1 * y  * k1; rr += x;           gg += 0.9490f * x;
    x = c1 * m1 * y  * k;  rr += 0.1098f * x; gg += 0.1020f * x;
    x = c1 * m  * y1 * k1; rr += 0.9255f * x;                    bb += 0.5490f * x;
    x = c1 * m  * y1 * k;  rr += 0.1412f * x;
    x = c1 * m  * y  * k1; rr += 0.9294f * x; gg += 0.1098f * x; bb += 0.1412f * x;
    x = c1 * m  * y  * k;  rr += 0.1333f * x;
    x = c  * m1 * y1 * k1;                    gg += 0.6784f * x; bb += 0.9373f * x;
    x = c  * m1 * y1 * k;                     gg += 0.0588f * x; bb += 0.1412f * x;
    x = c  * m1 * y  * k1;                    gg += 0.6510f * x; bb += 0.3137f * x;
    x = c  * m1 * y  * k;                     gg += 0.0745f * x;
    x = c  * m  * y1 * k1; rr += 0.1804f * x; gg += 0.1922f * x; bb += 0.5725f * x;
    x = c  * m  * y1 * k;                                        bb += 0.0078f * x;
    x = c  * m  * y  * k1; rr += 0.2118f * x; gg += 0.2119f * x; bb += 0.2235f * x;
    *r = bp_clampf(rr, 0.0f, 1.0f);
    *g = bp_clampf(gg, 0.0f, 1.0f);
    *b = bp_clampf(bb, 0.0f, 1.0f);
}

static void bp_lab_to_rgb(float L, float a, float b_ch, float *r, float *g, float *b) {
    float fy = (L + 16.0f) / 116.0f;
    float fx = a / 500.0f + fy;
    float fz = fy - b_ch / 200.0f;
    float x = (fx * fx * fx > 0.008856f) ? (fx * fx * fx) : ((fx - 16.0f / 116.0f) / 7.787f);
    float y = (L > 7.9996f) ? (fy * fy * fy) : (L / 903.3f);
    float z = (fz * fz * fz > 0.008856f) ? (fz * fz * fz) : ((fz - 16.0f / 116.0f) / 7.787f);
    /* D65 approximate */
    x *= 0.95047f;
    z *= 1.08883f;
    float rl =  3.2406f * x - 1.5372f * y - 0.4986f * z;
    float gl = -0.9689f * x + 1.8758f * y + 0.0415f * z;
    float bl =  0.0557f * x - 0.2040f * y + 1.0570f * z;
    *r = bp_clampf(rl <= 0.0031308f ? 12.92f * rl : 1.055f * powf(rl > 0 ? rl : 0, 1.0f / 2.4f) - 0.055f, 0.0f, 1.0f);
    *g = bp_clampf(gl <= 0.0031308f ? 12.92f * gl : 1.055f * powf(gl > 0 ? gl : 0, 1.0f / 2.4f) - 0.055f, 0.0f, 1.0f);
    *b = bp_clampf(bl <= 0.0031308f ? 12.92f * bl : 1.055f * powf(bl > 0 ? bl : 0, 1.0f / 2.4f) - 0.055f, 0.0f, 1.0f);
}

static void bp_parse_base_cs(bp_doc *doc, bp_arena *arena, bp_val *cs,
                             bp_cs_type *out_type, int *out_comps) {
    *out_type = BP_CS_RGB;
    *out_comps = 3;
    if (!cs) return;
    cs = bp_resolve(doc, arena, cs);
    if (!cs) return;

    if (cs->type == BP_VAL_NAME) {
        if (bp_name_eq(cs, "DeviceGray", "G")) { *out_type = BP_CS_GRAY; *out_comps = 1; }
        else if (bp_name_eq(cs, "DeviceRGB", "RGB")) { *out_type = BP_CS_RGB; *out_comps = 3; }
        else if (bp_name_eq(cs, "DeviceCMYK", "CMYK")) { *out_type = BP_CS_CMYK; *out_comps = 4; }
        return;
    }

    if (cs->type == BP_VAL_ARRAY && cs->u.arr.len > 0) {
        bp_val *head = bp_resolve(doc, arena, cs->u.arr.items[0]);
        if (bp_name_eq(head, "DeviceGray", "G") || bp_name_eq(head, "CalGray", NULL)) {
            *out_type = BP_CS_GRAY; *out_comps = 1;
        } else if (bp_name_eq(head, "DeviceRGB", "RGB") || bp_name_eq(head, "CalRGB", NULL)) {
            *out_type = BP_CS_RGB; *out_comps = 3;
        } else if (bp_name_eq(head, "DeviceCMYK", "CMYK")) {
            *out_type = BP_CS_CMYK; *out_comps = 4;
        } else if (bp_name_eq(head, "Lab", NULL)) {
            *out_type = BP_CS_LAB; *out_comps = 3;
        } else if (bp_name_eq(head, "ICCBased", NULL) && cs->u.arr.len >= 2) {
            bp_val *icc = bp_resolve(doc, arena, cs->u.arr.items[1]);
            const bp_val *icc_dict = (icc && icc->type == BP_VAL_STREAM) ? icc->u.stream.dict : icc;
            int n = (int)bp_val_int(bp_dict_get_resolved(doc, arena, icc_dict, "N"), 3);
            if (n == 1) { *out_type = BP_CS_GRAY; *out_comps = 1; }
            else if (n == 4) { *out_type = BP_CS_CMYK; *out_comps = 4; }
            else { *out_type = BP_CS_RGB; *out_comps = 3; }
        } else if (bp_name_eq(head, "Separation", NULL)) {
            *out_type = BP_CS_GRAY; *out_comps = 1;
        }
    }
}

/* Indexed palette base colour spaces can themselves be Separation or DeviceN.
 * The lookup bytes are then tint values that pass through the tint transform
 * to an alternate space before conversion to RGB. Compile the transform chain
 * once per image and reuse it for every palette entry. */
#define BP_PAL_MAX_COMPS 16
#define BP_PAL_MAX_DEPTH 8

typedef struct bp_pal_cs {
    bp_cs_type basic;          /* gray/rgb/cmyk/lab conversion at the leaves */
    int comps;                 /* input components: lookup stride for this space */
    bp_ps_func *tint;          /* non-NULL for Separation / DeviceN */
    struct bp_pal_cs *alt;     /* alternate space reached through tint */
} bp_pal_cs;

static void bp_pal_cs_default(bp_pal_cs *cs) {
    memset(cs, 0, sizeof(*cs));
    cs->basic = BP_CS_RGB;
    cs->comps = 3;
}

static void bp_pal_cs_destroy(bp_pal_cs *cs) {
    if (!cs) return;
    if (cs->tint) bp_func_free(cs->tint);
    if (cs->alt) {
        bp_pal_cs_destroy(cs->alt);
        free(cs->alt);
    }
    memset(cs, 0, sizeof(*cs));
}

static bool bp_pal_cs_parse(bp_doc *doc, bp_arena *arena, bp_val *cs_val,
                            bp_pal_cs *out, int depth) {
    bp_pal_cs cur;
    bool ok = false;
    bp_pal_cs_default(&cur);
    if (depth > BP_PAL_MAX_DEPTH) goto done;
    cs_val = bp_resolve(doc, arena, cs_val);
    if (!cs_val) goto done;

    if (cs_val->type == BP_VAL_NAME) {
        if (bp_name_eq(cs_val, "DeviceGray", "G")) {
            cur.basic = BP_CS_GRAY; cur.comps = 1; ok = true;
        } else if (bp_name_eq(cs_val, "DeviceRGB", "RGB")) {
            cur.basic = BP_CS_RGB; cur.comps = 3; ok = true;
        } else if (bp_name_eq(cs_val, "DeviceCMYK", "CMYK")) {
            cur.basic = BP_CS_CMYK; cur.comps = 4; ok = true;
        }
        goto done;
    }

    if (cs_val->type != BP_VAL_ARRAY || cs_val->u.arr.len <= 0) goto done;
    bp_val *head = bp_resolve(doc, arena, cs_val->u.arr.items[0]);
    if (!head) goto done;

    if (bp_name_eq(head, "DeviceGray", "G") || bp_name_eq(head, "CalGray", NULL)) {
        cur.basic = BP_CS_GRAY; cur.comps = 1; ok = true;
    } else if (bp_name_eq(head, "DeviceRGB", "RGB") || bp_name_eq(head, "CalRGB", NULL)) {
        cur.basic = BP_CS_RGB; cur.comps = 3; ok = true;
    } else if (bp_name_eq(head, "DeviceCMYK", "CMYK")) {
        cur.basic = BP_CS_CMYK; cur.comps = 4; ok = true;
    } else if (bp_name_eq(head, "Lab", NULL)) {
        cur.basic = BP_CS_LAB; cur.comps = 3; ok = true;
    } else if (bp_name_eq(head, "ICCBased", NULL)) {
        int n = 3;
        bp_val *icc = (cs_val->u.arr.len >= 2)
                          ? bp_resolve(doc, arena, cs_val->u.arr.items[1]) : NULL;
        if (icc) {
            const bp_val *icc_dict = (icc->type == BP_VAL_STREAM) ? icc->u.stream.dict : icc;
            n = (int)bp_val_int(bp_dict_get_resolved(doc, arena, icc_dict, "N"), 3);
        }
        if (n == 1) { cur.basic = BP_CS_GRAY; cur.comps = 1; }
        else if (n == 4) { cur.basic = BP_CS_CMYK; cur.comps = 4; }
        else { cur.basic = BP_CS_RGB; cur.comps = 3; }
        ok = true;
    } else if (bp_name_eq(head, "Separation", NULL) || bp_name_eq(head, "DeviceN", NULL)) {
        bool is_devicen = bp_name_eq(head, "DeviceN", NULL);
        if (cs_val->u.arr.len < 4) goto done;
        int n_in = 1;
        if (is_devicen) {
            bp_val *names = bp_resolve(doc, arena, cs_val->u.arr.items[1]);
            if (!names || names->type != BP_VAL_ARRAY || names->u.arr.len <= 0 ||
                names->u.arr.len > BP_PAL_MAX_COMPS) {
                goto done;
            }
            n_in = (int)names->u.arr.len;
        }
        cur.alt = (bp_pal_cs *)calloc(1, sizeof(*cur.alt));
        if (!cur.alt) goto done;
        /* An unrecognized alternate keeps the parser's RGB default. */
        (void)bp_pal_cs_parse(doc, arena, cs_val->u.arr.items[2], cur.alt, depth + 1);
        cur.tint = bp_func_compile(doc, arena, cs_val->u.arr.items[3]);
        if (!cur.tint) goto done;
        cur.comps = n_in;
        cur.basic = cur.alt->basic;
        ok = true;
    }

done:
    if (!ok) {
        bp_pal_cs_destroy(&cur);
        bp_pal_cs_default(&cur);
    }
    *out = cur;
    return ok;
}

/* Convert lookup bytes to the base space's input components. Tint spaces take
 * values in [0,1]; a direct Lab palette stores calibrated L/a/b bytes. */
static void bp_pal_lookup_values(const bp_pal_cs *cs, const uint8_t *src,
                                 double vals[BP_PAL_MAX_COMPS]) {
    memset(vals, 0, (size_t)BP_PAL_MAX_COMPS * sizeof(*vals));
    if (!cs) return;
    for (int i = 0; i < cs->comps && i < BP_PAL_MAX_COMPS; i++) {
        vals[i] = (double)src[i] / 255.0;
    }
    if (!cs->tint && cs->basic == BP_CS_LAB && cs->comps >= 3) {
        vals[0] = (double)((float)src[0] * (100.0f / 255.0f));
        vals[1] = (double)((int)src[1] - 128);
        vals[2] = (double)((int)src[2] - 128);
    }
}

static uint8_t bp_pal_quant(double v) {
    if (!(v > 0.0)) v = 0.0;
    if (v > 1.0) v = 1.0;
    return (uint8_t)(v * 255.0 + 0.5);
}

static void bp_pal_to_rgb(const bp_pal_cs *cs, const double *vals, int n_vals,
                          uint8_t rgb[3], int depth) {
    rgb[0] = rgb[1] = rgb[2] = 0;
    if (!cs || depth > BP_PAL_MAX_DEPTH + 2) return;

    if (cs->tint) {
        double in[BP_PAL_MAX_COMPS], altv[BP_PAL_MAX_COMPS];
        int n_alt = cs->alt ? cs->alt->comps : 0;
        if (!cs->alt || cs->comps <= 0 || cs->comps > BP_PAL_MAX_COMPS ||
            n_alt <= 0 || n_alt > BP_PAL_MAX_COMPS) {
            return;
        }
        memset(in, 0, sizeof(in));
        memset(altv, 0, sizeof(altv));
        for (int i = 0; i < cs->comps && i < n_vals; i++) {
            in[i] = bp_clampd(vals[i], 0.0, 1.0);
        }
        bp_func_eval(cs->tint, in, cs->comps, altv, n_alt);
        bp_pal_to_rgb(cs->alt, altv, n_alt, rgb, depth + 1);
        return;
    }

    float fr = 0.0f, fg = 0.0f, fb = 0.0f;
    switch (cs->basic) {
    case BP_CS_GRAY:
        if (n_vals >= 1) rgb[0] = rgb[1] = rgb[2] = bp_pal_quant(vals[0]);
        break;
    case BP_CS_RGB:
        if (n_vals >= 3) {
            rgb[0] = bp_pal_quant(vals[0]);
            rgb[1] = bp_pal_quant(vals[1]);
            rgb[2] = bp_pal_quant(vals[2]);
        }
        break;
    case BP_CS_CMYK:
        if (n_vals >= 4) {
            bp_cmyk_to_rgb((float)bp_clampd(vals[0], 0.0, 1.0),
                           (float)bp_clampd(vals[1], 0.0, 1.0),
                           (float)bp_clampd(vals[2], 0.0, 1.0),
                           (float)bp_clampd(vals[3], 0.0, 1.0), &fr, &fg, &fb);
            rgb[0] = (uint8_t)(fr * 255.0f + 0.5f);
            rgb[1] = (uint8_t)(fg * 255.0f + 0.5f);
            rgb[2] = (uint8_t)(fb * 255.0f + 0.5f);
        }
        break;
    case BP_CS_LAB:
        if (n_vals >= 3) {
            bp_lab_to_rgb((float)vals[0], (float)vals[1], (float)vals[2], &fr, &fg, &fb);
            rgb[0] = (uint8_t)(fr * 255.0f + 0.5f);
            rgb[1] = (uint8_t)(fg * 255.0f + 0.5f);
            rgb[2] = (uint8_t)(fb * 255.0f + 0.5f);
        }
        break;
    default:
        break;
    }
}

static void bp_parse_indexed_cs(bp_doc *doc, bp_arena *arena, bp_val *cs, bp_image_info *info) {
    info->cs_type = BP_CS_INDEXED;
    info->comps = 1;
    info->base_cs = BP_CS_RGB;
    info->hival = 255;
    memset(info->palette, 0, sizeof(info->palette));

    if (!cs || cs->type != BP_VAL_ARRAY || cs->u.arr.len < 4) return;
    bp_val *base_cs = bp_resolve(doc, arena, cs->u.arr.items[1]);
    bp_pal_cs base;
    (void)bp_pal_cs_parse(doc, arena, base_cs, &base, 0);
    info->base_cs = base.basic;
    int base_comps = base.comps;
    if (base_comps <= 0 || base_comps > BP_PAL_MAX_COMPS) base_comps = 3;

    int hival = (int)bp_val_int(bp_resolve(doc, arena, cs->u.arr.items[2]), 255);
    if (hival < 0) hival = 0;
    if (hival > 255) hival = 255;
    info->hival = hival;

    bp_val *lookup = bp_resolve(doc, arena, cs->u.arr.items[3]);
    const uint8_t *tbl = NULL;
    size_t tbl_len = 0;
    uint8_t *decoded = NULL;

    if (lookup && lookup->type == BP_VAL_STR) {
        tbl = (const uint8_t *)lookup->u.str.s;
        tbl_len = lookup->u.str.len;
    } else if (lookup && lookup->type == BP_VAL_STREAM) {
        decoded = bp_decode_stream(doc, arena, lookup, &tbl_len);
        tbl = decoded;
    }

    if (tbl && tbl_len > 0) {
        for (int idx = 0; idx <= hival; idx++) {
            size_t off = (size_t)idx * (size_t)base_comps;
            if (off > tbl_len || (size_t)base_comps > tbl_len - off) break;
            double vals[BP_PAL_MAX_COMPS];
            uint8_t rgb[3] = { 0, 0, 0 };
            bp_pal_lookup_values(&base, tbl + off, vals);
            bp_pal_to_rgb(&base, vals, base_comps, rgb, 0);
            info->palette[idx * 3 + 0] = rgb[0];
            info->palette[idx * 3 + 1] = rgb[1];
            info->palette[idx * 3 + 2] = rgb[2];
        }
    }
    free(decoded);
    bp_pal_cs_destroy(&base);
}

/* Fill dmin/dmax (and is_default_decode) for the current comps/bpc/colorspace.
 * Called again after a JPXDecode image reveals its component count. */
static void bp_image_set_decode(bp_doc *doc, bp_arena *arena, const bp_val *dict, bp_image_info *info) {
    for (int c = 0; c < 4; c++) {
        info->dmin[c] = 0.0;
        info->dmax[c] = 1.0;
    }
    for (int c = 0; c < info->comps && c < 4; c++) {
        if (info->cs_type == BP_CS_INDEXED) {
            info->dmax[c] = (double)((1u << info->bpc) - 1u);
        } else if (info->cs_type == BP_CS_LAB && !info->is_icc) {
            info->dmin[0] = 0.0; info->dmax[0] = 100.0;
            info->dmin[1] = info->lab_range[0]; info->dmax[1] = info->lab_range[1];
            info->dmin[2] = info->lab_range[2]; info->dmax[2] = info->lab_range[3];
        }
    }
    info->is_default_decode = true;
    bp_val *dec_val = bp_dict_get_resolved(doc, arena, dict, "Decode");
    if (dec_val && dec_val->type == BP_VAL_ARRAY && dec_val->u.arr.len >= info->comps * 2) {
        info->is_default_decode = false;
        for (int c = 0; c < info->comps && c < 4; c++) {
            info->dmin[c] = bp_val_num(bp_resolve(doc, arena, dec_val->u.arr.items[c * 2]), info->dmin[c]);
            info->dmax[c] = bp_val_num(bp_resolve(doc, arena, dec_val->u.arr.items[c * 2 + 1]), info->dmax[c]);
        }
        /* Check if explicitly specified decode happens to be identity [0 1 ...] */
        if (info->cs_type != BP_CS_INDEXED && info->cs_type != BP_CS_LAB) {
            bool ident = true;
            for (int c = 0; c < info->comps && c < 4; c++) {
                if (fabs(info->dmin[c] - 0.0) > 1e-6 || fabs(info->dmax[c] - 1.0) > 1e-6) {
                    ident = false;
                    break;
                }
            }
            info->is_default_decode = ident;
        }
    }
}

static bool bp_parse_image_info(bp_doc *doc, bp_arena *arena, const bp_val *img_stm, bp_image_info *info) {
    memset(info, 0, sizeof(*info));
    if (!img_stm || img_stm->type != BP_VAL_STREAM || !img_stm->u.stream.dict) return false;
    const bp_val *dict = img_stm->u.stream.dict;

    info->img_w = bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Width"), 0);
    info->img_h = bp_val_int(bp_dict_get_resolved(doc, arena, dict, "Height"), 0);
    if (info->img_w <= 0 || info->img_h <= 0) return false;

    bp_val *im_val = bp_dict_get_resolved(doc, arena, dict, "ImageMask");
    info->is_mask = (im_val && im_val->type == BP_VAL_BOOL && im_val->u.b != 0);

    /* Filter inspection (needed before BitsPerComponent/ColorSpace defaults) */
    bp_val *filter_val = bp_dict_get_resolved(doc, arena, dict, "Filter");
    bp_val *dp_val = bp_dict_get_resolved(doc, arena, dict, "DecodeParms");
    if (!dp_val) dp_val = bp_dict_get_resolved(doc, arena, dict, "DP");

    bool one_filter_codec = false;
    const bp_val *last_f = NULL;
    if (!filter_val) {
        info->is_raw = true;
    } else if (filter_val->type == BP_VAL_NAME) {
        one_filter_codec = true;
        last_f = filter_val;
    } else if (filter_val->type == BP_VAL_ARRAY && filter_val->u.arr.len > 0) {
        int last = filter_val->u.arr.len - 1;
        last_f = bp_resolve(doc, arena, filter_val->u.arr.items[last]);
        one_filter_codec = (filter_val->u.arr.len == 1);
        if (dp_val && dp_val->type == BP_VAL_ARRAY && dp_val->u.arr.len > 0) {
            dp_val = bp_resolve(doc, arena, dp_val->u.arr.items[0]);
        }
    }
    if (last_f) {
        if (bp_name_eq(last_f, "DCTDecode", "DCT")) info->is_dct = true;
        else if (bp_filter_is_fax(last_f)) info->is_fax = true;
        else if (bp_filter_is_jbig2(last_f)) info->is_jbig2 = true;
        else if (bp_filter_is_jpx(last_f)) info->is_jpx = true;
        if (one_filter_codec && bp_name_eq(last_f, "FlateDecode", "Fl")) info->is_flate = true;
    }

    bool fax_or_jbig2 = info->is_fax || info->is_jbig2;
    bp_val *bpc_val = bp_dict_get_resolved(doc, arena, dict, "BitsPerComponent");
    info->bpc = (int)bp_val_int(bpc_val, (info->is_mask || fax_or_jbig2) ? 1 : 8);
    /* CCITT and JBIG2Decode produce packed 1-bit samples in image XObjects. */
    if (info->is_mask || fax_or_jbig2) info->bpc = 1;
    if (info->bpc != 1 && info->bpc != 2 && info->bpc != 4 && info->bpc != 8 && info->bpc != 16) {
        return false;
    }

    info->lab_range[0] = -100.0; info->lab_range[1] = 100.0;
    info->lab_range[2] = -100.0; info->lab_range[3] = 100.0;
    if (info->is_mask) {
        info->cs_type = BP_CS_GRAY;
        info->comps = 1;
    } else {
        bp_val *cs = bp_dict_get_resolved(doc, arena, dict, "ColorSpace");
        info->cs_missing = (!cs || cs->type == BP_VAL_NULL);
        if (cs && cs->type == BP_VAL_ARRAY && cs->u.arr.len > 0) {
            bp_val *head = bp_resolve(doc, arena, cs->u.arr.items[0]);
            if (bp_name_eq(head, "Indexed", "I")) {
                bp_parse_indexed_cs(doc, arena, cs, info);
            } else if (bp_name_eq(head, "Separation", NULL) || bp_name_eq(head, "DeviceN", NULL)) {
                bp_pal_cs tcs;
                if (bp_pal_cs_parse(doc, arena, cs, &tcs, 0) && tcs.comps > 0 && tcs.comps <= BP_PAL_MAX_COMPS) {
                    info->is_tint_cs = true;
                    info->comps = tcs.comps;
                    info->cs_type = BP_CS_RGB;
                    bp_pal_cs_destroy(&tcs);
                } else {
                    bp_pal_cs_destroy(&tcs);
                    bp_parse_base_cs(doc, arena, cs, &info->cs_type, &info->comps);
                }
            } else {
                bp_parse_base_cs(doc, arena, cs, &info->cs_type, &info->comps);
                if (bp_name_eq(head, "Lab", NULL) && cs->u.arr.len >= 2) {
                    bp_val *ld = bp_resolve(doc, arena, cs->u.arr.items[1]);
                    if (ld && ld->type == BP_VAL_DICT) {
                        bp_val *rv = bp_dict_get_resolved(doc, arena, ld, "Range");
                        if (rv && rv->type == BP_VAL_ARRAY && rv->u.arr.len >= 4) {
                            for (int i = 0; i < 4; i++) {
                                info->lab_range[i] = bp_val_num(bp_resolve(doc, arena, rv->u.arr.items[i]), info->lab_range[i]);
                            }
                        }
                    }
                } else if (bp_name_eq(head, "CalRGB", NULL) && cs->u.arr.len >= 2) {
                    bp_val *cd = bp_resolve(doc, arena, cs->u.arr.items[1]);
                    if (cd && cd->type == BP_VAL_DICT) {
                        info->cal_gamma[0] = info->cal_gamma[1] = info->cal_gamma[2] = 1.0;
                        info->cal_mat[0] = 1.0; info->cal_mat[1] = 0.0; info->cal_mat[2] = 0.0;
                        info->cal_mat[3] = 0.0; info->cal_mat[4] = 1.0; info->cal_mat[5] = 0.0;
                        info->cal_mat[6] = 0.0; info->cal_mat[7] = 0.0; info->cal_mat[8] = 1.0;
                        info->cal_wp[0] = 0.9505; info->cal_wp[1] = 1.0; info->cal_wp[2] = 1.0890;
                        bp_val *gv = bp_dict_get_resolved(doc, arena, cd, "Gamma");
                        if (gv && gv->type == BP_VAL_ARRAY && gv->u.arr.len >= 3) {
                            for (int i = 0; i < 3; i++) {
                                double v = bp_val_num(bp_resolve(doc, arena, gv->u.arr.items[i]), 1.0);
                                if (v > 0.0 && isfinite(v)) info->cal_gamma[i] = v;
                            }
                        }
                        bp_val *mv = bp_dict_get_resolved(doc, arena, cd, "Matrix");
                        if (mv && mv->type == BP_VAL_ARRAY && mv->u.arr.len >= 9) {
                            for (int i = 0; i < 9; i++) {
                                double v = bp_val_num(bp_resolve(doc, arena, mv->u.arr.items[i]), info->cal_mat[i]);
                                if (isfinite(v)) info->cal_mat[i] = v;
                            }
                        }
                        bp_val *wv = bp_dict_get_resolved(doc, arena, cd, "WhitePoint");
                        if (wv && wv->type == BP_VAL_ARRAY && wv->u.arr.len >= 3) {
                            for (int i = 0; i < 3; i++) {
                                double v = bp_val_num(bp_resolve(doc, arena, wv->u.arr.items[i]), info->cal_wp[i]);
                                if (v > 1e-6 && isfinite(v)) info->cal_wp[i] = v;
                            }
                        }
                        info->cs_type = BP_CS_CALRGB;
                        info->comps = 3;
                    }
                } else if (bp_name_eq(head, "ICCBased", NULL) && cs->u.arr.len >= 2) {
                    bp_val *icc_v = bp_resolve(doc, arena, cs->u.arr.items[1]);
                    if (icc_v && icc_v->type == BP_VAL_STREAM) {
                        info->is_icc = true;
                        /* /Alternate selects the fallback colour space when the
                         * embedded profile cannot be used; its component count
                         * must match the ICC /N component count. */
                        bp_val *alt = bp_dict_get_resolved(doc, arena, icc_v->u.stream.dict,
                                                           "Alternate");
                        if (alt) {
                            bp_cs_type alt_type = info->cs_type;
                            int alt_comps = info->comps;
                            bp_parse_base_cs(doc, arena, alt, &alt_type, &alt_comps);
                            if (alt_comps == info->comps) info->cs_type = alt_type;
                        }
                    }
                }
            }
        } else {
            bp_parse_base_cs(doc, arena, cs, &info->cs_type, &info->comps);
        }
        if (info->cs_missing && fax_or_jbig2) {
            info->cs_type = BP_CS_GRAY;
            info->comps = 1;
        }
    }

    /* Decode array */
    bp_image_set_decode(doc, arena, dict, info);

    info->predictor = 1;
    info->pred_colors = info->comps;
    info->pred_bpc = info->bpc;
    info->pred_cols = info->img_w;
    if (dp_val && dp_val->type == BP_VAL_DICT) {
        info->predictor = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "Predictor"), 1);
        info->pred_colors = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "Colors"), info->comps);
        info->pred_bpc = (int)bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "BitsPerComponent"), info->bpc);
        info->pred_cols = bp_val_int(bp_dict_get_resolved(doc, arena, dp_val, "Columns"), info->img_w);
    }

    return true;
}

/* ==================== Optional ICCBased Image Colour (bp_icc.h) ==================== */

/* Return the embedded ICC profile stream for an ICCBased image ColorSpace, or
 * NULL when the image is not ICCBased or the profile reference is missing. */
static const bp_val *bp_image_icc_stream(bp_doc *doc, bp_arena *arena,
                                         const bp_val *img_stm) {
    if (!img_stm || img_stm->type != BP_VAL_STREAM || !img_stm->u.stream.dict) return NULL;
    bp_val *cs = bp_dict_get_resolved(doc, arena, img_stm->u.stream.dict, "ColorSpace");
    if (!cs || cs->type != BP_VAL_ARRAY || cs->u.arr.len < 2) return NULL;
    bp_val *head = bp_resolve(doc, arena, cs->u.arr.items[0]);
    if (!bp_name_eq(head, "ICCBased", NULL)) return NULL;
    bp_val *icc = bp_resolve(doc, arena, cs->u.arr.items[1]);
    if (!icc || icc->type != BP_VAL_STREAM) return NULL;
    return icc;
}

/* Open a Gray/RGB/CMYK to sRGB transform for an ICCBased image when the
 * LCMS2-backed module is available. Any profile or transform failure returns
 * NULL so the caller keeps its /Alternate or Device* conversion. */
static bp_icc_transform *bp_open_image_icc(bp_doc *doc, bp_arena *arena,
                                           const bp_val *img_stm, int components) {
    if (!bp_icc_available()) return NULL;
    if (components != 1 && components != 3 && components != 4) return NULL;
    const bp_val *icc = bp_image_icc_stream(doc, arena, img_stm);
    if (!icc) return NULL;
    size_t plen = 0;
    uint8_t *pbytes = bp_decode_stream(doc, arena, icc, &plen);
    if (!pbytes) return NULL;
    bp_icc_transform *xform = NULL;
    int rc = bp_icc_open(pbytes, plen, components, &xform);
    free(pbytes);
    if (rc != BP_ICC_OK) {
        if (xform) bp_icc_close(xform);
        return NULL;
    }
    return xform;
}

/* Map one raw sample value to an 8-bit device component value after the PDF
 * /Decode mapping (bp_icc_apply itself performs no decoding). */
static inline uint8_t bp_icc_decode_to_u8(const bp_image_info *info, int c, double s) {
    double max_sample = (double)((1u << info->bpc) - 1u);
    double v = info->dmin[c] + (s / max_sample) * (info->dmax[c] - info->dmin[c]);
    if (!(v > 0.0)) v = 0.0;
    if (v > 1.0) v = 1.0;
    return (uint8_t)(v * 255.0 + 0.5);
}

/* Build per-component raw-byte -> decoded device-value tables for 8 bpc ICC
 * images. identity is true when the default identity mapping applies. */
static void bp_icc_build_decode_lut(const bp_image_info *info, uint8_t lut[4][256],
                                    bool *identity) {
    bool ident = true;
    for (int c = 0; c < 4; c++) {
        for (int s = 0; s < 256; s++) {
            uint8_t q = bp_icc_decode_to_u8(info, c, (double)s);
            lut[c][s] = q;
            if (c < info->comps && q != (uint8_t)s) ident = false;
        }
    }
    *identity = ident;
}

/* Expand raw (possibly packed or truncated) image samples into interleaved
 * 8-bit device values for bp_icc_apply(), applying the image /Decode mapping.
 * out must hold pixels * info->comps bytes. */
static void bp_icc_expand_raw(const uint8_t *raw, size_t raw_len, size_t row_bytes,
                              const bp_image_info *info, size_t pixels, uint8_t *out) {
    int comps = info->comps;
    size_t w = (size_t)info->img_w;
    size_t total_rows = (pixels + w - 1u) / w;
    int bpc = info->bpc;
    uint8_t lut[4][256];
    bool ident = true;
    if (bpc == 8) bp_icc_build_decode_lut(info, lut, &ident);

    size_t out_i = 0;
    size_t out_total = pixels * (size_t)comps;
    for (size_t y = 0; y < total_rows && out_i < out_total; y++) {
        size_t row_off = y * row_bytes;
        const uint8_t *row = (row_off < raw_len) ? raw + row_off : NULL;
        size_t avail = row ? (raw_len - row_off) : 0;
        size_t idx = 0;
        for (size_t x = 0; x < w && out_i < out_total; x++) {
            for (int c = 0; c < comps && out_i < out_total; c++, idx++) {
                uint8_t q;
                if (bpc == 8) {
                    uint8_t s = (row && idx < avail) ? row[idx] : 0u;
                    q = ident ? s : lut[c][s];
                } else if (bpc == 16) {
                    size_t p = (x * (size_t)comps + (size_t)c) * 2u;
                    double s = 0.0;
                    if (row && p + 1u < avail) {
                        s = (double)(((uint16_t)row[p] << 8) | row[p + 1u]);
                    }
                    q = bp_icc_decode_to_u8(info, c, s);
                } else {
                    int ppb = 8 / bpc;
                    uint8_t bmask = (uint8_t)((1u << bpc) - 1u);
                    size_t si = x * (size_t)comps + (size_t)c;
                    size_t bi = si / (size_t)ppb;
                    double s = 0.0;
                    if (row && bi < avail) {
                        int shift = (ppb - 1 - (int)(si % (size_t)ppb)) * bpc;
                        s = (double)((row[bi] >> shift) & bmask);
                    }
                    q = bp_icc_decode_to_u8(info, c, s);
                }
                out[out_i++] = q;
            }
        }
    }
}

/* ==================== Giant-Image Multi-Thread Streaming Fast Path ==================== */

#define BP_MAX_RING_SLOTS 6
#define BP_READ_SLOTS     4
#define BP_READ_BUF_SZ    (1024u * 1024u)

typedef struct bp_chunk_slot {
    uint8_t *data;
    int64_t row_count;
} bp_chunk_slot;

typedef struct bp_row_ring {
    bp_chunk_slot slots[BP_MAX_RING_SLOTS];
    int num_slots;
    int64_t chunk_rows;
    size_t row_bytes;
    int64_t total_rows;
    int64_t head;
    int64_t tail;
    bool producer_done;
    bool abort_flag;
    int error;
    pthread_mutex_t mu;
    pthread_cond_t can_push;
    pthread_cond_t can_pop;
} bp_row_ring;

typedef struct bp_file_reader {
    int fd;
    size_t file_off;
    size_t total_len;
    uint8_t *bufs[BP_READ_SLOTS];
    size_t lens[BP_READ_SLOTS];
    int64_t head;
    int64_t tail;
    bool done;
    bool abort_flag;
    int error;
    pthread_mutex_t mu;
    pthread_cond_t can_push;
    pthread_cond_t can_pop;
} bp_file_reader;

typedef struct bp_producer_args {
    bp_row_ring *ring;
    const uint8_t *src;
    int fd;
    size_t file_off;
    size_t src_len;
    bool use_pread;
    bool is_flate;
    int predictor;
    int comps;
} bp_producer_args;

static void *bp_reader_thread(void *arg) {
    bp_file_reader *r = (bp_file_reader *)arg;
    size_t rem = r->total_len;
    size_t cur_off = r->file_off;

    while (rem > 0) {
        pthread_mutex_lock(&r->mu);
        while ((r->head - r->tail) >= BP_READ_SLOTS && !r->abort_flag) {
            pthread_cond_wait(&r->can_push, &r->mu);
        }
        if (r->abort_flag) {
            pthread_mutex_unlock(&r->mu);
            return NULL;
        }
        int idx = (int)(r->head % BP_READ_SLOTS);
        pthread_mutex_unlock(&r->mu);

        size_t want = rem > BP_READ_BUF_SZ ? BP_READ_BUF_SZ : rem;
        ssize_t got = bp_pread_exact(r->fd, r->bufs[idx], want, cur_off);
        if (got <= 0) {
            pthread_mutex_lock(&r->mu);
            r->error = (got < 0) ? -1 : 0;
            r->done = true;
            pthread_cond_broadcast(&r->can_pop);
            pthread_mutex_unlock(&r->mu);
            return NULL;
        }
#ifdef POSIX_FADV_DONTNEED
        if (r->total_len > 32u * 1024u * 1024u) {
            (void)posix_fadvise(r->fd, (off_t)cur_off, (off_t)got, POSIX_FADV_DONTNEED);
        }
#endif
        cur_off += (size_t)got;
        rem -= (size_t)got;

        pthread_mutex_lock(&r->mu);
        r->lens[idx] = (size_t)got;
        r->head++;
        if ((r->head - r->tail) == 1) {
            pthread_cond_signal(&r->can_pop);
        }
        pthread_mutex_unlock(&r->mu);
    }

    pthread_mutex_lock(&r->mu);
    r->done = true;
    pthread_cond_broadcast(&r->can_pop);
    pthread_mutex_unlock(&r->mu);
    return NULL;
}

typedef struct bp_producer_input {
    bool use_reader;
    bool use_pread;
    int fd;
    size_t file_off;
    const uint8_t *mem_src;
    size_t total_len;
    size_t pos;
    bp_file_reader reader;
    pthread_t reader_tid;
    bool reader_started;
    bool reader_inited;
    bool has_held_slot;
    uint8_t *sync_buf;
    size_t sync_cap;
    bool eof;
    int err;
} bp_producer_input;

static void bp_pin_stop_reader(bp_producer_input *pin) {
    if (!pin->reader_started) return;
    pthread_mutex_lock(&pin->reader.mu);
    pin->reader.abort_flag = true;
    pthread_cond_broadcast(&pin->reader.can_push);
    pthread_cond_broadcast(&pin->reader.can_pop);
    pthread_mutex_unlock(&pin->reader.mu);
    pthread_join(pin->reader_tid, NULL);
    pin->reader_started = false;
    pin->has_held_slot = false;
}

static int bp_pin_init(bp_producer_input *pin, const bp_producer_args *p) {
    memset(pin, 0, sizeof(*pin));
    pin->fd = p->fd;
    pin->file_off = p->file_off;
    pin->mem_src = p->src;
    pin->total_len = p->src_len;
    pin->use_pread = p->use_pread;

    if (!p->use_pread || !p->is_flate) return 0;

    if (p->src_len > 16u * 1024u * 1024u) {
        pin->reader.fd = p->fd;
        pin->reader.file_off = p->file_off;
        pin->reader.total_len = p->src_len;
        pthread_mutex_init(&pin->reader.mu, NULL);
        pthread_cond_init(&pin->reader.can_push, NULL);
        pthread_cond_init(&pin->reader.can_pop, NULL);
        pin->reader_inited = true;

        bool alloc_ok = true;
        for (int i = 0; i < BP_READ_SLOTS; i++) {
            pin->reader.bufs[i] = (uint8_t *)malloc(BP_READ_BUF_SZ);
            if (!pin->reader.bufs[i]) { alloc_ok = false; break; }
        }
        if (alloc_ok && pthread_create(&pin->reader_tid, NULL, bp_reader_thread, &pin->reader) == 0) {
            pin->use_reader = true;
            pin->reader_started = true;
            return 0;
        }
        /* Fallback to synchronous pread if thread/buffer creation fails */
        for (int i = 0; i < BP_READ_SLOTS; i++) {
            free(pin->reader.bufs[i]);
            pin->reader.bufs[i] = NULL;
        }
        pthread_mutex_destroy(&pin->reader.mu);
        pthread_cond_destroy(&pin->reader.can_push);
        pthread_cond_destroy(&pin->reader.can_pop);
        pin->reader_inited = false;
    }

    pin->sync_cap = p->src_len < BP_READ_BUF_SZ ? (p->src_len ? p->src_len : 1u) : BP_READ_BUF_SZ;
    pin->sync_buf = (uint8_t *)malloc(pin->sync_cap);
    return pin->sync_buf ? 0 : -1;
}

static void bp_pin_destroy(bp_producer_input *pin) {
    bp_pin_stop_reader(pin);
    if (pin->reader_inited) {
        for (int i = 0; i < BP_READ_SLOTS; i++) {
            free(pin->reader.bufs[i]);
        }
        pthread_mutex_destroy(&pin->reader.mu);
        pthread_cond_destroy(&pin->reader.can_push);
        pthread_cond_destroy(&pin->reader.can_pop);
        pin->reader_inited = false;
    }
    free(pin->sync_buf);
    pin->sync_buf = NULL;
}

static void bp_pin_reset(bp_producer_input *pin) {
    pin->pos = 0;
    pin->eof = false;
    pin->err = 0;
    if (pin->use_reader) {
        bp_pin_stop_reader(pin);
        pin->reader.head = 0;
        pin->reader.tail = 0;
        pin->reader.done = false;
        pin->reader.abort_flag = false;
        pin->reader.error = 0;
        if (pthread_create(&pin->reader_tid, NULL, bp_reader_thread, &pin->reader) == 0) {
            pin->reader_started = true;
        } else {
            pin->use_reader = false;
            if (!pin->sync_buf) {
                pin->sync_cap = pin->total_len < BP_READ_BUF_SZ ? (pin->total_len ? pin->total_len : 1u) : BP_READ_BUF_SZ;
                pin->sync_buf = (uint8_t *)malloc(pin->sync_cap);
            }
        }
    }
}

static void bp_pin_fill(bp_producer_input *pin, bp_zstream *zs) {
    if (pin->use_reader) {
        bp_file_reader *r = &pin->reader;
        if (pin->has_held_slot) {
            pthread_mutex_lock(&r->mu);
            bool was_full = (r->head - r->tail) >= BP_READ_SLOTS;
            r->tail++;
            if (was_full) pthread_cond_signal(&r->can_push);
            pthread_mutex_unlock(&r->mu);
            pin->has_held_slot = false;
        }

        pthread_mutex_lock(&r->mu);
        while (r->tail == r->head && !r->done && !r->abort_flag) {
            pthread_cond_wait(&r->can_pop, &r->mu);
        }
        if (r->tail == r->head) {
            if (r->error) pin->err = -1;
            pin->eof = true;
            pthread_mutex_unlock(&r->mu);
            return;
        }
        int idx = (int)(r->tail % BP_READ_SLOTS);
        zs->next_in = (Bytef *)r->bufs[idx];
        zs->avail_in = (uInt)r->lens[idx];
        pin->has_held_slot = true;
        pthread_mutex_unlock(&r->mu);
        return;
    }

    if (pin->pos >= pin->total_len) {
        pin->eof = true;
        return;
    }

    if (pin->use_pread) {
        size_t rem = pin->total_len - pin->pos;
        size_t want = rem > pin->sync_cap ? pin->sync_cap : rem;
        ssize_t got = bp_pread_exact(pin->fd, pin->sync_buf, want, pin->file_off + pin->pos);
        if (got < 0) {
            pin->err = -1;
            pin->eof = true;
            return;
        }
        if (got == 0) {
            pin->eof = true;
            return;
        }
        pin->pos += (size_t)got;
        zs->next_in = (Bytef *)pin->sync_buf;
        zs->avail_in = (uInt)got;
        return;
    }

    size_t rem = pin->total_len - pin->pos;
    uint32_t chunk = rem > 0x40000000u ? 0x40000000u : (uint32_t)rem;
    zs->next_in = (Bytef *)(uintptr_t)(pin->mem_src + pin->pos);
    zs->avail_in = chunk;
    pin->pos += chunk;
}

static bp_chunk_slot *bp_ring_acquire_slot(bp_row_ring *ring) {
    pthread_mutex_lock(&ring->mu);
    while ((ring->head - ring->tail) >= ring->num_slots && !ring->abort_flag) {
        pthread_cond_wait(&ring->can_push, &ring->mu);
    }
    if (ring->abort_flag) {
        pthread_mutex_unlock(&ring->mu);
        return NULL;
    }
    bp_chunk_slot *slot = &ring->slots[ring->head % ring->num_slots];
    pthread_mutex_unlock(&ring->mu);
    return slot;
}

static void bp_ring_commit_slot(bp_row_ring *ring) {
    pthread_mutex_lock(&ring->mu);
    ring->head++;
    if ((ring->head - ring->tail) == 1) {
        pthread_cond_signal(&ring->can_pop);
    }
    pthread_mutex_unlock(&ring->mu);
}

static void bp_ring_finish_producer(bp_row_ring *ring, int error) {
    pthread_mutex_lock(&ring->mu);
    ring->error = error;
    ring->producer_done = true;
    pthread_cond_broadcast(&ring->can_pop);
    pthread_mutex_unlock(&ring->mu);
}

static void *bp_stream_producer_thread(void *arg) {
    bp_producer_args *p = (bp_producer_args *)arg;
    bp_row_ring *ring = p->ring;
    size_t row_bytes = ring->row_bytes;

    if (!p->is_flate) {
        /* Raw uncompressed stream read in chunks directly into ring slots */
        size_t pos = 0;
        int64_t rows_done = 0;
        while (rows_done < ring->total_rows) {
            int64_t rem_rows = ring->total_rows - rows_done;
            int64_t batch = rem_rows < ring->chunk_rows ? rem_rows : ring->chunk_rows;
            size_t need = (size_t)batch * row_bytes;
            if (pos + need > p->src_len) {
                bp_ring_finish_producer(ring, -1);
                return NULL;
            }
            bp_chunk_slot *slot = bp_ring_acquire_slot(ring);
            if (!slot) {
                bp_ring_finish_producer(ring, -1);
                return NULL;
            }
            if (p->use_pread) {
                if (bp_pread_exact(p->fd, slot->data, need, p->file_off + pos) != (ssize_t)need) {
                    bp_ring_finish_producer(ring, -1);
                    return NULL;
                }
            } else {
                memcpy(slot->data, p->src + pos, need);
            }
            slot->row_count = batch;
            bp_ring_commit_slot(ring);
            pos += need;
            rows_done += batch;
        }
        bp_ring_finish_producer(ring, 0);
        return NULL;
    }

    /* FlateDecode streaming inflation */
    bp_producer_input pin;
    if (bp_pin_init(&pin, p) != 0) {
        bp_pin_destroy(&pin);
        bp_ring_finish_producer(ring, -1);
        return NULL;
    }

    bool use_png_pred = (p->predictor >= 10);
    size_t raw_stride = use_png_pred ? (row_bytes + 1u) : row_bytes;
    size_t stage_cap = 0;
    uint8_t *stage_buf = NULL;
    uint8_t *prev_row = NULL;
    if (use_png_pred) {
        stage_cap = raw_stride * (size_t)ring->chunk_rows;
        if (stage_cap < 2u * 1024u * 1024u) {
            size_t mult = (2u * 1024u * 1024u + raw_stride - 1u) / raw_stride;
            stage_cap = raw_stride * mult;
        }
        if (stage_cap < raw_stride) stage_cap = raw_stride;
        stage_buf = (uint8_t *)malloc(stage_cap);
        prev_row = (uint8_t *)malloc(row_bytes);
        if (!stage_buf || !prev_row) {
            free(stage_buf);
            free(prev_row);
            bp_pin_destroy(&pin);
            bp_ring_finish_producer(ring, -1);
            return NULL;
        }
    }

    int window_bits = 0;
    int err = 0;

retry_raw:
    {
        bp_zstream zs;
        memset(&zs, 0, sizeof(zs));
        int rc = (window_bits == 0) ? bp_inflateInit(&zs) : bp_inflateInit2(&zs, window_bits);
        if (rc != Z_OK) {
            free(stage_buf);
            free(prev_row);
            bp_pin_destroy(&pin);
            bp_ring_finish_producer(ring, -1);
            return NULL;
        }

        int64_t rows_done = 0;
        size_t stage_len = 0;
        bool has_prev = false;
        bp_chunk_slot *slot = NULL;
        size_t slot_fill = 0;
        size_t slot_cap_bytes = 0;
        bool need_retry = false;
        err = 0;

        while (rows_done < ring->total_rows) {
            if (zs.avail_in == 0 && !pin.eof) {
                bp_pin_fill(&pin, &zs);
                if (pin.err != 0) { err = -1; break; }
            }

            if (use_png_pred) {
                size_t avail_out = stage_cap - stage_len;
                uint32_t out_chunk = avail_out > 0x40000000u ? 0x40000000u : (uint32_t)avail_out;
                zs.next_out = (Bytef *)(stage_buf + stage_len);
                zs.avail_out = out_chunk;

                int ret = bp_inflate(&zs, Z_NO_FLUSH);
                size_t got = (size_t)(out_chunk - zs.avail_out);
                stage_len += got;

                int64_t avail_rows = (int64_t)(stage_len / raw_stride);
                int64_t rem_total = ring->total_rows - rows_done;
                if (avail_rows > rem_total) avail_rows = rem_total;

                size_t pos = 0;
                while (avail_rows > 0) {
                    bp_chunk_slot *pslot = bp_ring_acquire_slot(ring);
                    if (!pslot) { err = -1; break; }
                    int64_t batch = avail_rows < ring->chunk_rows ? avail_rows : ring->chunk_rows;
                    for (int64_t i = 0; i < batch; i++) {
                        const uint8_t *prev = (i > 0)
                            ? (pslot->data + (size_t)(i - 1) * row_bytes)
                            : (has_prev ? prev_row : NULL);
                        bp_unfilter_png_row(stage_buf[pos], stage_buf + pos + 1,
                                            prev, pslot->data + (size_t)i * row_bytes,
                                            row_bytes, (size_t)p->comps);
                        pos += raw_stride;
                    }
                    memcpy(prev_row, pslot->data + (size_t)(batch - 1) * row_bytes, row_bytes);
                    has_prev = true;
                    pslot->row_count = batch;
                    bp_ring_commit_slot(ring);
                    rows_done += batch;
                    avail_rows -= batch;
                }
                if (err != 0) break;
                if (pos > 0) {
                    size_t rem = stage_len - pos;
                    if (rem > 0) memmove(stage_buf, stage_buf + pos, rem);
                    stage_len = rem;
                }

                if (ret == Z_STREAM_END) break;
                if (ret == Z_DATA_ERROR && window_bits == 0 && rows_done == 0 && stage_len == 0) {
                    need_retry = true;
                    break;
                }
                if (ret != Z_OK && ret != Z_BUF_ERROR) {
                    err = -1;
                    break;
                }
                if (ret == Z_BUF_ERROR && zs.avail_in == 0 && pin.eof && got == 0) {
                    err = (rows_done > 0) ? 0 : -1;
                    break;
                }
            } else {
                if (!slot) {
                    slot = bp_ring_acquire_slot(ring);
                    if (!slot) { err = -1; break; }
                    int64_t rem_rows = ring->total_rows - rows_done;
                    int64_t want_rows = rem_rows < ring->chunk_rows ? rem_rows : ring->chunk_rows;
                    slot_cap_bytes = (size_t)want_rows * row_bytes;
                    slot_fill = 0;
                }
                size_t need = slot_cap_bytes - slot_fill;
                uint32_t out_chunk = need > 0x40000000u ? 0x40000000u : (uint32_t)need;
                zs.next_out = (Bytef *)(slot->data + slot_fill);
                zs.avail_out = out_chunk;

                int ret = bp_inflate(&zs, Z_NO_FLUSH);
                size_t got = (size_t)(out_chunk - zs.avail_out);
                slot_fill += got;

                if (slot_fill == slot_cap_bytes) {
                    int64_t n_rows = (int64_t)(slot_fill / row_bytes);
                    if (p->predictor == 2) {
                        size_t cols = row_bytes / (size_t)p->comps;
                        for (int64_t i = 0; i < n_rows; i++) {
                            bp_apply_tiff_row(slot->data + (size_t)i * row_bytes,
                                              row_bytes, cols, p->comps, 8);
                        }
                    }
                    slot->row_count = n_rows;
                    bp_ring_commit_slot(ring);
                    slot = NULL;
                    rows_done += n_rows;
                    slot_fill = 0;
                }

                if (ret == Z_STREAM_END) {
                    if (slot && slot_fill >= row_bytes) {
                        int64_t n_rows = (int64_t)(slot_fill / row_bytes);
                        if (p->predictor == 2) {
                            size_t cols = row_bytes / (size_t)p->comps;
                            for (int64_t i = 0; i < n_rows; i++) {
                                bp_apply_tiff_row(slot->data + (size_t)i * row_bytes,
                                                  row_bytes, cols, p->comps, 8);
                            }
                        }
                        slot->row_count = n_rows;
                        bp_ring_commit_slot(ring);
                        slot = NULL;
                        rows_done += n_rows;
                    }
                    break;
                }
                if (ret == Z_DATA_ERROR && window_bits == 0 && rows_done == 0 && slot_fill == 0) {
                    need_retry = true;
                    break;
                }
                if (ret != Z_OK && ret != Z_BUF_ERROR) {
                    err = -1;
                    break;
                }
                if (ret == Z_BUF_ERROR && zs.avail_in == 0 && pin.eof && got == 0) {
                    if (slot && slot_fill >= row_bytes) {
                        int64_t n_rows = (int64_t)(slot_fill / row_bytes);
                        if (p->predictor == 2) {
                            size_t cols = row_bytes / (size_t)p->comps;
                            for (int64_t i = 0; i < n_rows; i++) {
                                bp_apply_tiff_row(slot->data + (size_t)i * row_bytes,
                                                  row_bytes, cols, p->comps, 8);
                            }
                        }
                        slot->row_count = n_rows;
                        bp_ring_commit_slot(ring);
                        slot = NULL;
                        rows_done += n_rows;
                    }
                    err = (rows_done > 0) ? 0 : -1;
                    break;
                }
            }
        }

        bp_inflateEnd(&zs);

        if (need_retry) {
            window_bits = -15;
            bp_pin_reset(&pin);
            goto retry_raw;
        }
    }

    bp_pin_destroy(&pin);
    free(stage_buf);
    free(prev_row);
    bp_ring_finish_producer(ring, err);
    return NULL;
}

static void bp_compute_axis_spans(int64_t img_len, double scale, double trans,
                                  int dst0, int dst_len, int *span_s, int *span_e) {
    /* px(col) = scale * ((col + 0.5) / img_len) + trans */
    double inv_scale = 1.0 / scale;
    int *bounds = (int *)malloc((size_t)(dst_len + 1) * sizeof(int));
    if (!bounds) {
        for (int i = 0; i < dst_len; i++) { span_s[i] = 0; span_e[i] = 0; }
        return;
    }

    if (scale > 0.0) {
        for (int b = 0; b <= dst_len; b++) {
            double target = (double)(dst0 + b);
            double est = ceil((target - trans) * inv_scale * (double)img_len - 0.5);
            int64_t c = (int64_t)est;
            if (c < 0) c = 0;
            if (c > img_len) c = img_len;
            while (c > 0 && floor(scale * (((double)(c - 1) + 0.5) / (double)img_len) + trans) >= target) c--;
            while (c < img_len && floor(scale * (((double)c + 0.5) / (double)img_len) + trans) < target) c++;
            bounds[b] = (int)c;
        }
        for (int i = 0; i < dst_len; i++) {
            span_s[i] = bounds[i];
            span_e[i] = bounds[i + 1];
        }
    } else {
        for (int b = 0; b <= dst_len; b++) {
            double target = (double)(dst0 + b);
            double est = ceil((target - trans) * inv_scale * (double)img_len - 0.5);
            int64_t c = (int64_t)est;
            if (c < 0) c = 0;
            if (c > img_len) c = img_len;
            while (c > 0 && floor(scale * (((double)(c - 1) + 0.5) / (double)img_len) + trans) < target) c--;
            while (c < img_len && floor(scale * (((double)c + 0.5) / (double)img_len) + trans) >= target) c++;
            bounds[b] = (int)c;
        }
        for (int i = 0; i < dst_len; i++) {
            span_s[i] = bounds[i + 1];
            span_e[i] = bounds[i];
        }
    }

    /* Handle upscaling along this axis so no in-bounds pixel is left empty */
    if (fabs(scale) > (double)img_len) {
        for (int i = 0; i < dst_len; i++) {
            if (span_s[i] >= span_e[i]) {
                double center = (double)(dst0 + i) + 0.5;
                int64_t c = (int64_t)floor((center - trans) * inv_scale * (double)img_len);
                if (c >= 0 && c < img_len) {
                    span_s[i] = (int)c;
                    span_e[i] = (int)c + 1;
                }
            }
        }
    }
    free(bounds);
}

#if defined(__AVX2__)
#include <immintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

static inline void bp_accum_span_rgb(const uint8_t * restrict row_ptr, int sx0, int sx1,
                                       uint64_t * restrict dst_acc, bp_cs_type cs,
                                       const uint8_t * restrict palette) {
    int n = sx1 - sx0;
    uint64_t sr64 = 0, sg64 = 0, sb64 = 0;

    if (cs == BP_CS_RGB) {
        const uint8_t * restrict p = row_ptr + (size_t)sx0 * 3u;
        int sx = 0;
#if defined(__AVX2__)
        if (n >= 16) {
            const __m256i z256 = _mm256_setzero_si256();
            __m256i ar = z256, ag = z256, ab = z256;
            if (n >= 32) {
                const __m256i mr0 = _mm256_setr_epi8(
                    0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                    2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                const __m256i mr1 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13, -1, -1, -1, -1, -1,
                    -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1);
                const __m256i mr2 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 5, 8, 11, 14,
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13);
                const __m256i mg0 = _mm256_setr_epi8(
                    1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                    0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                const __m256i mg1 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, 2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1,
                    -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13, -1, -1, -1, -1, -1);
                const __m256i mg2 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15,
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 5, 8, 11, 14);
                const __m256i mb0 = _mm256_setr_epi8(
                    2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                    1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                const __m256i mb1 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1,
                    -1, -1, -1, -1, -1, 2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1);
                const __m256i mb2 = _mm256_setr_epi8(
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13,
                    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15);
                for (; sx + 32 <= n; sx += 32, p += 96) {
                    __m256i v0 = _mm256_loadu_si256((const __m256i *)(p + 0));
                    __m256i v1 = _mm256_loadu_si256((const __m256i *)(p + 32));
                    __m256i v2 = _mm256_loadu_si256((const __m256i *)(p + 64));
                    __m256i rr = _mm256_or_si256(
                        _mm256_or_si256(_mm256_shuffle_epi8(v0, mr0), _mm256_shuffle_epi8(v1, mr1)),
                        _mm256_shuffle_epi8(v2, mr2));
                    __m256i gg = _mm256_or_si256(
                        _mm256_or_si256(_mm256_shuffle_epi8(v0, mg0), _mm256_shuffle_epi8(v1, mg1)),
                        _mm256_shuffle_epi8(v2, mg2));
                    __m256i bb = _mm256_or_si256(
                        _mm256_or_si256(_mm256_shuffle_epi8(v0, mb0), _mm256_shuffle_epi8(v1, mb1)),
                        _mm256_shuffle_epi8(v2, mb2));
                    ar = _mm256_add_epi64(ar, _mm256_sad_epu8(rr, z256));
                    ag = _mm256_add_epi64(ag, _mm256_sad_epu8(gg, z256));
                    ab = _mm256_add_epi64(ab, _mm256_sad_epu8(bb, z256));
                }
            }
            __m128i acc_r = _mm_add_epi64(_mm256_castsi256_si128(ar), _mm256_extracti128_si256(ar, 1));
            __m128i acc_g = _mm_add_epi64(_mm256_castsi256_si128(ag), _mm256_extracti128_si256(ag, 1));
            __m128i acc_b = _mm_add_epi64(_mm256_castsi256_si128(ab), _mm256_extracti128_si256(ab, 1));
            const __m128i zero = _mm_setzero_si128();
            const __m128i m0 = _mm_setr_epi8(0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
            const __m128i m1 = _mm_setr_epi8(1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
            const __m128i m2 = _mm_setr_epi8(2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
            for (; sx + 16 <= n; sx += 16, p += 48) {
                __m128i c0 = _mm_loadu_si128((const __m128i *)(p + 0));
                __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
                __m128i c2 = _mm_loadu_si128((const __m128i *)(p + 32));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c0, m0), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c0, m1), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c0, m2), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c1, m0), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c1, m1), zero));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c1, m2), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c2, m0), zero));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c2, m1), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c2, m2), zero));
            }
            if (sx + 8 <= n) {
                __m128i c0 = _mm_loadu_si128((const __m128i *)(p + 0));
                __m128i c1 = _mm_loadl_epi64((const __m128i *)(p + 16));
                const __m128i h1 = _mm_setr_epi8(2, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                const __m128i h2 = _mm_setr_epi8(0, 3, 6, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                const __m128i h3 = _mm_setr_epi8(1, 4, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c0, m0), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c0, m1), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c0, m2), zero));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c1, h1), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c1, h2), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c1, h3), zero));
                sx += 8;
                p += 24;
            }
            sr64 = (uint64_t)_mm_cvtsi128_si64(acc_r) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_r, acc_r));
            sg64 = (uint64_t)_mm_cvtsi128_si64(acc_g) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_g, acc_g));
            sb64 = (uint64_t)_mm_cvtsi128_si64(acc_b) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_b, acc_b));
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 8) {
            uint64x2_t acc_r = vdupq_n_u64(0);
            uint64x2_t acc_g = vdupq_n_u64(0);
            uint64x2_t acc_b = vdupq_n_u64(0);
            while (sx + 16 <= n) {
                int chunk_end = n - ((n - sx) & 15);
                if (chunk_end - sx > 1048576) chunk_end = sx + 1048576;
                uint32x4_t r32 = vdupq_n_u32(0);
                uint32x4_t g32 = vdupq_n_u32(0);
                uint32x4_t b32 = vdupq_n_u32(0);
                for (; sx < chunk_end; sx += 16, p += 48) {
                    uint8x16x3_t rgb = vld3q_u8(p);
                    r32 = vpadalq_u16(r32, vpaddlq_u8(rgb.val[0]));
                    g32 = vpadalq_u16(g32, vpaddlq_u8(rgb.val[1]));
                    b32 = vpadalq_u16(b32, vpaddlq_u8(rgb.val[2]));
                }
                acc_r = vpadalq_u32(acc_r, r32);
                acc_g = vpadalq_u32(acc_g, g32);
                acc_b = vpadalq_u32(acc_b, b32);
            }
            sr64 = vaddvq_u64(acc_r);
            sg64 = vaddvq_u64(acc_g);
            sb64 = vaddvq_u64(acc_b);
            if (sx + 8 <= n) {
                uint8x8x3_t rgb8 = vld3_u8(p);
                sr64 += (uint64_t)vaddlv_u8(rgb8.val[0]);
                sg64 += (uint64_t)vaddlv_u8(rgb8.val[1]);
                sb64 += (uint64_t)vaddlv_u8(rgb8.val[2]);
                sx += 8;
                p += 24;
            }
        }
#endif
        if (n - sx <= 16000000) {
            uint32_t sr = 0, sg = 0, sb = 0;
            for (; sx < n; sx++, p += 3) {
                sr += p[0];
                sg += p[1];
                sb += p[2];
            }
            sr64 += sr; sg64 += sg; sb64 += sb;
        } else {
            for (; sx < n; sx++, p += 3) {
                sr64 += p[0];
                sg64 += p[1];
                sb64 += p[2];
            }
        }
    } else if (cs == BP_CS_GRAY) {
        const uint8_t * restrict p = row_ptr + (size_t)sx0;
        if (n <= 16000000) {
            uint32_t sr = 0;
            for (int sx = 0; sx < n; sx++) sr += p[sx];
            sr64 = sg64 = sb64 = sr;
        } else {
            for (int sx = 0; sx < n; sx++) sr64 += p[sx];
            sg64 = sb64 = sr64;
        }
    } else if (cs == BP_CS_CMYK) {
        const uint8_t * restrict p = row_ptr + (size_t)sx0 * 4u;
        const float inv255 = 1.0f / 255.0f;
        for (int sx = 0; sx < n; sx++, p += 4) {
            float rr, gg, bb;
            bp_cmyk_to_rgb((float)p[0] * inv255, (float)p[1] * inv255,
                           (float)p[2] * inv255, (float)p[3] * inv255, &rr, &gg, &bb);
            sr64 += (uint64_t)(rr * 255.0f + 0.5f);
            sg64 += (uint64_t)(gg * 255.0f + 0.5f);
            sb64 += (uint64_t)(bb * 255.0f + 0.5f);
        }
    } else if (cs == BP_CS_INDEXED) {
        const uint8_t * restrict p = row_ptr + (size_t)sx0;
        for (int sx = 0; sx < n; sx++) {
            const uint8_t *rgb = palette + (size_t)p[sx] * 3u;
            sr64 += rgb[0];
            sg64 += rgb[1];
            sb64 += rgb[2];
        }
    }

    dst_acc[0] += sr64;
    dst_acc[1] += sg64;
    dst_acc[2] += sb64;
    dst_acc[3] += (uint64_t)n;
}

static inline void bp_composite_accum_row(bp_surface *surf, int sy, int dx0, int dst_w,
                                          const uint64_t * restrict row_acc,
                                          const bp_image_info *info, float alpha,
                                          bp_blend_mode bm, bool apply_decode) {
    int base = sy * surf->w + dx0;
    for (int dx = 0; dx < dst_w; dx++) {
        const uint64_t *cell = row_acc + (size_t)dx * 4u;
        uint64_t cnt = cell[3];
        if (cnt == 0) continue;

        float inv = 1.0f / ((float)cnt * 255.0f);
        float r = (float)cell[0] * inv;
        float g = (float)cell[1] * inv;
        float b = (float)cell[2] * inv;

        if (apply_decode) {
            if (info->cs_type == BP_CS_GRAY) {
                float v = (float)(info->dmin[0] + (double)r * (info->dmax[0] - info->dmin[0]));
                r = g = b = bp_clampf(v, 0.0f, 1.0f);
            } else {
                r = bp_clampf((float)(info->dmin[0] + (double)r * (info->dmax[0] - info->dmin[0])), 0.0f, 1.0f);
                g = bp_clampf((float)(info->dmin[1] + (double)g * (info->dmax[1] - info->dmin[1])), 0.0f, 1.0f);
                b = bp_clampf((float)(info->dmin[2] + (double)b * (info->dmax[2] - info->dmin[2])), 0.0f, 1.0f);
            }
        }

        if (surf->rgba8_direct && !surf->rgba) {
            uint8_t *d = surf->rgba8_direct + (size_t)(base + dx) * 4u;
            if (alpha >= 0.9999f && bm == BP_BM_NORMAL) {
                d[0] = (uint8_t)(bp_clampf(r, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[1] = (uint8_t)(bp_clampf(g, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[2] = (uint8_t)(bp_clampf(b, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[3] = 255u;
            } else {
                float inv_a = 1.0f - alpha;
                d[0] = (uint8_t)(bp_clampf(r * alpha + ((float)d[0] / 255.0f) * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[1] = (uint8_t)(bp_clampf(g * alpha + ((float)d[1] / 255.0f) * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[2] = (uint8_t)(bp_clampf(b * alpha + ((float)d[2] / 255.0f) * inv_a, 0.0f, 1.0f) * 255.0f + 0.5f);
                d[3] = 255u;
            }
        } else {
            bp_composite_pixel(surf, base + dx, r, g, b, alpha, bm);
        }
    }
}

/* ==================== Parallel Flate Giant-Image Fast Path ==================== */

typedef struct bp_par_row_frag {
    bool     active;
    int64_t  row_idx;
    size_t   filled;
    uint8_t *buf;
} bp_par_row_frag;

typedef struct bp_par_png_pend {
    int64_t  row_idx;
    uint8_t *enc;
} bp_par_png_pend;

typedef struct bp_par_render_ctx {
    const bp_image_info *info;
    bp_mat        ctm;
    float         alpha;
    bp_blend_mode bm;
    bp_surface   *surf;
    int           dx0, dy0, dst_w, dst_h;
    size_t        row_bytes;
    size_t        enc_row_bytes;
    bool          png_pred;
    size_t        png_bpp;
    uint64_t      total_img_bytes;
    bool          axis_aligned;
    bool          transposed;
    bool          single_row_accum;
    bool          apply_decode;
    bool          upscaled_axis;
    int64_t       r_vis_min;
    int64_t       r_vis_max;
    uint64_t      stop_out_bytes;
    const int    *span_s;
    const int    *span_e;

    /* single_row_accum streaming row table (low memory) */
    uint64_t    **dy_rows;
    uint64_t    **free_rows;
    int           free_count;
    int           free_cap;
    int           composited_lo;
    int           composited_hi;
    uint64_t     *thread_row_acc[32];
    int           thread_cur_dy[32];
    bool          thread_row_has_data[32];
    /* Vertical pre-accumulation (RGB8 box downscale): per-thread u16 row sums over [vx0, vx1) */
    uint16_t     *thread_vacc[32];
    int           thread_vrows[32];
    bool          use_vacc;
    int           vx0, vx1;
    int           nthreads;
    pthread_mutex_t acc_mu;

    /* Non-single_row_accum fallback */
    uint64_t     *accum;
    pthread_mutex_t row_mu[64];

    /* Partial-row boundary fragments */
    bp_par_row_frag *frags;
    int              frag_cap;
    uint8_t        **frag_free;
    int              frag_free_count;
    int              frag_free_cap;
    pthread_mutex_t  frag_mu;

    /* Parallel PNG predictor state (Predictor 10..15) */
    uint8_t         *png_tbuf[32][2];
    int              png_tcur[32];
    int64_t          png_tprev_row[32];
    uint8_t         *png_wave_row;
    int64_t          png_wave_idx;
    uint8_t         *png_res_buf[2];
    bp_par_png_pend *png_pend;
    int              png_pend_len;
    int              png_pend_cap;
    bp_par_png_pend *png_tails;
    int              png_tails_len;
    int              png_tails_cap;
} bp_par_render_ctx;

static void bp_par_flush_local_row(bp_par_render_ctx *c, int dy, const uint64_t *local_acc) {
    size_t n_u64 = (size_t)c->dst_w * 4u;
    pthread_mutex_lock(&c->acc_mu);
    uint64_t *dst = c->dy_rows[dy];
    if (!dst) {
        if (c->free_count > 0) {
            dst = c->free_rows[--c->free_count];
            memset(dst, 0, n_u64 * sizeof(uint64_t));
        } else {
            dst = (uint64_t *)calloc(n_u64, sizeof(uint64_t));
        }
        c->dy_rows[dy] = dst;
    }
    if (dst) {
        for (size_t i = 0; i < n_u64; i++) {
            dst[i] += local_acc[i];
        }
    }
    pthread_mutex_unlock(&c->acc_mu);
}

static void bp_par_release_dy_row(bp_par_render_ctx *c, int dy) {
    uint64_t *row_acc = c->dy_rows[dy];
    if (!row_acc) return;
    c->dy_rows[dy] = NULL;
    bp_composite_accum_row(c->surf, c->dy0 + dy, c->dx0, c->dst_w, row_acc,
                           c->info, c->alpha, c->bm, c->apply_decode);
    if (c->free_count >= c->free_cap) {
        int ncap = c->free_cap ? c->free_cap * 2 : 32;
        uint64_t **nf = (uint64_t **)realloc(c->free_rows, (size_t)ncap * sizeof(uint64_t *));
        if (nf) { c->free_rows = nf; c->free_cap = ncap; }
    }
    if (c->free_count < c->free_cap) {
        c->free_rows[c->free_count++] = row_acc;
    } else {
        free(row_acc);
    }
}

static BP_NOINLINE void bp_accum_row_rgb8(const uint8_t * restrict row_ptr,
                                          const int * restrict span_s,
                                          const int * restrict span_e,
                                          int dst_w,
                                          uint64_t * restrict local_row_acc) {
#if defined(__AVX2__)
    const __m256i z256 = _mm256_setzero_si256();
    const __m256i mr0 = _mm256_setr_epi8(
        0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m256i mr1 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1);
    const __m256i mr2 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 5, 8, 11, 14,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13);
    const __m256i mg0 = _mm256_setr_epi8(
        1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m256i mg1 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, 2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13, -1, -1, -1, -1, -1);
    const __m256i mg2 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 5, 8, 11, 14);
    const __m256i mb0 = _mm256_setr_epi8(
        2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m256i mb1 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, 2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1);
    const __m256i mb2 = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 1, 4, 7, 10, 13,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 3, 6, 9, 12, 15);
    const __m128i zero = _mm_setzero_si128();
    const __m128i m0 = _mm_setr_epi8(0, 3, 6, 9, 12, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i m1 = _mm_setr_epi8(1, 4, 7, 10, 13, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i m2 = _mm_setr_epi8(2, 5, 8, 11, 14, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i h1 = _mm_setr_epi8(2, 5, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i h2 = _mm_setr_epi8(0, 3, 6, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
    const __m128i h3 = _mm_setr_epi8(1, 4, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
#elif defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i mask0 = _mm_setr_epi8(-1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1);
    const __m128i mask1 = _mm_setr_epi8(0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0);
    const __m128i mask2 = _mm_setr_epi8(0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0, 0, -1, 0);
#endif
    for (int dx = 0; dx < dst_w; dx++) {
        int sx0 = span_s[dx];
        int sx1 = span_e[dx];
        int n = sx1 - sx0;
        if (n <= 0) continue;
        const uint8_t * restrict p = row_ptr + (size_t)sx0 * 3u;
        uint64_t sr64 = 0, sg64 = 0, sb64 = 0;
        int sx = 0;
#if defined(__AVX2__)
        if (n >= 16) {
            __m256i ar = z256, ag = z256, ab = z256;
            for (; sx + 32 <= n; sx += 32, p += 96) {
                __m256i v0 = _mm256_loadu_si256((const __m256i *)(p + 0));
                __m256i v1 = _mm256_loadu_si256((const __m256i *)(p + 32));
                __m256i v2 = _mm256_loadu_si256((const __m256i *)(p + 64));
                __m256i rr = _mm256_or_si256(
                    _mm256_or_si256(_mm256_shuffle_epi8(v0, mr0), _mm256_shuffle_epi8(v1, mr1)),
                    _mm256_shuffle_epi8(v2, mr2));
                __m256i gg = _mm256_or_si256(
                    _mm256_or_si256(_mm256_shuffle_epi8(v0, mg0), _mm256_shuffle_epi8(v1, mg1)),
                    _mm256_shuffle_epi8(v2, mg2));
                __m256i bb = _mm256_or_si256(
                    _mm256_or_si256(_mm256_shuffle_epi8(v0, mb0), _mm256_shuffle_epi8(v1, mb1)),
                    _mm256_shuffle_epi8(v2, mb2));
                ar = _mm256_add_epi64(ar, _mm256_sad_epu8(rr, z256));
                ag = _mm256_add_epi64(ag, _mm256_sad_epu8(gg, z256));
                ab = _mm256_add_epi64(ab, _mm256_sad_epu8(bb, z256));
            }
            __m128i acc_r = _mm_add_epi64(_mm256_castsi256_si128(ar), _mm256_extracti128_si256(ar, 1));
            __m128i acc_g = _mm_add_epi64(_mm256_castsi256_si128(ag), _mm256_extracti128_si256(ag, 1));
            __m128i acc_b = _mm_add_epi64(_mm256_castsi256_si128(ab), _mm256_extracti128_si256(ab, 1));
            if (sx + 16 <= n) {
                __m128i c0 = _mm_loadu_si128((const __m128i *)(p + 0));
                __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
                __m128i c2 = _mm_loadu_si128((const __m128i *)(p + 32));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c0, m0), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c0, m1), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c0, m2), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c1, m0), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c1, m1), zero));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c1, m2), zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(_mm_shuffle_epi8(c2, m0), zero));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(_mm_shuffle_epi8(c2, m1), zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(_mm_shuffle_epi8(c2, m2), zero));
                sx += 16; p += 48;
            }
            sr64 = (uint64_t)_mm_cvtsi128_si64(acc_r) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_r, acc_r));
            sg64 = (uint64_t)_mm_cvtsi128_si64(acc_g) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_g, acc_g));
            sb64 = (uint64_t)_mm_cvtsi128_si64(acc_b) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_b, acc_b));
        }
        if (sx + 8 <= n) {
            __m128i c0 = _mm_loadu_si128((const __m128i *)(p + 0));
            __m128i c1 = _mm_loadl_epi64((const __m128i *)(p + 16));
            __m128i r8 = _mm_add_epi64(_mm_sad_epu8(_mm_shuffle_epi8(c0, m0), zero),
                                       _mm_sad_epu8(_mm_shuffle_epi8(c1, h1), zero));
            __m128i g8 = _mm_add_epi64(_mm_sad_epu8(_mm_shuffle_epi8(c0, m1), zero),
                                       _mm_sad_epu8(_mm_shuffle_epi8(c1, h2), zero));
            __m128i b8 = _mm_add_epi64(_mm_sad_epu8(_mm_shuffle_epi8(c0, m2), zero),
                                       _mm_sad_epu8(_mm_shuffle_epi8(c1, h3), zero));
            sr64 += (uint64_t)_mm_cvtsi128_si64(r8) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(r8, r8));
            sg64 += (uint64_t)_mm_cvtsi128_si64(g8) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(g8, g8));
            sb64 += (uint64_t)_mm_cvtsi128_si64(b8) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(b8, b8));
            sx += 8; p += 24;
        }
#elif defined(__SSE2__)
        if (n >= 16) {
            __m128i acc_r = zero, acc_g = zero, acc_b = zero;
            for (; sx + 16 <= n; sx += 16, p += 48) {
                __m128i c0 = _mm_loadu_si128((const __m128i *)(p + 0));
                __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
                __m128i c2 = _mm_loadu_si128((const __m128i *)(p + 32));
                __m128i rr = _mm_or_si128(_mm_or_si128(_mm_and_si128(c0, mask0), _mm_and_si128(c1, mask2)),
                                          _mm_and_si128(c2, mask1));
                __m128i gg = _mm_or_si128(_mm_or_si128(_mm_and_si128(c0, mask1), _mm_and_si128(c1, mask0)),
                                          _mm_and_si128(c2, mask2));
                __m128i bb = _mm_or_si128(_mm_or_si128(_mm_and_si128(c0, mask2), _mm_and_si128(c1, mask1)),
                                          _mm_and_si128(c2, mask0));
                acc_r = _mm_add_epi64(acc_r, _mm_sad_epu8(rr, zero));
                acc_g = _mm_add_epi64(acc_g, _mm_sad_epu8(gg, zero));
                acc_b = _mm_add_epi64(acc_b, _mm_sad_epu8(bb, zero));
            }
            sr64 = (uint64_t)_mm_cvtsi128_si64(acc_r) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_r, acc_r));
            sg64 = (uint64_t)_mm_cvtsi128_si64(acc_g) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_g, acc_g));
            sb64 = (uint64_t)_mm_cvtsi128_si64(acc_b) + (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(acc_b, acc_b));
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 8) {
            uint64x2_t acc_r = vdupq_n_u64(0), acc_g = vdupq_n_u64(0), acc_b = vdupq_n_u64(0);
            while (sx + 16 <= n) {
                int chunk_end = n - ((n - sx) & 15);
                if (chunk_end - sx > 1048576) chunk_end = sx + 1048576;
                uint32x4_t r32 = vdupq_n_u32(0), g32 = vdupq_n_u32(0), b32 = vdupq_n_u32(0);
                for (; sx < chunk_end; sx += 16, p += 48) {
                    uint8x16x3_t rgb = vld3q_u8(p);
                    r32 = vpadalq_u16(r32, vpaddlq_u8(rgb.val[0]));
                    g32 = vpadalq_u16(g32, vpaddlq_u8(rgb.val[1]));
                    b32 = vpadalq_u16(b32, vpaddlq_u8(rgb.val[2]));
                }
                acc_r = vpadalq_u32(acc_r, r32);
                acc_g = vpadalq_u32(acc_g, g32);
                acc_b = vpadalq_u32(acc_b, b32);
            }
            sr64 = vaddvq_u64(acc_r);
            sg64 = vaddvq_u64(acc_g);
            sb64 = vaddvq_u64(acc_b);
            if (sx + 8 <= n) {
                uint8x8x3_t rgb8 = vld3_u8(p);
                sr64 += (uint64_t)vaddlv_u8(rgb8.val[0]);
                sg64 += (uint64_t)vaddlv_u8(rgb8.val[1]);
                sb64 += (uint64_t)vaddlv_u8(rgb8.val[2]);
                sx += 8; p += 24;
            }
        }
#endif
        uint32_t sr = 0, sg = 0, sb = 0;
        for (; sx < n; sx++, p += 3) {
            sr += p[0]; sg += p[1]; sb += p[2];
        }
        uint64_t *dst_acc = local_row_acc + (size_t)dx * 4u;
        dst_acc[0] += sr64 + sr;
        dst_acc[1] += sg64 + sg;
        dst_acc[2] += sb64 + sb;
        dst_acc[3] += (uint64_t)n;
    }
}

/* Add one RGB8 source row (bytes [b0, b1)) into a u16 vertical accumulator. */
static BP_NOINLINE void bp_vacc_add_row(uint16_t * restrict acc, const uint8_t * restrict src, size_t nbytes) {
    size_t i = 0;
#if defined(__AVX2__)
    for (; i + 32u <= nbytes; i += 32u) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(src + i));
        __m256i lo = _mm256_cvtepu8_epi16(_mm256_castsi256_si128(v));
        __m256i hi = _mm256_cvtepu8_epi16(_mm256_extracti128_si256(v, 1));
        __m256i a0 = _mm256_loadu_si256((const __m256i *)(acc + i));
        __m256i a1 = _mm256_loadu_si256((const __m256i *)(acc + i + 16u));
        _mm256_storeu_si256((__m256i *)(acc + i), _mm256_add_epi16(a0, lo));
        _mm256_storeu_si256((__m256i *)(acc + i + 16u), _mm256_add_epi16(a1, hi));
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    for (; i + 16u <= nbytes; i += 16u) {
        uint8x16_t v = vld1q_u8(src + i);
        vst1q_u16(acc + i, vaddw_u8(vld1q_u16(acc + i), vget_low_u8(v)));
        vst1q_u16(acc + i + 8u, vaddw_u8(vld1q_u16(acc + i + 8u), vget_high_u8(v)));
    }
#endif
    for (; i < nbytes; i++) acc[i] = (uint16_t)(acc[i] + src[i]);
}

/* Reduce the u16 vertical accumulator horizontally into per-destination-pixel sums. */
static BP_NOINLINE void bp_vacc_reduce(const bp_par_render_ctx *c, const uint16_t * restrict acc,
                                       int nrows, uint64_t * restrict local_row_acc) {
    const int dst_w = c->dst_w;
    const int vx0 = c->vx0;
    for (int dx = 0; dx < dst_w; dx++) {
        int sx0 = c->span_s[dx];
        int sx1 = c->span_e[dx];
        int n = sx1 - sx0;
        if (n <= 0) continue;
        const uint16_t * restrict p = acc + (size_t)(sx0 - vx0) * 3u;
        uint64_t s0 = 0, s1 = 0, s2 = 0;
        int sx = 0;
#if defined(__AVX2__)
        if (n >= 8) {
            /* 8 pixels = 24 u16 = 3 x 8-lane u32 vectors; channel pattern repeats every 3 vectors */
            __m256i a0 = _mm256_setzero_si256(), a1 = a0, a2 = a0;
            int blk = 0;
            for (; sx + 8 <= n; sx += 8, p += 24) {
                a0 = _mm256_add_epi32(a0, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(p + 0))));
                a1 = _mm256_add_epi32(a1, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(p + 8))));
                a2 = _mm256_add_epi32(a2, _mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(p + 16))));
                if (++blk == 8192) {
                    uint32_t t0[8], t1[8], t2[8];
                    _mm256_storeu_si256((__m256i *)t0, a0);
                    _mm256_storeu_si256((__m256i *)t1, a1);
                    _mm256_storeu_si256((__m256i *)t2, a2);
                    for (int k = 0; k < 8; k++) {
                        uint64_t v0 = t0[k], v1 = t1[k], v2 = t2[k];
                        int c0 = k % 3, c1 = (k + 8) % 3, c2 = (k + 16) % 3;
                        if (c0 == 0) s0 += v0; else if (c0 == 1) s1 += v0; else s2 += v0;
                        if (c1 == 0) s0 += v1; else if (c1 == 1) s1 += v1; else s2 += v1;
                        if (c2 == 0) s0 += v2; else if (c2 == 1) s1 += v2; else s2 += v2;
                    }
                    a0 = _mm256_setzero_si256(); a1 = a0; a2 = a0; blk = 0;
                }
            }
            uint32_t t0[8], t1[8], t2[8];
            _mm256_storeu_si256((__m256i *)t0, a0);
            _mm256_storeu_si256((__m256i *)t1, a1);
            _mm256_storeu_si256((__m256i *)t2, a2);
            /* element e = 8*v + k has channel e % 3 */
            s0 += (uint64_t)t0[0] + t0[3] + t0[6] + t1[1] + t1[4] + t1[7] + t2[2] + t2[5];
            s1 += (uint64_t)t0[1] + t0[4] + t0[7] + t1[2] + t1[5] + t2[0] + t2[3] + t2[6];
            s2 += (uint64_t)t0[2] + t0[5] + t1[0] + t1[3] + t1[6] + t2[1] + t2[4] + t2[7];
        }
#elif defined(__ARM_NEON) || defined(__aarch64__)
        if (n >= 8) {
            uint64x2_t q0 = vdupq_n_u64(0), q1 = q0, q2 = q0;
            while (sx + 8 <= n) {
                int lim = sx + 8 * 4096;
                uint32x4_t r = vdupq_n_u32(0), g = r, b = r;
                for (; sx + 8 <= n && sx < lim; sx += 8, p += 24) {
                    uint16x8x3_t v = vld3q_u16(p);
                    r = vpadalq_u16(r, v.val[0]);
                    g = vpadalq_u16(g, v.val[1]);
                    b = vpadalq_u16(b, v.val[2]);
                }
                q0 = vpadalq_u32(q0, r); q1 = vpadalq_u32(q1, g); q2 = vpadalq_u32(q2, b);
            }
            s0 = vaddvq_u64(q0); s1 = vaddvq_u64(q1); s2 = vaddvq_u64(q2);
        }
#endif
        for (; sx < n; sx++, p += 3) { s0 += p[0]; s1 += p[1]; s2 += p[2]; }
        uint64_t *d = local_row_acc + (size_t)dx * 4u;
        d[0] += s0;
        d[1] += s1;
        d[2] += s2;
        d[3] += (uint64_t)n * (uint64_t)nrows;
    }
}

static void bp_vacc_flush(bp_par_render_ctx *c, int t, uint64_t *local_row_acc) {
    int nr = c->thread_vrows[t];
    if (nr <= 0) return;
    uint16_t *acc = c->thread_vacc[t];
    bp_vacc_reduce(c, acc, nr, local_row_acc);
    memset(acc, 0, (size_t)(c->vx1 - c->vx0) * 3u * sizeof(uint16_t));
    c->thread_vrows[t] = 0;
}

static void bp_par_process_row(bp_par_render_ctx *c, int t, int64_t r, const uint8_t *row_ptr,
                               int *cur_dy, bool *row_has_data, uint64_t *local_row_acc) {
    double v = 1.0 - ((double)r + 0.5) / (double)c->info->img_h;
    int dst_w = c->dst_w;
    int dst_h = c->dst_h;

    if (c->single_row_accum) {
        double py = c->ctm.d * v + c->ctm.f;
        int dy = (int)floor(py) - c->dy0;
        if (dy != *cur_dy) {
            if (*cur_dy >= 0 && *row_has_data) {
                if (c->use_vacc) bp_vacc_flush(c, t, local_row_acc);
                bp_par_flush_local_row(c, *cur_dy, local_row_acc);
                memset(local_row_acc, 0, (size_t)dst_w * 4u * sizeof(uint64_t));
                *row_has_data = false;
            }
            *cur_dy = (dy >= 0 && dy < dst_h) ? dy : -1;
        }
        if (*cur_dy >= 0) {
            *row_has_data = true;
            if (c->use_vacc) {
                if (c->thread_vrows[t] >= 257) bp_vacc_flush(c, t, local_row_acc);
                bp_vacc_add_row(c->thread_vacc[t], row_ptr + (size_t)c->vx0 * 3u,
                                (size_t)(c->vx1 - c->vx0) * 3u);
                c->thread_vrows[t]++;
            } else if (c->info->cs_type == BP_CS_RGB) {
                bp_accum_row_rgb8(row_ptr, c->span_s, c->span_e, dst_w, local_row_acc);
            } else {
                for (int dx = 0; dx < dst_w; dx++) {
                    int sx0 = c->span_s[dx];
                    int sx1 = c->span_e[dx];
                    if (sx0 < sx1) {
                        bp_accum_span_rgb(row_ptr, sx0, sx1, local_row_acc + (size_t)dx * 4u,
                                          c->info->cs_type, c->info->palette);
                    }
                }
            }
        }
        return;
    }

    if (c->upscaled_axis) {
        if (r < c->r_vis_min || r >= c->r_vis_max) return;
        double v_top = 1.0 - (double)r / (double)c->info->img_h;
        double v_bot = 1.0 - (double)(r + 1) / (double)c->info->img_h;
        double y_a = c->ctm.d * v_top + c->ctm.f;
        double y_b = c->ctm.d * v_bot + c->ctm.f;
        int y_lo = (int)floor(y_a < y_b ? y_a : y_b) - c->dy0 - 1;
        int y_hi = (int)ceil(y_a > y_b ? y_a : y_b) - c->dy0 + 1;
        if (y_lo < 0) y_lo = 0;
        if (y_hi > dst_h) y_hi = dst_h;
        if (y_lo >= y_hi) return;

        bool any_owned = false;
        for (int ey = y_lo; ey < y_hi; ey++) {
            double cy = (double)(c->dy0 + ey) + 0.5;
            int64_t owner = (int64_t)floor((1.0 - (cy - c->ctm.f) / c->ctm.d) * (double)c->info->img_h);
            if (owner < 0) owner = 0;
            if (owner >= c->info->img_h) owner = c->info->img_h - 1;
            if (owner == r) { any_owned = true; break; }
        }
        if (!any_owned) return;

        for (int dx = 0; dx < dst_w; dx++) {
            int sx0 = c->span_s[dx];
            int sx1 = c->span_e[dx];
            if (sx0 < sx1) {
                bp_accum_span_rgb(row_ptr, sx0, sx1, local_row_acc + (size_t)dx * 4u,
                                  c->info->cs_type, c->info->palette);
            }
        }
        for (int ey = y_lo; ey < y_hi; ey++) {
            double cy = (double)(c->dy0 + ey) + 0.5;
            int64_t owner = (int64_t)floor((1.0 - (cy - c->ctm.f) / c->ctm.d) * (double)c->info->img_h);
            if (owner < 0) owner = 0;
            if (owner >= c->info->img_h) owner = c->info->img_h - 1;
            if (owner == r) {
                bp_composite_accum_row(c->surf, c->dy0 + ey, c->dx0, dst_w, local_row_acc,
                                       c->info, c->alpha, c->bm, c->apply_decode);
            }
        }
        memset(local_row_acc, 0, (size_t)dst_w * 4u * sizeof(uint64_t));
        return;
    }

    if (c->axis_aligned) {
        double py = c->ctm.d * v + c->ctm.f;
        int dy = (int)floor(py) - c->dy0;
        if (dy >= 0 && dy < dst_h) {
            for (int dx = 0; dx < dst_w; dx++) {
                int sx0 = c->span_s[dx];
                int sx1 = c->span_e[dx];
                if (sx0 < sx1) {
                    bp_accum_span_rgb(row_ptr, sx0, sx1, local_row_acc + (size_t)dx * 4u,
                                      c->info->cs_type, c->info->palette);
                }
            }
            pthread_mutex_lock(&c->row_mu[dy & 63]);
            uint64_t *row_acc = c->accum + (size_t)dy * (size_t)dst_w * 4u;
            size_t n_u64 = (size_t)dst_w * 4u;
            for (size_t i = 0; i < n_u64; i++) row_acc[i] += local_row_acc[i];
            pthread_mutex_unlock(&c->row_mu[dy & 63]);
            memset(local_row_acc, 0, n_u64 * sizeof(uint64_t));
        }
    } else if (c->transposed) {
        double px = c->ctm.c * v + c->ctm.e;
        int dx = (int)floor(px) - c->dx0;
        if (dx >= 0 && dx < dst_w) {
            for (int dy = 0; dy < dst_h; dy++) {
                int sx0 = c->span_s[dy];
                int sx1 = c->span_e[dy];
                if (sx0 < sx1) {
                    uint64_t cell_tmp[4] = {0, 0, 0, 0};
                    bp_accum_span_rgb(row_ptr, sx0, sx1, cell_tmp,
                                      c->info->cs_type, c->info->palette);
                    pthread_mutex_lock(&c->row_mu[dy & 63]);
                    uint64_t *cell = c->accum + ((size_t)dy * (size_t)dst_w + (size_t)dx) * 4u;
                    cell[0] += cell_tmp[0]; cell[1] += cell_tmp[1];
                    cell[2] += cell_tmp[2]; cell[3] += cell_tmp[3];
                    pthread_mutex_unlock(&c->row_mu[dy & 63]);
                }
            }
        }
    } else {
        double px = c->ctm.c * v + c->ctm.e;
        double py = c->ctm.d * v + c->ctm.f;
        double dpx = c->ctm.a / (double)c->info->img_w;
        double dpy = c->ctm.b / (double)c->info->img_w;
        px += 0.5 * dpx;
        py += 0.5 * dpy;
        int64_t w = c->info->img_w;
        for (int64_t col = 0; col < w; col++) {
            int dx = (int)floor(px) - c->dx0;
            int dy = (int)floor(py) - c->dy0;
            if ((unsigned)dx < (unsigned)dst_w && (unsigned)dy < (unsigned)dst_h) {
                uint64_t r0 = 0, g0 = 0, b0 = 0;
                if (c->info->cs_type == BP_CS_RGB) {
                    const uint8_t *p = row_ptr + (size_t)col * 3u;
                    r0 = p[0]; g0 = p[1]; b0 = p[2];
                } else if (c->info->cs_type == BP_CS_GRAY) {
                    r0 = g0 = b0 = row_ptr[col];
                } else if (c->info->cs_type == BP_CS_CMYK) {
                    const uint8_t *p = row_ptr + (size_t)col * 4u;
                    float rr, gg, bb;
                    bp_cmyk_to_rgb((float)p[0] / 255.0f, (float)p[1] / 255.0f,
                                   (float)p[2] / 255.0f, (float)p[3] / 255.0f, &rr, &gg, &bb);
                    r0 = (uint64_t)(rr * 255.0f + 0.5f);
                    g0 = (uint64_t)(gg * 255.0f + 0.5f);
                    b0 = (uint64_t)(bb * 255.0f + 0.5f);
                } else if (c->info->cs_type == BP_CS_INDEXED) {
                    const uint8_t *rgb = c->info->palette + (size_t)row_ptr[col] * 3u;
                    r0 = rgb[0]; g0 = rgb[1]; b0 = rgb[2];
                }
                pthread_mutex_lock(&c->row_mu[dy & 63]);
                uint64_t *cell = c->accum + ((size_t)dy * (size_t)dst_w + (size_t)dx) * 4u;
                cell[0] += r0; cell[1] += g0; cell[2] += b0; cell[3] += 1;
                pthread_mutex_unlock(&c->row_mu[dy & 63]);
            }
            px += dpx;
            py += dpy;
        }
    }
}

static int bp_par_submit_frag(bp_par_render_ctx *c, int64_t row_idx, size_t off_in_row,
                              const uint8_t *src, size_t frag_len, uint8_t **completed_out) {
    *completed_out = NULL;
    pthread_mutex_lock(&c->frag_mu);

    int match = -1;
    int empty = -1;
    for (int i = 0; i < c->frag_cap; i++) {
        if (c->frags[i].active) {
            if (c->frags[i].row_idx == row_idx) { match = i; break; }
        } else if (empty < 0) {
            empty = i;
        }
    }

    int slot_idx = match;
    if (slot_idx < 0) {
        if (empty < 0) {
            int ncap = c->frag_cap ? c->frag_cap * 2 : 16;
            bp_par_row_frag *nf = (bp_par_row_frag *)realloc(c->frags, (size_t)ncap * sizeof(bp_par_row_frag));
            if (!nf) { pthread_mutex_unlock(&c->frag_mu); return -1; }
            for (int i = c->frag_cap; i < ncap; i++) {
                memset(&nf[i], 0, sizeof(nf[i]));
            }
            c->frags = nf;
            slot_idx = c->frag_cap;
            c->frag_cap = ncap;
        } else {
            slot_idx = empty;
        }
        bp_par_row_frag *s = &c->frags[slot_idx];
        s->active = true;
        s->row_idx = row_idx;
        s->filled = 0;
        if (!s->buf) {
            if (c->frag_free_count > 0) {
                s->buf = c->frag_free[--c->frag_free_count];
            } else {
                s->buf = (uint8_t *)malloc(c->enc_row_bytes);
                if (!s->buf) {
                    s->active = false;
                    pthread_mutex_unlock(&c->frag_mu);
                    return -1;
                }
            }
        }
    }

    bp_par_row_frag *s = &c->frags[slot_idx];
    memcpy(s->buf + off_in_row, src, frag_len);
    s->filled += frag_len;
    if (s->filled == c->enc_row_bytes) {
        *completed_out = s->buf;
        s->buf = NULL;
        s->active = false;
        s->filled = 0;
    }

    pthread_mutex_unlock(&c->frag_mu);
    return 0;
}

static void bp_par_recycle_frag_buf(bp_par_render_ctx *c, uint8_t *buf) {
    if (!buf) return;
    pthread_mutex_lock(&c->frag_mu);
    if (c->frag_free_count < 32) {
        if (c->frag_free_count >= c->frag_free_cap) {
            int ncap = c->frag_free_cap ? c->frag_free_cap * 2 : 16;
            if (ncap > 32) ncap = 32;
            uint8_t **nf = (uint8_t **)realloc(c->frag_free, (size_t)ncap * sizeof(uint8_t *));
            if (nf) { c->frag_free = nf; c->frag_free_cap = ncap; }
        }
        if (c->frag_free_count < c->frag_free_cap) {
            c->frag_free[c->frag_free_count++] = buf;
            pthread_mutex_unlock(&c->frag_mu);
            return;
        }
    }
    pthread_mutex_unlock(&c->frag_mu);
    free(buf);
}

static int bp_par_png_push_pend(bp_par_render_ctx *c, int64_t row_idx, const uint8_t *enc) {
    pthread_mutex_lock(&c->frag_mu);
    uint8_t *buf = NULL;
    if (c->frag_free_count > 0) {
        buf = c->frag_free[--c->frag_free_count];
    } else {
        buf = (uint8_t *)malloc(c->enc_row_bytes);
    }
    if (!buf) {
        pthread_mutex_unlock(&c->frag_mu);
        return -1;
    }
    memcpy(buf, enc, c->enc_row_bytes);
    if (c->png_pend_len >= c->png_pend_cap) {
        int ncap = c->png_pend_cap ? c->png_pend_cap * 2 : 64;
        bp_par_png_pend *np = (bp_par_png_pend *)realloc(c->png_pend, (size_t)ncap * sizeof(*np));
        if (!np) {
            free(buf);
            pthread_mutex_unlock(&c->frag_mu);
            return -1;
        }
        c->png_pend = np;
        c->png_pend_cap = ncap;
    }
    c->png_pend[c->png_pend_len++] = (bp_par_png_pend){ row_idx, buf };
    pthread_mutex_unlock(&c->frag_mu);
    return 0;
}

static int bp_par_png_push_tail(bp_par_render_ctx *c, int64_t row_idx, const uint8_t *unfiltered) {
    pthread_mutex_lock(&c->frag_mu);
    uint8_t *buf = NULL;
    if (c->frag_free_count > 0) {
        buf = c->frag_free[--c->frag_free_count];
    } else {
        buf = (uint8_t *)malloc(c->enc_row_bytes);
    }
    if (!buf) {
        pthread_mutex_unlock(&c->frag_mu);
        return -1;
    }
    memcpy(buf, unfiltered, c->row_bytes);
    if (c->png_tails_len >= c->png_tails_cap) {
        int ncap = c->png_tails_cap ? c->png_tails_cap * 2 : 32;
        bp_par_png_pend *nt = (bp_par_png_pend *)realloc(c->png_tails, (size_t)ncap * sizeof(*nt));
        if (!nt) {
            free(buf);
            pthread_mutex_unlock(&c->frag_mu);
            return -1;
        }
        c->png_tails = nt;
        c->png_tails_cap = ncap;
    }
    c->png_tails[c->png_tails_len++] = (bp_par_png_pend){ row_idx, buf };
    pthread_mutex_unlock(&c->frag_mu);
    return 0;
}

static inline void bp_par_png_unfilter_emit(bp_par_render_ctx *c, int thread_idx, int64_t r,
                                            uint8_t ftype, const uint8_t *rp,
                                            int *cur_dy, bool *row_has_data,
                                            uint64_t *local_row_acc) {
    int prev_slot = c->png_tcur[thread_idx];
    int cur_slot = prev_slot ^ 1;
    const uint8_t *prev = (r == 0 || ftype == 0 || ftype == 1)
                        ? NULL : c->png_tbuf[thread_idx][prev_slot];
    uint8_t *dst = c->png_tbuf[thread_idx][cur_slot];
    if (r >= c->r_vis_min && r < c->r_vis_max && c->single_row_accum && c->use_vacc &&
        c->vx0 == 0 && (size_t)c->vx1 * 3u == c->row_bytes) {
        double v = 1.0 - ((double)r + 0.5) / (double)c->info->img_h;
        int dy = (int)floor(c->ctm.d * v + c->ctm.f) - c->dy0;
        if (dy != *cur_dy) {
            if (*cur_dy >= 0 && *row_has_data) {
                bp_vacc_flush(c, thread_idx, local_row_acc);
                bp_par_flush_local_row(c, *cur_dy, local_row_acc);
                memset(local_row_acc, 0, (size_t)c->dst_w * 4u * sizeof(uint64_t));
                *row_has_data = false;
            }
            *cur_dy = (dy >= 0 && dy < c->dst_h) ? dy : -1;
        }
        if (*cur_dy >= 0) {
            *row_has_data = true;
            if (c->thread_vrows[thread_idx] >= 257) bp_vacc_flush(c, thread_idx, local_row_acc);
            bp_unfilter_png_row_disjoint_vacc(ftype, rp + 1, prev, dst, c->thread_vacc[thread_idx],
                                              c->row_bytes, c->png_bpp);
            c->thread_vrows[thread_idx]++;
            c->png_tcur[thread_idx] = cur_slot;
            c->png_tprev_row[thread_idx] = r;
            return;
        }
    }
    bp_unfilter_png_row_disjoint(ftype, rp + 1, prev, dst, c->row_bytes, c->png_bpp);
    c->png_tcur[thread_idx] = cur_slot;
    c->png_tprev_row[thread_idx] = r;
    if (r >= c->r_vis_min && r < c->r_vis_max) {
        bp_par_process_row(c, thread_idx, r, dst, cur_dy, row_has_data, local_row_acc);
    }
}

static inline int bp_par_png_handle_row(bp_par_render_ctx *c, int thread_idx, int64_t r,
                                        const uint8_t *rp, int *cur_dy, bool *row_has_data,
                                        uint64_t *local_row_acc) {
    uint8_t ftype = rp[0];
    int64_t tprev = c->png_tprev_row[thread_idx];
    if (tprev >= 0 && r != tprev + 1) {
        /* Eagerly drain any out-of-order pending rows in png_pend that directly
         * follow tprev (e.g. from chunk z+1 finishing before chunk z), keeping
         * png_pend tiny and recycling buffers immediately in parallel. */
        bool drained_any = false;
        for (;;) {
            uint8_t *pbuf = NULL;
            pthread_mutex_lock(&c->frag_mu);
            for (int k = c->png_pend_len - 1; k >= 0; k--) {
                if (c->png_pend[k].row_idx == tprev + 1) {
                    pbuf = c->png_pend[k].enc;
                    c->png_pend[k] = c->png_pend[--c->png_pend_len];
                    break;
                }
            }
            pthread_mutex_unlock(&c->frag_mu);
            if (!pbuf) break;
            tprev++;
            bp_par_png_unfilter_emit(c, thread_idx, tprev, pbuf[0], pbuf,
                                     cur_dy, row_has_data, local_row_acc);
            bp_par_recycle_frag_buf(c, pbuf);
            drained_any = true;
        }
        /* Preserve tail row for any future chunk that hasn't arrived yet. */
        if (!drained_any || tprev + 1 < (int64_t)c->info->img_h) {
            if (bp_par_png_push_tail(c, tprev, c->png_tbuf[thread_idx][c->png_tcur[thread_idx]]) != 0)
                return -1;
        }
        c->png_tprev_row[thread_idx] = -1;
        tprev = -1;
    }
    if (ftype >= 2 && r > 0 && tprev != r - 1) {
        /* Eagerly resolve against png_tails when row r - 1 is already finished
         * (the common case in monotonic ring-buffer streaming): avoids holding
         * hundreds of MB of pending seam rows and recycles the tail buffer now. */
        uint8_t *tbuf = NULL;
        pthread_mutex_lock(&c->frag_mu);
        for (int k = c->png_tails_len - 1; k >= 0; k--) {
            if (c->png_tails[k].row_idx == r - 1) {
                tbuf = c->png_tails[k].enc;
                c->png_tails[k] = c->png_tails[--c->png_tails_len];
                break;
            }
        }
        pthread_mutex_unlock(&c->frag_mu);
        if (tbuf) {
            int prev_slot = c->png_tcur[thread_idx];
            memcpy(c->png_tbuf[thread_idx][prev_slot], tbuf, c->row_bytes);
            bp_par_recycle_frag_buf(c, tbuf);
            tprev = r - 1;
        }
    }
    if (ftype == 0 || ftype == 1 || r == 0 || tprev == r - 1) {
        bp_par_png_unfilter_emit(c, thread_idx, r, ftype, rp,
                                 cur_dy, row_has_data, local_row_acc);
        return 0;
    }
    return bp_par_png_push_pend(c, r, rp);
}

static int bp_par_png_cmp(const void *a, const void *b) {
    int64_t ra = ((const bp_par_png_pend *)a)->row_idx;
    int64_t rb = ((const bp_par_png_pend *)b)->row_idx;
    return (ra < rb) ? -1 : ((ra > rb) ? 1 : 0);
}

typedef struct {
    int start, end;
    const uint8_t *init_prev;
    bool resolved;
} bp_png_run_t;

typedef struct {
    bp_par_render_ctx *c;
    bp_png_run_t *runs;
    int n_runs;
    int *next_run;
    int t;
    uint8_t *last_row_out;
    int64_t last_row_idx;
} bp_png_resolve_job_t;

static void *bp_png_resolve_worker(void *arg) {
    bp_png_resolve_job_t *j = (bp_png_resolve_job_t *)arg;
    bp_par_render_ctx *c = j->c;
    int t = j->t;
    uint8_t *buf0 = (uint8_t *)malloc(c->row_bytes);
    uint8_t *buf1 = (uint8_t *)malloc(c->row_bytes);
    if (!buf0 || !buf1) { free(buf0); free(buf1); return NULL; }
    uint8_t *bufs[2] = { buf0, buf1 };
    uint64_t *local_row_acc = c->thread_row_acc[t];
    int cur_dy = c->single_row_accum ? c->thread_cur_dy[t] : -1;
    bool row_has_data = c->single_row_accum ? c->thread_row_has_data[t] : false;

    for (;;) {
        int ridx = __atomic_fetch_add(j->next_run, 1, __ATOMIC_RELAXED);
        if (ridx >= j->n_runs) break;
        bp_png_run_t *run = &j->runs[ridx];
        const uint8_t *prev = run->init_prev;
        int slot = 0;
        for (int i = run->start; i < run->end; i++) {
            int64_t r = c->png_pend[i].row_idx;
            uint8_t *dst = bufs[slot];
            bool fused = false;
            if (r >= c->r_vis_min && r < c->r_vis_max && c->single_row_accum && c->use_vacc &&
                c->vx0 == 0 && (size_t)c->vx1 * 3u == c->row_bytes) {
                double v = 1.0 - ((double)r + 0.5) / (double)c->info->img_h;
                int dy = (int)floor(c->ctm.d * v + c->ctm.f) - c->dy0;
                if (dy != cur_dy) {
                    if (cur_dy >= 0 && row_has_data) {
                        bp_vacc_flush(c, t, local_row_acc);
                        bp_par_flush_local_row(c, cur_dy, local_row_acc);
                        memset(local_row_acc, 0, (size_t)c->dst_w * 4u * sizeof(uint64_t));
                        row_has_data = false;
                    }
                    cur_dy = (dy >= 0 && dy < c->dst_h) ? dy : -1;
                }
                if (cur_dy >= 0) {
                    row_has_data = true;
                    if (c->thread_vrows[t] >= 257) bp_vacc_flush(c, t, local_row_acc);
                    bp_unfilter_png_row_disjoint_vacc(c->png_pend[i].enc[0], c->png_pend[i].enc + 1,
                                                      prev, dst, c->thread_vacc[t],
                                                      c->row_bytes, c->png_bpp);
                    c->thread_vrows[t]++;
                    fused = true;
                }
            }
            if (!fused) {
                bp_unfilter_png_row_disjoint(c->png_pend[i].enc[0], c->png_pend[i].enc + 1,
                                             prev, dst, c->row_bytes, c->png_bpp);
                if (r >= c->r_vis_min && r < c->r_vis_max) {
                    bp_par_process_row(c, t, r, dst, &cur_dy, &row_has_data, local_row_acc);
                }
            }
            if (r == j->last_row_idx && j->last_row_out) {
                memcpy(j->last_row_out, dst, c->row_bytes);
            }
            prev = dst;
            slot ^= 1;
        }
        run->resolved = true;
    }
    if (c->single_row_accum) {
        c->thread_cur_dy[t] = cur_dy;
        c->thread_row_has_data[t] = row_has_data;
    }
    free(buf0);
    free(buf1);
    return NULL;
}

static void bp_par_png_resolve_wave(bp_par_render_ctx *c) {
    if (!c->png_pred) return;
    typedef struct { int64_t row; const uint8_t *buf; } known_t;
    known_t known[34];
    int nk = 0;
    if (c->png_wave_idx >= 0 && c->png_wave_row) {
        known[nk++] = (known_t){ c->png_wave_idx, c->png_wave_row };
    }
    int64_t max_t_row = -1;
    const uint8_t *max_t_buf = NULL;
    for (int t = 0; t < c->nthreads; t++) {
        if (c->png_tprev_row[t] >= 0) {
            known[nk++] = (known_t){ c->png_tprev_row[t], c->png_tbuf[t][c->png_tcur[t]] };
            if (c->png_tprev_row[t] > max_t_row) {
                max_t_row = c->png_tprev_row[t];
                max_t_buf = c->png_tbuf[t][c->png_tcur[t]];
            }
        }
    }
    for (int i = 0; i < c->png_tails_len; i++) {
        if (c->png_tails[i].row_idx > max_t_row) {
            max_t_row = c->png_tails[i].row_idx;
            max_t_buf = c->png_tails[i].enc;
        }
    }

    int64_t last_res_row = -1;
    int res_slot = 0;
    if (c->png_pend_len > 0) {
        if (c->png_pend_len > 1) {
            qsort(c->png_pend, (size_t)c->png_pend_len, sizeof(c->png_pend[0]), bp_par_png_cmp);
        }
        /* Group into independent contiguous row runs whose first row's prev is already known. */
        bp_png_run_t runs_stack[64];
        bp_png_run_t *runs = runs_stack;
        int runs_cap = 64, n_runs = 0;
        bool can_mt = (c->nthreads > 1 && c->png_pend_len >= 4);
        if (can_mt) {
            int i = 0;
            while (i < c->png_pend_len) {
                int64_t r0 = c->png_pend[i].row_idx;
                int j = i + 1;
                while (j < c->png_pend_len && c->png_pend[j].row_idx == c->png_pend[j - 1].row_idx + 1) j++;
                const uint8_t *prev = NULL;
                if (r0 > 0) {
                    for (int k = 0; k < nk; k++) {
                        if (known[k].row == r0 - 1) { prev = known[k].buf; break; }
                    }
                    if (!prev) {
                        for (int k = 0; k < c->png_tails_len; k++) {
                            if (c->png_tails[k].row_idx == r0 - 1) { prev = c->png_tails[k].enc; break; }
                        }
                    }
                }
                if (r0 == 0 || prev) {
                    if (n_runs >= runs_cap) {
                        int ncap = runs_cap * 2;
                        bp_png_run_t *nr = (bp_png_run_t *)malloc((size_t)ncap * sizeof(*nr));
                        if (!nr) { can_mt = false; break; }
                        memcpy(nr, runs, (size_t)n_runs * sizeof(*nr));
                        if (runs != runs_stack) free(runs);
                        runs = nr; runs_cap = ncap;
                    }
                    runs[n_runs++] = (bp_png_run_t){ i, j, prev, false };
                }
                i = j;
            }
        }
        if (can_mt && n_runs >= 2) {
            int64_t max_run_row = -1;
            for (int ri = 0; ri < n_runs; ri++) {
                int64_t r_end = c->png_pend[runs[ri].end - 1].row_idx;
                if (r_end > max_run_row) max_run_row = r_end;
            }
            int nt = c->nthreads < n_runs ? c->nthreads : n_runs;
            if (nt > BP_POOL_MAX_WORKERS + 1) nt = BP_POOL_MAX_WORKERS + 1;
            int next_run = 0;
            bp_png_resolve_job_t jobs[BP_POOL_MAX_WORKERS + 1];
            for (int t = 0; t < nt; t++) {
                jobs[t] = (bp_png_resolve_job_t){
                    c, runs, n_runs, &next_run, t,
                    (max_run_row >= max_t_row && max_run_row > c->png_wave_idx) ? c->png_res_buf[0] : NULL,
                    max_run_row
                };
            }
            bp_pool_run_range(nt, bp_png_resolve_worker, jobs, sizeof(jobs[0]));
            int keep = 0;
            int ri = 0;
            for (int i = 0; i < c->png_pend_len; i++) {
                while (ri < n_runs && i >= runs[ri].end) ri++;
                if (ri < n_runs && i >= runs[ri].start && runs[ri].resolved) {
                    bp_par_recycle_frag_buf(c, c->png_pend[i].enc);
                } else {
                    c->png_pend[keep++] = c->png_pend[i];
                }
            }
            c->png_pend_len = keep;
            last_res_row = max_run_row;
            res_slot = 0;
            if (runs != runs_stack) free(runs);
        } else {
            if (runs != runs_stack) free(runs);
            uint64_t *local_row_acc = c->thread_row_acc[0];
            int cur_dy = c->single_row_accum ? c->thread_cur_dy[0] : -1;
            bool row_has_data = c->single_row_accum ? c->thread_row_has_data[0] : false;
            int keep = 0;
            for (int i = 0; i < c->png_pend_len; i++) {
                int64_t r = c->png_pend[i].row_idx;
                const uint8_t *prev = NULL;
                if (r > 0) {
                    if (last_res_row == r - 1) {
                        prev = c->png_res_buf[res_slot];
                    } else {
                        for (int k = 0; k < nk; k++) {
                            if (known[k].row == r - 1) { prev = known[k].buf; break; }
                        }
                        if (!prev) {
                            for (int k = 0; k < c->png_tails_len; k++) {
                                if (c->png_tails[k].row_idx == r - 1) { prev = c->png_tails[k].enc; break; }
                            }
                        }
                    }
                    if (!prev) {
                        /* Previous row not completed yet (split across wave boundary): keep for next wave */
                        c->png_pend[keep++] = c->png_pend[i];
                        continue;
                    }
                }
                int next_slot = res_slot ^ 1;
                uint8_t *dst = c->png_res_buf[next_slot];
                bp_unfilter_png_row_disjoint(c->png_pend[i].enc[0], c->png_pend[i].enc + 1, prev, dst,
                                             c->row_bytes, c->png_bpp);
                bp_par_recycle_frag_buf(c, c->png_pend[i].enc);
                res_slot = next_slot;
                last_res_row = r;
                if (r >= c->r_vis_min && r < c->r_vis_max) {
                    bp_par_process_row(c, 0, r, dst, &cur_dy, &row_has_data, local_row_acc);
                }
            }
            c->png_pend_len = keep;
            if (c->single_row_accum) {
                c->thread_cur_dy[0] = cur_dy;
                c->thread_row_has_data[0] = row_has_data;
            }
        }
    }

    /* Carry the highest unfiltered row of this wave into c->png_wave_row for the next wave. */
    if (last_res_row >= max_t_row && last_res_row > c->png_wave_idx) {
        memcpy(c->png_wave_row, c->png_res_buf[res_slot], c->row_bytes);
        c->png_wave_idx = last_res_row;
    } else if (max_t_buf && max_t_row > c->png_wave_idx) {
        memcpy(c->png_wave_row, max_t_buf, c->row_bytes);
        c->png_wave_idx = max_t_row;
    }
    for (int i = 0; i < c->png_tails_len; i++) {
        bp_par_recycle_frag_buf(c, c->png_tails[i].enc);
    }
    c->png_tails_len = 0;
    for (int t = 0; t < c->nthreads; t++) {
        c->png_tprev_row[t] = -1;
    }
}

static int bp_par_on_chunk(int thread_idx, uint64_t global_off,
                           const uint8_t *data, size_t len, void *user_ctx) {
    bp_par_render_ctx *c = (bp_par_render_ctx *)user_ctx;
    if (global_off >= c->total_img_bytes || len == 0) return 0;
    uint64_t rem_img = c->total_img_bytes - global_off;
    if ((uint64_t)len > rem_img) len = (size_t)rem_img;

    size_t enc_row_bytes = c->enc_row_bytes;
    if (c->axis_aligned && !c->png_pred) {
        uint64_t min_byte = (uint64_t)c->r_vis_min * (uint64_t)enc_row_bytes;
        uint64_t max_byte = c->stop_out_bytes;
        if (global_off + (uint64_t)len <= min_byte || global_off >= max_byte) {
            return 0;
        }
    }

    uint64_t *local_row_acc = c->thread_row_acc[thread_idx];
    int cur_dy = c->single_row_accum ? c->thread_cur_dy[thread_idx] : -1;
    bool row_has_data = c->single_row_accum ? c->thread_row_has_data[thread_idx] : false;

    size_t pos = 0;

    size_t mod = (size_t)(global_off % (uint64_t)enc_row_bytes);
    if (mod != 0) {
        int64_t lead_row = (int64_t)(global_off / (uint64_t)enc_row_bytes);
        size_t need = enc_row_bytes - mod;
        size_t take = len < need ? len : need;
        uint8_t *full_row = NULL;
        if (bp_par_submit_frag(c, lead_row, mod, data, take, &full_row) != 0) return -1;
        if (full_row) {
            if (c->png_pred) {
                if (bp_par_png_handle_row(c, thread_idx, lead_row, full_row,
                                          &cur_dy, &row_has_data, local_row_acc) != 0) {
                    bp_par_recycle_frag_buf(c, full_row);
                    return -1;
                }
            } else {
                bp_par_process_row(c, thread_idx, lead_row, full_row, &cur_dy, &row_has_data, local_row_acc);
            }
            bp_par_recycle_frag_buf(c, full_row);
        }
        pos += take;
        global_off += (uint64_t)take;
    }

    size_t rem = len - pos;
    size_t full_rows = rem / enc_row_bytes;
    int64_t r = (int64_t)(global_off / (uint64_t)enc_row_bytes);
    const uint8_t *rp = data + pos;

    if (c->png_pred) {
        for (size_t i = 0; i < full_rows; i++, r++, rp += enc_row_bytes) {
            if (bp_par_png_handle_row(c, thread_idx, r, rp,
                                      &cur_dy, &row_has_data, local_row_acc) != 0) return -1;
        }
    } else {
        for (size_t i = 0; i < full_rows; i++, r++, rp += enc_row_bytes) {
            bp_par_process_row(c, thread_idx, r, rp, &cur_dy, &row_has_data, local_row_acc);
        }
    }

    size_t tail = rem % enc_row_bytes;
    if (tail > 0) {
        uint8_t *full_row = NULL;
        if (bp_par_submit_frag(c, r, 0, rp, tail, &full_row) != 0) return -1;
        if (full_row) {
            if (c->png_pred) {
                if (bp_par_png_handle_row(c, thread_idx, r, full_row,
                                          &cur_dy, &row_has_data, local_row_acc) != 0) {
                    bp_par_recycle_frag_buf(c, full_row);
                    return -1;
                }
            } else {
                bp_par_process_row(c, thread_idx, r, full_row, &cur_dy, &row_has_data, local_row_acc);
            }
            bp_par_recycle_frag_buf(c, full_row);
        }
    }

    if (c->single_row_accum) {
        c->thread_cur_dy[thread_idx] = cur_dy;
        c->thread_row_has_data[thread_idx] = row_has_data;
    }
    return 0;
}

static void bp_par_flush_all_threads(bp_par_render_ctx *c) {
    if (!c->single_row_accum) return;
    for (int t = 0; t < c->nthreads; t++) {
        if (c->thread_cur_dy[t] >= 0 && c->thread_row_has_data[t]) {
            if (c->use_vacc) bp_vacc_flush(c, t, c->thread_row_acc[t]);
            bp_par_flush_local_row(c, c->thread_cur_dy[t], c->thread_row_acc[t]);
            memset(c->thread_row_acc[t], 0, (size_t)c->dst_w * 4u * sizeof(uint64_t));
            c->thread_cur_dy[t] = -1;
            c->thread_row_has_data[t] = false;
        }
    }
}

static int bp_par_on_wave(uint64_t total_out_so_far, void *user_ctx) {
    bp_par_render_ctx *c = (bp_par_render_ctx *)user_ctx;
    if (c->png_pred) bp_par_png_resolve_wave(c);
    bp_par_flush_all_threads(c);
    if (c->single_row_accum && total_out_so_far < c->total_img_bytes) {
        int64_t next_full_row = (int64_t)(total_out_so_far / (uint64_t)c->enc_row_bytes);
        if (next_full_row > 0 && next_full_row < c->info->img_h) {
            double v = 1.0 - ((double)next_full_row + 0.5) / (double)c->info->img_h;
            int dy_bound = (int)floor(c->ctm.d * v + c->ctm.f) - c->dy0;

            if (c->ctm.d < 0.0) {
                int lim = dy_bound;
                if (lim < 0) lim = 0;
                if (lim > c->dst_h) lim = c->dst_h;
                for (int dy = c->composited_lo; dy < lim; dy++) {
                    bp_par_release_dy_row(c, dy);
                }
                if (lim > c->composited_lo) c->composited_lo = lim;
            } else {
                int lim = dy_bound;
                if (lim >= c->dst_h) lim = c->dst_h - 1;
                if (lim < -1) lim = -1;
                for (int dy = c->composited_hi; dy > lim; dy--) {
                    bp_par_release_dy_row(c, dy);
                }
                if (lim < c->composited_hi) c->composited_hi = lim;
            }
        }
    }
    if (c->axis_aligned && c->stop_out_bytes > 0 && total_out_so_far >= c->stop_out_bytes) {
        return 2; /* Clean early stop: all visible rows have been decoded and composited */
    }
    return 0;
}

static int bp_render_giant_par_flate(bp_doc *doc, size_t off, size_t src_len,
                                     const bp_image_info *info, bp_mat ctm,
                                     float alpha, bp_blend_mode bm,
                                     bp_surface *surf, int dx0, int dy0, int dx1, int dy1,
                                     int num_threads) {
    int dst_w = dx1 - dx0;
    int dst_h = dy1 - dy0;
    size_t row_bytes = (size_t)info->img_w * (size_t)info->comps;

    bool axis_aligned = (fabs(ctm.b) < 1e-6 && fabs(ctm.c) < 1e-6 &&
                         fabs(ctm.a) > 1e-9 && fabs(ctm.d) > 1e-9);
    bool transposed   = (!axis_aligned && fabs(ctm.a) < 1e-6 && fabs(ctm.d) < 1e-6 &&
                         fabs(ctm.b) > 1e-9 && fabs(ctm.c) > 1e-9);
    bool single_row_accum = (axis_aligned && fabs(ctm.d) <= (double)info->img_h);
    bool upscaled_axis = (axis_aligned && fabs(ctm.d) > (double)info->img_h);

    int max_pf_threads = 24;
    if (doc->mem_budget_bytes > 0) {
        if (doc->mem_budget_bytes <= 64u * 1024u * 1024u) max_pf_threads = 2;
        else if (doc->mem_budget_bytes <= 160u * 1024u * 1024u) max_pf_threads = 4;
        else if (doc->mem_budget_bytes <= 512u * 1024u * 1024u) max_pf_threads = 8;
    }
    int nthreads = num_threads > max_pf_threads ? max_pf_threads : num_threads;
    if (nthreads < 2) return 1;

    bp_par_render_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.info = info;
    ctx.ctm = ctm;
    ctx.alpha = alpha;
    ctx.bm = bm;
    ctx.surf = surf;
    ctx.dx0 = dx0;
    ctx.dy0 = dy0;
    ctx.dst_w = dst_w;
    ctx.dst_h = dst_h;
    bool png_pred = (info->predictor >= 10 && info->predictor <= 15 && info->bpc == 8);
    size_t enc_row_bytes = png_pred ? (row_bytes + 1u) : row_bytes;
    ctx.row_bytes = row_bytes;
    ctx.enc_row_bytes = enc_row_bytes;
    ctx.png_pred = png_pred;
    ctx.png_bpp = (size_t)info->comps;
    ctx.png_wave_idx = -1;
    ctx.total_img_bytes = (uint64_t)info->img_h * (uint64_t)enc_row_bytes;
    ctx.axis_aligned = axis_aligned;
    ctx.transposed = transposed;
    ctx.single_row_accum = single_row_accum;
    ctx.upscaled_axis = upscaled_axis;
    ctx.apply_decode = (!info->is_default_decode &&
                        (info->cs_type == BP_CS_RGB || info->cs_type == BP_CS_GRAY));
    ctx.composited_lo = 0;
    ctx.composited_hi = dst_h - 1;
    if (axis_aligned) {
        double v0 = ((double)dy0 - ctm.f) / ctm.d;
        double v1 = ((double)dy1 - ctm.f) / ctm.d;
        double ra = (1.0 - v0) * (double)info->img_h;
        double rb = (1.0 - v1) * (double)info->img_h;
        double rlo = ra < rb ? ra : rb;
        double rhi = ra > rb ? ra : rb;
        int64_t rmin = (int64_t)floor(rlo) - 1;
        int64_t rmax = (int64_t)ceil(rhi) + 1;
        if (rmin < 0) rmin = 0;
        if (rmax > info->img_h) rmax = info->img_h;
        if (rmin >= rmax) return 0;
        ctx.r_vis_min = rmin;
        ctx.r_vis_max = rmax;
        ctx.stop_out_bytes = (uint64_t)rmax * (uint64_t)enc_row_bytes;
    } else {
        ctx.r_vis_min = 0;
        ctx.r_vis_max = info->img_h;
        ctx.stop_out_bytes = ctx.total_img_bytes;
    }

    pthread_mutex_init(&ctx.acc_mu, NULL);
    pthread_mutex_init(&ctx.frag_mu, NULL);
    for (int i = 0; i < 64; i++) pthread_mutex_init(&ctx.row_mu[i], NULL);

    int *span_s = NULL, *span_e = NULL;
    if (axis_aligned) {
        span_s = (int *)malloc((size_t)dst_w * sizeof(int));
        span_e = (int *)malloc((size_t)dst_w * sizeof(int));
        if (!span_s || !span_e) goto oom;
        bp_compute_axis_spans(info->img_w, ctm.a, ctm.e, dx0, dst_w, span_s, span_e);
    } else if (transposed) {
        span_s = (int *)malloc((size_t)dst_h * sizeof(int));
        span_e = (int *)malloc((size_t)dst_h * sizeof(int));
        if (!span_s || !span_e) goto oom;
        bp_compute_axis_spans(info->img_w, ctm.b, ctm.f, dy0, dst_h, span_s, span_e);
    }
    ctx.span_s = span_s;
    ctx.span_e = span_e;

    if (single_row_accum) {
        ctx.dy_rows = (uint64_t **)calloc((size_t)dst_h, sizeof(uint64_t *));
        if (!ctx.dy_rows) goto oom;
    } else if (!upscaled_axis) {
        ctx.accum = (uint64_t *)calloc((size_t)dst_w * (size_t)dst_h * 4u, sizeof(uint64_t));
        if (!ctx.accum) goto oom;
    }

    ctx.nthreads = nthreads;
    for (int t = 0; t < nthreads; t++) {
        ctx.thread_row_acc[t] = (uint64_t *)calloc((size_t)dst_w * 4u, sizeof(uint64_t));
        ctx.thread_cur_dy[t] = -1;
        ctx.thread_row_has_data[t] = false;
        ctx.png_tprev_row[t] = -1;
        if (!ctx.thread_row_acc[t]) goto oom;
        if (png_pred) {
            ctx.png_tbuf[t][0] = (uint8_t *)malloc(row_bytes);
            ctx.png_tbuf[t][1] = (uint8_t *)malloc(row_bytes);
            if (!ctx.png_tbuf[t][0] || !ctx.png_tbuf[t][1]) goto oom;
        }
    }
    if (png_pred) {
        ctx.png_wave_row = (uint8_t *)malloc(row_bytes);
        ctx.png_res_buf[0] = (uint8_t *)malloc(row_bytes);
        ctx.png_res_buf[1] = (uint8_t *)malloc(row_bytes);
        if (!ctx.png_wave_row || !ctx.png_res_buf[0] || !ctx.png_res_buf[1]) goto oom;
    }

    /* Vertical pre-accumulation pays off when several source rows land on each destination row */
    if (single_row_accum && info->cs_type == BP_CS_RGB && info->comps == 3 && span_s &&
        fabs(ctm.d) * 2.0 <= (double)info->img_h) {
        int lo = INT32_MAX, hi = 0;
        for (int dx = 0; dx < dst_w; dx++) {
            if (span_s[dx] < span_e[dx]) {
                if (span_s[dx] < lo) lo = span_s[dx];
                if (span_e[dx] > hi) hi = span_e[dx];
            }
        }
        size_t vbytes = (hi > lo) ? (size_t)(hi - lo) * 3u * sizeof(uint16_t) : 0u;
        size_t vacc_cap = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 128u * 1024u * 1024u)
                        ? (96u * 1024u) : (512u * 1024u);
        if (vbytes > 0 && vbytes <= vacc_cap) {
            bool ok = true;
            for (int t = 0; t < nthreads; t++) {
                ctx.thread_vacc[t] = (uint16_t *)calloc(vbytes, 1);
                ctx.thread_vrows[t] = 0;
                if (!ctx.thread_vacc[t]) ok = false;
            }
            ctx.vx0 = lo;
            ctx.vx1 = hi;
            ctx.use_vacc = ok;
        }
    }

    /* Always prefer pread when fd is available: pf_ring_run streams through
     * reusable per-slot buffers (~110 MiB RSS instead of faulting a multi-GB
     * mmap across 8 threads on Darwin/Linux VM locks). */
    bool use_pread = (doc->owns_mmap && doc->fd >= 0);
#ifdef POSIX_FADV_SEQUENTIAL
    if (use_pread && src_len > 1024u * 1024u) {
        (void)posix_fadvise(doc->fd, (off_t)off, (off_t)src_len, POSIX_FADV_SEQUENTIAL);
    }
#endif
#if defined(POSIX_MADV_SEQUENTIAL) && !defined(_WIN32)
    if (!use_pread && doc->owns_mmap && doc->data && src_len > 1024u * 1024u) {
        (void)posix_madvise((void *)(doc->data + off), src_len, POSIX_MADV_SEQUENTIAL);
    }
#endif

    size_t par_chunk = 512u * 1024u;
    if (src_len >= 64u * 1024u * 1024u &&
        (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes >= (size_t)2u * 1024u * 1024u * 1024u)) {
        if (src_len >= 256u * 1024u * 1024u && nthreads <= 8 &&
            (doc->mem_budget_bytes == 0 || doc->mem_budget_bytes >= (size_t)2u * 1024u * 1024u * 1024u)) {
            par_chunk = 4096u * 1024u;
        } else {
            par_chunk = (nthreads <= 8) ? (2048u * 1024u) : (1024u * 1024u);
        }
    }

    bp_par_flate_opts pf_opts = {
        .src = use_pread ? NULL : (doc->data + off),
        .fd = doc->fd,
        .file_off = off,
        .src_len = src_len,
        .use_pread = use_pread,
        .work_steal = true,
        .num_threads = nthreads,
        .chunk_comp_bytes = par_chunk,
        .stream_slice_align = enc_row_bytes,
        .on_chunk = bp_par_on_chunk,
        .on_wave = (single_row_accum || upscaled_axis || png_pred) ? bp_par_on_wave : NULL,
        .ctx = &ctx
    };

    uint64_t total_out = 0;
    int rc = bp_par_flate_run(&pf_opts, &total_out);
    if (png_pred) bp_par_png_resolve_wave(&ctx);
    bp_par_flush_all_threads(&ctx);

    if (rc == 0) {
        if (single_row_accum) {
            if (ctm.d < 0.0) {
                for (int dy = ctx.composited_lo; dy < dst_h; dy++) {
                    bp_par_release_dy_row(&ctx, dy);
                }
            } else {
                for (int dy = ctx.composited_hi; dy >= 0; dy--) {
                    bp_par_release_dy_row(&ctx, dy);
                }
            }
        } else if (!upscaled_axis) {
            for (int dy = 0; dy < dst_h; dy++) {
                bp_composite_accum_row(surf, dy0 + dy, dx0, dst_w,
                                       ctx.accum + (size_t)dy * (size_t)dst_w * 4u,
                                       info, alpha, bm, ctx.apply_decode);
            }
        }
    }

    for (int t = 0; t < nthreads; t++) {
        free(ctx.thread_row_acc[t]);
        free(ctx.thread_vacc[t]);
        free(ctx.png_tbuf[t][0]);
        free(ctx.png_tbuf[t][1]);
    }
    free(ctx.png_wave_row);
    free(ctx.png_res_buf[0]);
    free(ctx.png_res_buf[1]);
    for (int i = 0; i < ctx.png_pend_len; i++) free(ctx.png_pend[i].enc);
    free(ctx.png_pend);
    for (int i = 0; i < ctx.png_tails_len; i++) free(ctx.png_tails[i].enc);
    free(ctx.png_tails);
    if (ctx.dy_rows) {
        for (int dy = 0; dy < dst_h; dy++) free(ctx.dy_rows[dy]);
        free(ctx.dy_rows);
    }
    for (int i = 0; i < ctx.free_count; i++) free(ctx.free_rows[i]);
    free(ctx.free_rows);
    free(ctx.accum);
    for (int i = 0; i < ctx.frag_cap; i++) free(ctx.frags[i].buf);
    free(ctx.frags);
    for (int i = 0; i < ctx.frag_free_count; i++) free(ctx.frag_free[i]);
    free(ctx.frag_free);
    free(span_s);
    free(span_e);
    pthread_mutex_destroy(&ctx.acc_mu);
    pthread_mutex_destroy(&ctx.frag_mu);
    for (int i = 0; i < 64; i++) pthread_mutex_destroy(&ctx.row_mu[i]);
    return rc;

oom:
    for (int t = 0; t < nthreads; t++) {
        free(ctx.thread_row_acc[t]);
        free(ctx.thread_vacc[t]);
        free(ctx.png_tbuf[t][0]);
        free(ctx.png_tbuf[t][1]);
    }
    free(ctx.png_wave_row);
    free(ctx.png_res_buf[0]);
    free(ctx.png_res_buf[1]);
    for (int i = 0; i < ctx.png_pend_len; i++) free(ctx.png_pend[i].enc);
    free(ctx.png_pend);
    for (int i = 0; i < ctx.png_tails_len; i++) free(ctx.png_tails[i].enc);
    free(ctx.png_tails);
    free(ctx.dy_rows);
    free(ctx.accum);
    free(span_s);
    free(span_e);
    pthread_mutex_destroy(&ctx.acc_mu);
    pthread_mutex_destroy(&ctx.frag_mu);
    for (int i = 0; i < 64; i++) pthread_mutex_destroy(&ctx.row_mu[i]);
    return -1;
}

static int bp_render_giant_streaming(bp_doc *doc, const bp_val *img_stm, const bp_image_info *info,
                                     bp_mat ctm, float alpha, bp_blend_mode bm,
                                     bp_surface *surf, int dx0, int dy0, int dx1, int dy1,
                                     int num_threads, bp_icc_transform *icc, bool icc_active) {
    size_t off = img_stm->u.stream.data_off;
    size_t src_len = img_stm->u.stream.data_len;
    if (off > doc->data_len || src_len > doc->data_len - off) return -1;

    if (!icc_active && info->is_flate &&
        (info->predictor <= 1 || (info->predictor >= 10 && info->predictor <= 15 && info->bpc == 8)) &&
        src_len >= 16u * 1024u * 1024u && num_threads >= 2) {
        int prc = bp_render_giant_par_flate(doc, off, src_len, info, ctm, alpha, bm,
                                            surf, dx0, dy0, dx1, dy1, num_threads);
        if (prc == 0) return 0;
        if (prc < 0) return -1;
        /* prc == 1: unsupported stream variant -> clean fallback to single-thread zng_inflate */
    }

    int dst_w = dx1 - dx0;
    int dst_h = dy1 - dy0;
    size_t row_bytes = (size_t)info->img_w * (size_t)info->comps;

    /* Geometry classification for O(1) span lookup */
    bool axis_aligned = (fabs(ctm.b) < 1e-6 && fabs(ctm.c) < 1e-6 &&
                         fabs(ctm.a) > 1e-9 && fabs(ctm.d) > 1e-9);
    bool transposed   = (!axis_aligned && fabs(ctm.a) < 1e-6 && fabs(ctm.d) < 1e-6 &&
                         fabs(ctm.b) > 1e-9 && fabs(ctm.c) > 1e-9);
    bool single_row_accum = (axis_aligned && fabs(ctm.d) <= (double)info->img_h);

    uint64_t *accum = NULL;
    uint64_t *row_acc_buf = NULL;
    if (single_row_accum) {
        row_acc_buf = (uint64_t *)calloc((size_t)dst_w * 4u, sizeof(uint64_t));
        if (!row_acc_buf) return -1;
    } else {
        size_t accum_pixels = (size_t)dst_w * (size_t)dst_h;
        accum = (uint64_t *)calloc(accum_pixels * 4u, sizeof(uint64_t));
        if (!accum) return -1;
    }

    /* ICCBased giant images transform each decoded source row with LCMS
     * before accumulation; the ring still streams raw samples row by row. */
    uint8_t icc_lut[4][256];
    bool icc_decode_identity = true;
    uint8_t *icc_conv = NULL;
    if (icc_active) {
        bp_icc_build_decode_lut(info, icc_lut, &icc_decode_identity);
        icc_conv = (uint8_t *)malloc((size_t)info->img_w * 3u);
        if (!icc_conv) { free(accum); free(row_acc_buf); return -1; }
    }

    /* Chunked ring sizing: ultra-tight <= 32 MiB uses <= 1 MiB; tight <= 128 MiB uses <= 2 MiB; normal <= 8 MiB */
    bool ultra_tight = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 32u * 1024u * 1024u);
    bool tight_mem = (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 128u * 1024u * 1024u);
    size_t target_slot_bytes = ultra_tight ? (256u * 1024u) : (tight_mem ? (512u * 1024u) : (1024u * 1024u));
    size_t max_ring_bytes = ultra_tight ? (1u * 1024u * 1024u) : (tight_mem ? (2u * 1024u * 1024u) : (8u * 1024u * 1024u));
    int64_t chunk_rows = (int64_t)(target_slot_bytes / row_bytes);
    if (chunk_rows < 1) chunk_rows = 1;
    if (chunk_rows > 512) chunk_rows = 512;
    if (chunk_rows > info->img_h) chunk_rows = info->img_h;
    size_t slot_bytes = (size_t)chunk_rows * row_bytes;

    int num_slots = ultra_tight ? 2 : (tight_mem ? 3 : BP_MAX_RING_SLOTS);
    while (num_slots > 2 && (size_t)num_slots * slot_bytes > max_ring_bytes) {
        num_slots--;
    }

    bp_row_ring ring;
    memset(&ring, 0, sizeof(ring));
    ring.num_slots = num_slots;
    ring.chunk_rows = chunk_rows;
    ring.row_bytes = row_bytes;
    ring.total_rows = info->img_h;
    pthread_mutex_init(&ring.mu, NULL);
    pthread_cond_init(&ring.can_push, NULL);
    pthread_cond_init(&ring.can_pop, NULL);

    uint8_t *ring_mem = (uint8_t *)malloc((size_t)num_slots * slot_bytes);
    if (!ring_mem) {
        free(icc_conv); free(accum); free(row_acc_buf);
        pthread_mutex_destroy(&ring.mu);
        pthread_cond_destroy(&ring.can_push);
        pthread_cond_destroy(&ring.can_pop);
        return -1;
    }
    for (int i = 0; i < num_slots; i++) {
        ring.slots[i].data = ring_mem + (size_t)i * slot_bytes;
    }

    int *span_s = NULL, *span_e = NULL;
    if (axis_aligned) {
        span_s = (int *)malloc((size_t)dst_w * sizeof(int));
        span_e = (int *)malloc((size_t)dst_w * sizeof(int));
        if (!span_s || !span_e) {
            free(icc_conv); free(span_s); free(span_e); free(ring_mem); free(accum); free(row_acc_buf);
            pthread_mutex_destroy(&ring.mu);
            pthread_cond_destroy(&ring.can_push);
            pthread_cond_destroy(&ring.can_pop);
            return -1;
        }
        bp_compute_axis_spans(info->img_w, ctm.a, ctm.e, dx0, dst_w, span_s, span_e);
    } else if (transposed) {
        span_s = (int *)malloc((size_t)dst_h * sizeof(int));
        span_e = (int *)malloc((size_t)dst_h * sizeof(int));
        if (!span_s || !span_e) {
            free(span_s); free(span_e); free(ring_mem); free(accum); free(row_acc_buf);
            pthread_mutex_destroy(&ring.mu);
            pthread_cond_destroy(&ring.can_push);
            pthread_cond_destroy(&ring.can_pop);
            return -1;
        }
        bp_compute_axis_spans(info->img_w, ctm.b, ctm.f, dy0, dst_h, span_s, span_e);
    }

    bool use_pread = (doc->owns_mmap && doc->fd >= 0);
#ifdef POSIX_FADV_SEQUENTIAL
    if (use_pread && src_len > 1024u * 1024u) {
        (void)posix_fadvise(doc->fd, (off_t)off, (off_t)src_len, POSIX_FADV_SEQUENTIAL);
    }
#endif

    bp_producer_args pargs = {
        .ring = &ring,
        .src = use_pread ? NULL : (doc->data + off),
        .fd = doc->fd,
        .file_off = off,
        .src_len = src_len,
        .use_pread = use_pread,
        .is_flate = info->is_flate,
        .predictor = info->predictor,
        .comps = info->comps
    };

    pthread_t prod_tid;
    if (pthread_create(&prod_tid, NULL, bp_stream_producer_thread, &pargs) != 0) {
        free(icc_conv); free(span_s); free(span_e); free(ring_mem); free(accum); free(row_acc_buf);
        pthread_mutex_destroy(&ring.mu);
        pthread_cond_destroy(&ring.can_push);
        pthread_cond_destroy(&ring.can_pop);
        return -1;
    }

    bp_image_info acc_info;
    const bp_image_info *rinfo = info;
    if (icc_active) {
        acc_info = *info;
        acc_info.cs_type = BP_CS_RGB;
        acc_info.base_cs = BP_CS_RGB;
        acc_info.comps = 3;
        acc_info.bpc = 8;
        for (int c = 0; c < 4; c++) { acc_info.dmin[c] = 0.0; acc_info.dmax[c] = 1.0; }
        acc_info.is_default_decode = true;
        acc_info.is_icc = false;
        rinfo = &acc_info;
    }
    bool apply_decode = (!icc_active && !info->is_default_decode &&
                         (info->cs_type == BP_CS_RGB || info->cs_type == BP_CS_GRAY));
    int cur_dy = -1;
    bool row_has_data = false;
    int64_t r = 0;

    /* Consumer loop on calling thread */
    for (;;) {
        pthread_mutex_lock(&ring.mu);
        while (ring.tail == ring.head && !ring.producer_done) {
            pthread_cond_wait(&ring.can_pop, &ring.mu);
        }
        int64_t avail_tail = ring.tail;
        int64_t avail_head = ring.head;
        bool done = ring.producer_done;
        pthread_mutex_unlock(&ring.mu);

        if (avail_tail == avail_head) {
            if (done) break;
            continue;
        }

        for (int64_t c = avail_tail; c < avail_head; c++) {
            const bp_chunk_slot *slot = &ring.slots[c % num_slots];
            int64_t slot_rows = slot->row_count;

            for (int64_t sr_idx = 0; sr_idx < slot_rows; sr_idx++, r++) {
                uint8_t *raw_row = slot->data + (size_t)sr_idx * row_bytes;
                const uint8_t *row_ptr = raw_row;
                if (icc_active) {
                    size_t np = (size_t)info->img_w;
                    if (!icc_decode_identity) {
                        for (size_t px = 0; px < np; px++) {
                            uint8_t *sp = raw_row + px * (size_t)info->comps;
                            for (int c = 0; c < info->comps; c++) sp[c] = icc_lut[c][sp[c]];
                        }
                    }
                    if (bp_icc_apply(icc, raw_row, np, icc_conv, np * 3u) != BP_ICC_OK) {
                        /* Apply failure after a successful open: keep rendering
                         * with the legacy Device conversion for this row. */
                        for (size_t px = 0; px < np; px++) {
                            uint8_t *d = icc_conv + px * 3u;
                            if (info->comps == 1) {
                                d[0] = d[1] = d[2] = raw_row[px];
                            } else if (info->comps == 3) {
                                d[0] = raw_row[px * 3u]; d[1] = raw_row[px * 3u + 1u];
                                d[2] = raw_row[px * 3u + 2u];
                            } else {
                                const uint8_t *p = raw_row + px * 4u;
                                uint32_t ik = 255u - p[3];
                                d[0] = (uint8_t)(((255u - p[0]) * ik + 127u) / 255u);
                                d[1] = (uint8_t)(((255u - p[1]) * ik + 127u) / 255u);
                                d[2] = (uint8_t)(((255u - p[2]) * ik + 127u) / 255u);
                            }
                        }
                    }
                    row_ptr = icc_conv;
                }
                double v = 1.0 - ((double)r + 0.5) / (double)info->img_h;

                if (single_row_accum) {
                    double py = ctm.d * v + ctm.f;
                    int dy = (int)floor(py) - dy0;
                    if (dy != cur_dy) {
                        if (cur_dy >= 0 && row_has_data) {
                            bp_composite_accum_row(surf, dy0 + cur_dy, dx0, dst_w, row_acc_buf,
                                                   rinfo, alpha, bm, apply_decode);
                            memset(row_acc_buf, 0, (size_t)dst_w * 4u * sizeof(uint64_t));
                            row_has_data = false;
                        }
                        cur_dy = (dy >= 0 && dy < dst_h) ? dy : -1;
                    }
                    if (cur_dy >= 0) {
                        row_has_data = true;
                        for (int dx = 0; dx < dst_w; dx++) {
                            int sx0 = span_s[dx];
                            int sx1 = span_e[dx];
                            if (sx0 < sx1) {
                                bp_accum_span_rgb(row_ptr, sx0, sx1, row_acc_buf + (size_t)dx * 4u,
                                                  rinfo->cs_type, rinfo->palette);
                            }
                        }
                    }
                } else if (axis_aligned) {
                    double py = ctm.d * v + ctm.f;
                    int dy = (int)floor(py) - dy0;
                    if (dy >= 0 && dy < dst_h) {
                        uint64_t *row_acc = accum + (size_t)dy * (size_t)dst_w * 4u;
                        for (int dx = 0; dx < dst_w; dx++) {
                            int sx0 = span_s[dx];
                            int sx1 = span_e[dx];
                            if (sx0 < sx1) {
                                bp_accum_span_rgb(row_ptr, sx0, sx1, row_acc + (size_t)dx * 4u,
                                                  rinfo->cs_type, rinfo->palette);
                            }
                        }
                        /* Handle Y upscaling if single source row spans multiple dest rows */
                        if (fabs(ctm.d) > (double)info->img_h) {
                            double v_top = 1.0 - (double)r / (double)info->img_h;
                            double v_bot = 1.0 - (double)(r + 1) / (double)info->img_h;
                            double y_a = ctm.d * v_top + ctm.f;
                            double y_b = ctm.d * v_bot + ctm.f;
                            int y_lo = (int)floor(y_a < y_b ? y_a : y_b) - dy0;
                            int y_hi = (int)ceil(y_a > y_b ? y_a : y_b) - dy0;
                            if (y_lo < 0) y_lo = 0;
                            if (y_hi > dst_h) y_hi = dst_h;
                            for (int ey = y_lo; ey < y_hi; ey++) {
                                if (ey == dy) continue;
                                uint64_t *erow = accum + (size_t)ey * (size_t)dst_w * 4u;
                                for (int dx = 0; dx < dst_w; dx++) {
                                    if (erow[(size_t)dx * 4u + 3u] == 0 && row_acc[(size_t)dx * 4u + 3u] > 0) {
                                        erow[(size_t)dx * 4u + 0] = row_acc[(size_t)dx * 4u + 0];
                                        erow[(size_t)dx * 4u + 1] = row_acc[(size_t)dx * 4u + 1];
                                        erow[(size_t)dx * 4u + 2] = row_acc[(size_t)dx * 4u + 2];
                                        erow[(size_t)dx * 4u + 3] = row_acc[(size_t)dx * 4u + 3];
                                    }
                                }
                            }
                        }
                    }
                } else if (transposed) {
                    double px = ctm.c * v + ctm.e;
                    int dx = (int)floor(px) - dx0;
                    if (dx >= 0 && dx < dst_w) {
                        for (int dy = 0; dy < dst_h; dy++) {
                            int sx0 = span_s[dy];
                            int sx1 = span_e[dy];
                            if (sx0 < sx1) {
                                uint64_t *cell = accum + ((size_t)dy * (size_t)dst_w + (size_t)dx) * 4u;
                                bp_accum_span_rgb(row_ptr, sx0, sx1, cell,
                                                  rinfo->cs_type, rinfo->palette);
                            }
                        }
                    }
                } else {
                    /* General affine CTM */
                    double px = ctm.c * v + ctm.e;
                    double py = ctm.d * v + ctm.f;
                    double dpx = ctm.a / (double)info->img_w;
                    double dpy = ctm.b / (double)info->img_w;
                    px += 0.5 * dpx;
                    py += 0.5 * dpy;
                    int64_t w = info->img_w;
                    for (int64_t col = 0; col < w; col++) {
                        int dx = (int)floor(px) - dx0;
                        int dy = (int)floor(py) - dy0;
                        if ((unsigned)dx < (unsigned)dst_w && (unsigned)dy < (unsigned)dst_h) {
                            uint64_t *cell = accum + ((size_t)dy * (size_t)dst_w + (size_t)dx) * 4u;
                            if (rinfo->cs_type == BP_CS_RGB) {
                                const uint8_t *p = row_ptr + (size_t)col * 3u;
                                cell[0] += p[0]; cell[1] += p[1]; cell[2] += p[2]; cell[3] += 1;
                            } else if (rinfo->cs_type == BP_CS_GRAY) {
                                uint64_t g = row_ptr[col];
                                cell[0] += g; cell[1] += g; cell[2] += g; cell[3] += 1;
                            } else if (rinfo->cs_type == BP_CS_CMYK) {
                                const uint8_t *p = row_ptr + (size_t)col * 4u;
                                float rr, gg, bb;
                                bp_cmyk_to_rgb((float)p[0] / 255.0f, (float)p[1] / 255.0f,
                                               (float)p[2] / 255.0f, (float)p[3] / 255.0f, &rr, &gg, &bb);
                                cell[0] += (uint64_t)(rr * 255.0f + 0.5f);
                                cell[1] += (uint64_t)(gg * 255.0f + 0.5f);
                                cell[2] += (uint64_t)(bb * 255.0f + 0.5f);
                                cell[3] += 1;
                            } else if (rinfo->cs_type == BP_CS_INDEXED) {
                                const uint8_t *rgb = rinfo->palette + (size_t)row_ptr[col] * 3u;
                                cell[0] += rgb[0]; cell[1] += rgb[1]; cell[2] += rgb[2]; cell[3] += 1;
                            }
                        }
                        px += dpx;
                        py += dpy;
                    }
                }
            }
        }

        pthread_mutex_lock(&ring.mu);
        bool was_full = (ring.head - ring.tail) >= num_slots;
        ring.tail = avail_head;
        if (was_full) pthread_cond_signal(&ring.can_push);
        pthread_mutex_unlock(&ring.mu);
    }

    pthread_join(prod_tid, NULL);
    int prod_err = ring.error;

    free(icc_conv);
    free(span_s);
    free(span_e);
    free(ring_mem);
    pthread_mutex_destroy(&ring.mu);
    pthread_cond_destroy(&ring.can_push);
    pthread_cond_destroy(&ring.can_pop);

    if (prod_err != 0) {
        free(accum);
        free(row_acc_buf);
        return -1;
    }

    if (single_row_accum) {
        if (cur_dy >= 0 && row_has_data) {
            bp_composite_accum_row(surf, dy0 + cur_dy, dx0, dst_w, row_acc_buf,
                                   rinfo, alpha, bm, apply_decode);
        }
        free(row_acc_buf);
    } else {
        for (int dy = 0; dy < dst_h; dy++) {
            bp_composite_accum_row(surf, dy0 + dy, dx0, dst_w,
                                   accum + (size_t)dy * (size_t)dst_w * 4u,
                                   rinfo, alpha, bm, apply_decode);
        }
        free(accum);
    }
    return 0;
}

/* ==================== Normal-Sized Image Sampling & Rendering ==================== */

static inline void bp_sample_decoded_pixel(const uint8_t *raw, size_t raw_len, size_t row_bytes,
                                           const bp_image_info *info, int64_t ix, int64_t iy,
                                           float *out_r, float *out_g, float *out_b, float *out_a) {
    if (ix < 0) ix = 0;
    if (ix >= info->img_w) ix = info->img_w - 1;
    if (iy < 0) iy = 0;
    if (iy >= info->img_h) iy = info->img_h - 1;

    size_t row_off = (size_t)iy * row_bytes;
    if (row_off >= raw_len) {
        *out_r = *out_g = *out_b = *out_a = 0.0f;
        return;
    }
    const uint8_t *row = raw + row_off;
    size_t row_avail = raw_len - row_off;

    double vals[4] = {0.0, 0.0, 0.0, 0.0};
    int comps = info->comps;
    int bpc = info->bpc;
    double max_sample = (double)((1u << bpc) - 1u);

    if (bpc == 8) {
        size_t p = (size_t)ix * (size_t)comps;
        for (int c = 0; c < comps && c < 4; c++) {
            double s = (p + (size_t)c < row_avail) ? (double)row[p + (size_t)c] : 0.0;
            vals[c] = info->dmin[c] + (s / 255.0) * (info->dmax[c] - info->dmin[c]);
        }
    } else if (bpc == 16) {
        size_t p = (size_t)ix * (size_t)comps * 2u;
        for (int c = 0; c < comps && c < 4; c++) {
            double s = 0.0;
            if (p + (size_t)c * 2u + 1u < row_avail) {
                uint16_t v = ((uint16_t)row[p + (size_t)c * 2u] << 8) | row[p + (size_t)c * 2u + 1u];
                s = (double)v;
            }
            vals[c] = info->dmin[c] + (s / 65535.0) * (info->dmax[c] - info->dmin[c]);
        }
    } else {
        int ppb = 8 / bpc;
        uint8_t mask = (uint8_t)((1u << bpc) - 1u);
        size_t base_s = (size_t)ix * (size_t)comps;
        for (int c = 0; c < comps && c < 4; c++) {
            size_t si = base_s + (size_t)c;
            size_t bi = si / (size_t)ppb;
            double s = 0.0;
            if (bi < row_avail) {
                int shift = (ppb - 1 - (int)(si % (size_t)ppb)) * bpc;
                s = (double)((row[bi] >> shift) & mask);
            }
            vals[c] = info->dmin[c] + (s / max_sample) * (info->dmax[c] - info->dmin[c]);
        }
    }

    if (info->is_mask) {
        *out_r = 0.0f;
        *out_g = 0.0f;
        *out_b = 0.0f;
        *out_a = 1.0f - bp_clampf((float)vals[0], 0.0f, 1.0f);
        return;
    }

    *out_a = 1.0f;
    switch (info->cs_type) {
        case BP_CS_GRAY:
            *out_r = *out_g = *out_b = bp_clampf((float)vals[0], 0.0f, 1.0f);
            break;
        case BP_CS_RGB:
            *out_r = bp_clampf((float)vals[0], 0.0f, 1.0f);
            *out_g = bp_clampf((float)vals[1], 0.0f, 1.0f);
            *out_b = bp_clampf((float)vals[2], 0.0f, 1.0f);
            break;
        case BP_CS_CMYK:
            bp_cmyk_to_rgb(bp_clampf((float)vals[0], 0.0f, 1.0f),
                           bp_clampf((float)vals[1], 0.0f, 1.0f),
                           bp_clampf((float)vals[2], 0.0f, 1.0f),
                           bp_clampf((float)vals[3], 0.0f, 1.0f),
                           out_r, out_g, out_b);
            break;
        case BP_CS_LAB:
            bp_lab_to_rgb((float)vals[0], (float)vals[1], (float)vals[2], out_r, out_g, out_b);
            break;
        case BP_CS_CALRGB: {
            double ca = vals[0] < 0.0 ? 0.0 : (vals[0] > 1.0 ? 1.0 : vals[0]);
            double cb = vals[1] < 0.0 ? 0.0 : (vals[1] > 1.0 ? 1.0 : vals[1]);
            double cc = vals[2] < 0.0 ? 0.0 : (vals[2] > 1.0 ? 1.0 : vals[2]);
            double ag = (info->cal_gamma[0] == 1.0) ? ca : pow(ca, info->cal_gamma[0]);
            double bg = (info->cal_gamma[1] == 1.0) ? cb : pow(cb, info->cal_gamma[1]);
            double cg = (info->cal_gamma[2] == 1.0) ? cc : pow(cc, info->cal_gamma[2]);
            const double *m = info->cal_mat;
            double X = m[0] * ag + m[3] * bg + m[6] * cg;
            double Y = m[1] * ag + m[4] * bg + m[7] * cg;
            double Z = m[2] * ag + m[5] * bg + m[8] * cg;
            X *= 0.9505 / info->cal_wp[0];
            Y *= 1.0000 / info->cal_wp[1];
            Z *= 1.0890 / info->cal_wp[2];
            double rl =  3.2406 * X - 1.5372 * Y - 0.4986 * Z;
            double gl = -0.9689 * X + 1.8758 * Y + 0.0415 * Z;
            double bl =  0.0557 * X - 0.2040 * Y + 1.0570 * Z;
            *out_r = bp_clampf(rl <= 0.0031308 ? (float)(12.92 * rl) : (float)(1.055 * pow(rl > 0 ? rl : 0, 1.0 / 2.4) - 0.055), 0.0f, 1.0f);
            *out_g = bp_clampf(gl <= 0.0031308 ? (float)(12.92 * gl) : (float)(1.055 * pow(gl > 0 ? gl : 0, 1.0 / 2.4) - 0.055), 0.0f, 1.0f);
            *out_b = bp_clampf(bl <= 0.0031308 ? (float)(12.92 * bl) : (float)(1.055 * pow(bl > 0 ? bl : 0, 1.0 / 2.4) - 0.055), 0.0f, 1.0f);
            break;
        }
        case BP_CS_INDEXED: {
            int idx = (int)floor(vals[0] + 0.5);
            if (idx < 0) idx = 0;
            if (idx > info->hival) idx = info->hival;
            const uint8_t *rgb = info->palette + (size_t)idx * 3u;
            *out_r = rgb[0] / 255.0f;
            *out_g = rgb[1] / 255.0f;
            *out_b = rgb[2] / 255.0f;
            break;
        }
    }
}

/* Decoded image XObject soft mask (/SMask) or stencil mask (/Mask stream). */
typedef struct bp_image_mask {
    uint8_t *raw;
    size_t raw_len;
    size_t row_bytes;
    bp_image_info info;
    bool free_stbi;
    bool stencil;      /* true for an /ImageMask stencil: alpha = 1 - sample */
} bp_image_mask;

static void bp_free_image_mask(bp_image_mask *mask) {
    if (!mask || !mask->raw) return;
    if (mask->free_stbi) stbi_image_free(mask->raw);
    else free(mask->raw);
    mask->raw = NULL;
}

/* Decode and normalize an image mask stream. Returns false (leaving the mask
 * empty) if the stream is missing, malformed or undecodable, in which case
 * the image is rendered unmasked. */
static bool bp_load_image_mask(bp_doc *doc, bp_arena *arena, const bp_val *mask_stm,
                               bool stencil, bp_image_mask *mask) {
    memset(mask, 0, sizeof(*mask));
    if (!mask_stm || mask_stm->type != BP_VAL_STREAM) return false;
    bp_image_info mi;
    if (!bp_parse_image_info(doc, arena, mask_stm, &mi)) return false;
    bool use_stencil = stencil && mi.is_mask;

    size_t dlen = 0;
    int jpx_comps = 0;
    uint8_t *dec = bp_decode_stream_depth(doc, arena, mask_stm, &dlen, 0, &jpx_comps, 0, NULL, NULL);
    if (!dec) return false;

    uint8_t *pixels = dec;
    bool free_stbi = false;

    if (mi.is_dct) {
        int jw = 0, jh = 0, jch = 0;
        stbi_uc *gray = stbi_load_from_memory(dec, (int)dlen, &jw, &jh, &jch, 1);
        free(dec);
        if (!gray || jw <= 0 || jh <= 0) {
            if (gray) stbi_image_free(gray);
            return false;
        }
        mi.img_w = jw;
        mi.img_h = jh;
        mi.bpc = 8;
        mi.comps = 1;
        pixels = gray;
        dlen = (size_t)jw * (size_t)jh;
        free_stbi = true;
    } else if (mi.is_jpx) {
        if (jpx_comps <= 0 || jpx_comps > 4) {
            free(pixels);
            return false;
        }
        mi.bpc = 8;
        mi.comps = jpx_comps;
    } else if (!use_stencil && (mi.cs_missing || mi.is_mask || mi.is_fax || mi.is_jbig2)) {
        /* Soft masks are single-component DeviceGray images. */
        mi.comps = 1;
    }

    if (!use_stencil) {
        mi.is_mask = false;
        mi.cs_type = BP_CS_GRAY;
    }
    bp_image_set_decode(doc, arena, mask_stm->u.stream.dict, &mi);

    mask->raw = pixels;
    mask->raw_len = dlen;
    mask->row_bytes = ((size_t)mi.img_w * (size_t)mi.comps * (size_t)mi.bpc + 7u) / 8u;
    mask->info = mi;
    mask->free_stbi = free_stbi;
    mask->stencil = use_stencil;
    return true;
}

static inline float bp_smask_alpha_uv(const bp_image_mask *mask,
                                      double u, double v,
                                      double mstep_x, double mstep_y) {
    if (!mask || !mask->raw || !mask->info.img_w || !mask->info.img_h) return 1.0f;
    int64_t mw = mask->info.img_w;
    int64_t mh = mask->info.img_h;
    double sx = u * (double)mw;
    double sy = (1.0 - v) * (double)mh;
    if (mstep_x > 1.5 || mstep_y > 1.5) {
        int64_t x0 = (int64_t)floor(sx - 0.5 * mstep_x);
        int64_t x1 = (int64_t)ceil(sx + 0.5 * mstep_x);
        int64_t y0 = (int64_t)floor(sy - 0.5 * mstep_y);
        int64_t y1 = (int64_t)ceil(sy + 0.5 * mstep_y);
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > mw) x1 = mw;
        if (y1 > mh) y1 = mh;
        if (x0 >= x1) x1 = (x0 + 1 <= mw) ? x0 + 1 : x0;
        if (y0 >= y1) y1 = (y0 + 1 <= mh) ? y0 + 1 : y0;
        int64_t stx = (x1 - x0 > 8) ? (x1 - x0) / 8 : 1;
        int64_t sty = (y1 - y0 > 8) ? (y1 - y0) / 8 : 1;
        float sum = 0.0f;
        int cnt = 0;
        for (int64_t my = y0; my < y1; my += sty) {
            for (int64_t mx = x0; mx < x1; mx += stx) {
                float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
                bp_sample_decoded_pixel(mask->raw, mask->raw_len, mask->row_bytes,
                                        &mask->info, mx, my, &r, &g, &b, &a);
                sum += bp_clampf(mask->stencil ? a : r, 0.0f, 1.0f);
                cnt++;
            }
        }
        return cnt > 0 ? (sum / (float)cnt) : 0.0f;
    }
    int64_t mx = (int64_t)floor(sx);
    int64_t my = (int64_t)floor(sy);
    if (mx < 0) mx = 0; else if (mx >= mw) mx = mw - 1;
    if (my < 0) my = 0; else if (my >= mh) my = mh - 1;
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
    bp_sample_decoded_pixel(mask->raw, mask->raw_len, mask->row_bytes,
                            &mask->info, mx, my, &r, &g, &b, &a);
    return bp_clampf(mask->stencil ? a : r, 0.0f, 1.0f);
}

static inline float bp_smask_alpha(const bp_image_mask *mask,
                                   int64_t main_w, int64_t main_h,
                                   int64_t ix, int64_t iy) {
    if (!mask || !mask->raw || !mask->info.img_w || !mask->info.img_h) return 1.0f;
    if (main_w <= 0 || main_h <= 0) return 1.0f;
    if (ix < 0) ix = 0;
    else if (ix >= main_w) ix = main_w - 1;
    if (iy < 0) iy = 0;
    else if (iy >= main_h) iy = main_h - 1;
    int64_t mx = ix, my = iy;
    if (mask->info.img_w != main_w) {
        mx = (int64_t)floor(((double)ix + 0.5) * (double)mask->info.img_w / (double)main_w);
    }
    if (mask->info.img_h != main_h) {
        my = (int64_t)floor(((double)iy + 0.5) * (double)mask->info.img_h / (double)main_h);
    }
    if (!mask->stencil && mask->info.bpc == 8 && mask->info.comps == 1 &&
        mask->info.cs_type == BP_CS_GRAY && !mask->info.is_mask &&
        mask->info.dmin[0] == 0.0 && mask->info.dmax[0] == 1.0) {
        /* Direct 8-bit gray soft mask with identity /Decode: skip the generic
         * sample decoder's range mapping and colour switch for every tap. */
        size_t row_off = (size_t)my * mask->row_bytes;
        if (row_off >= mask->raw_len) return 0.0f;
        size_t p = (size_t)mx;
        double v = (p < mask->raw_len - row_off) ? (double)mask->raw[row_off + p] : 0.0;
        float r = bp_clampf((float)(v / 255.0), 0.0f, 1.0f);
        return bp_clampf(r, 0.0f, 1.0f);
    }
    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;
    bp_sample_decoded_pixel(mask->raw, mask->raw_len, mask->row_bytes, &mask->info,
                            mx, my, &r, &g, &b, &a);
    return bp_clampf(mask->stencil ? a : r, 0.0f, 1.0f);
}

/* True when the source sample at (ix, iy) matches a colour-key /Mask array.
 * Ranges are compared with raw component sample values (before /Decode and
 * colour conversion), as PDF colour key masking requires. */
static inline bool bp_colorkey_masked(const uint8_t *raw, size_t raw_len, size_t row_bytes,
                                      const bp_image_info *info, const double *ranges,
                                      int64_t ix, int64_t iy) {
    if (!ranges || !raw || info->comps <= 0 || info->comps > 4) return false;
    if (ix < 0) ix = 0;
    else if (ix >= info->img_w) ix = info->img_w - 1;
    if (iy < 0) iy = 0;
    else if (iy >= info->img_h) iy = info->img_h - 1;
    size_t row_off = (size_t)iy * row_bytes;
    if (row_off >= raw_len) return false;
    const uint8_t *row = raw + row_off;
    size_t row_avail = raw_len - row_off;
    int comps = info->comps;
    int bpc = info->bpc;
    if (bpc == 8) {
        size_t p = (size_t)ix * (size_t)comps;
        for (int c = 0; c < comps; c++) {
            double v = (p + (size_t)c < row_avail) ? (double)row[p + (size_t)c] : 0.0;
            if (v < ranges[c * 2] || v > ranges[c * 2 + 1]) return false;
        }
        return true;
    }
    if (bpc == 16) {
        size_t p = (size_t)ix * (size_t)comps * 2u;
        for (int c = 0; c < comps; c++) {
            double v = 0.0;
            if (p + (size_t)c * 2u + 1u < row_avail) {
                v = (double)(((uint16_t)row[p + (size_t)c * 2u] << 8) |
                             row[p + (size_t)c * 2u + 1u]);
            }
            if (v < ranges[c * 2] || v > ranges[c * 2 + 1]) return false;
        }
        return true;
    }
    int ppb = 8 / bpc;
    uint8_t mask = (uint8_t)((1u << bpc) - 1u);
    size_t base_s = (size_t)ix * (size_t)comps;
    for (int c = 0; c < comps; c++) {
        size_t si = base_s + (size_t)c;
        size_t bi = si / (size_t)ppb;
        double v = 0.0;
        if (bi < row_avail) {
            int shift = (ppb - 1 - (int)(si % (size_t)ppb)) * bpc;
            v = (double)((row[bi] >> shift) & mask);
        }
        if (v < ranges[c * 2] || v > ranges[c * 2 + 1]) return false;
    }
    return true;
}

typedef struct bp_norm_worker_args {
    const uint8_t *raw;
    size_t raw_len;
    size_t row_bytes;
    const bp_image_info *info;   /* decoded colour grid (possibly JPX-reduced) */
    int native_w, native_h;      /* original sample grid: geometry, masks, sampling */
    const bp_image_mask *smask;
    const double *colorkey;
    const uint8_t *ck_raw;      /* raw source samples for /Mask colour keys */
    size_t ck_raw_len;
    size_t ck_row_bytes;
    const bp_image_info *ck_info;
    float stencil_fill[3];      /* current nonstroking fill for /ImageMask XObjects */
    bp_mat inv_ctm;
    double ctm_e, ctm_f;        /* image CTM translation: inverse applied to p - t */
    float alpha;
    bp_blend_mode bm;
    bp_surface *surf;
    int dx0, dx1;
    int y_start, y_end;
    double step_x, step_y;
} bp_norm_worker_args;

/* Uniform colour sample at native sample (ix, iy), read from the decoded image.
 * A projected JPX decode leaves /Width x /Height samples in info, while the
 * image still maps onto the original native_w x native_h sample grid.  Native
 * positions between decoded samples are bilinearly interpolated, so alpha
 * masks, colour keys and the sampling footprint keep their original geometry
 * at full resolution.  Without projection this is the direct pixel read. */
static inline void bp_sample_native_color(const bp_norm_worker_args *w,
                                          int64_t ix, int64_t iy,
                                          float *r, float *g, float *b, float *a) {
    const bp_image_info *info = w->info;
    int dw = info->img_w, dh = info->img_h;
    if (w->native_w == dw && w->native_h == dh) {
        bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info,
                                ix, iy, r, g, b, a);
        return;
    }
    if (info->is_mask || info->cs_type == BP_CS_INDEXED) {
        int64_t dx = (int64_t)floor(((double)ix + 0.5) * (double)dw / (double)w->native_w);
        int64_t dy = (int64_t)floor(((double)iy + 0.5) * (double)dh / (double)w->native_h);
        if (dx < 0) dx = 0; else if (dx >= dw) dx = dw - 1;
        if (dy < 0) dy = 0; else if (dy >= dh) dy = dh - 1;
        bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info,
                                dx, dy, r, g, b, a);
        return;
    }
    double fx = ((double)ix + 0.5) * (double)dw / (double)w->native_w - 0.5;
    double fy = ((double)iy + 0.5) * (double)dh / (double)w->native_h - 0.5;
    if (fx < 0.0) fx = 0.0;
    else if (fx > (double)(dw - 1)) fx = (double)(dw - 1);
    if (fy < 0.0) fy = 0.0;
    else if (fy > (double)(dh - 1)) fy = (double)(dh - 1);
    int64_t x0 = (int64_t)floor(fx), y0 = (int64_t)floor(fy);
    float tx = (float)(fx - (double)x0), ty = (float)(fy - (double)y0);
    float r00 = 0.0f, g00 = 0.0f, b00 = 0.0f, a00 = 0.0f;
    float r10 = 0.0f, g10 = 0.0f, b10 = 0.0f, a10 = 0.0f;
    float r01 = 0.0f, g01 = 0.0f, b01 = 0.0f, a01 = 0.0f;
    float r11 = 0.0f, g11 = 0.0f, b11 = 0.0f, a11 = 0.0f;
    bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info, x0,     y0,     &r00, &g00, &b00, &a00);
    bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info, x0 + 1, y0,     &r10, &g10, &b10, &a10);
    bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info, x0,     y0 + 1, &r01, &g01, &b01, &a01);
    bp_sample_decoded_pixel(w->raw, w->raw_len, w->row_bytes, info, x0 + 1, y0 + 1, &r11, &g11, &b11, &a11);
    float w00 = (1.0f - tx) * (1.0f - ty);
    float w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty;
    float w11 = tx * ty;
    *r = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
    *g = g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11;
    *b = b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11;
    *a = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;
}

/* ---- Fast path for packed 1-bit scans (CCITT/JBIG2 and other bilevel images) ----
 * A 1-bit, single-component DeviceGray or ImageMask scan with the identity
 * /Decode has only two sample values (0 and 1).  Sampling it through the
 * generic decoder path repeats double-precision range mapping, bounds checks
 * and clamp code for every source tap (up to hundreds per output pixel when
 * downsampling a 300/600 dpi page).  This worker reads the packed bits
 * directly and keeps the exact arithmetic shape of the generic path so the
 * rendered output pixels are unchanged. */
static inline unsigned bp_bilevel_bit_clamped(const uint8_t *raw, size_t rb,
                                               int64_t w, int64_t h, int64_t x, int64_t y) {
    if (x < 0) x = 0;
    else if (x >= w) x = w - 1;
    if (y < 0) y = 0;
    else if (y >= h) y = h - 1;
    return (unsigned)((raw[(size_t)y * rb + ((size_t)x >> 3)] >> (7 - ((int)x & 7))) & 1);
}

/* Keep a bilevel sample as an opaque float so the compiler schedules the
 * interpolation exactly like the generic four-sample expression. */
static inline float bp_bilevel_hold_f(float v) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__("" : "+x"(v));
#elif defined(__aarch64__)
    __asm__("" : "+w"(v));
#else
    volatile float t = v;
    v = t;
#endif
    return v;
}

/* Bilinear four-tap interpolation, shared out of line by the generic and
 * direct-8 samplers.  Inlining the same expression into two different loops
 * lets the compiler reassociate or contract it differently in each, which
 * changes the last bit of a pixel. */
typedef struct {
    float r00, g00, b00, a00;
    float r10, g10, b10, a10;
    float r01, g01, b01, a01;
    float r11, g11, b11, a11;
} bp_bilinear_taps;

static __attribute__((noinline)) void bp_bilinear_interp(const bp_bilinear_taps *t,
                                                         float tx, float ty,
                                                         float *r, float *g,
                                                         float *b, float *a) {
    float w00 = (1.0f - tx) * (1.0f - ty);
    float w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty;
    float w11 = tx * ty;
    *r = t->r00 * w00 + t->r10 * w10 + t->r01 * w01 + t->r11 * w11;
    *g = t->g00 * w00 + t->g10 * w10 + t->g01 * w01 + t->g11 * w11;
    *b = t->b00 * w00 + t->b10 * w10 + t->b01 * w01 + t->b11 * w11;
    *a = t->a00 * w00 + t->a10 * w10 + t->a01 * w01 + t->a11 * w11;
}

/* Box-filter average, shared out of line by both samplers for the same reason. */
static __attribute__((noinline)) void bp_box_finish(float sr, float sg, float sb, float sa,
                                                   int cnt,
                                                   float *r, float *g, float *b, float *a) {
    if (cnt > 0 && sa > 0.0f) {
        float inv_c = 1.0f / (float)cnt;
        *a = sa * inv_c;
        *r = sr / sa;
        *g = sg / sa;
        *b = sb / sa;
    }
}

/* One box-filter tap, shared by both samplers.  The hold after each rounded
 * operation pins the multiply/add sequence so fast-math builds cannot
 * reassociate or fuse the accumulation differently in the two loops. */
static inline void bp_box_add(float *sr, float *sg, float *sb, float *sa,
                              float pr, float pg, float pb, float pa, float ma) {
    float wr = bp_bilevel_hold_f(pr * pa);
    float wg = bp_bilevel_hold_f(pg * pa);
    float wb = bp_bilevel_hold_f(pb * pa);
    float wa = bp_bilevel_hold_f(pa * ma);
    wr = bp_bilevel_hold_f(wr * ma);
    wg = bp_bilevel_hold_f(wg * ma);
    wb = bp_bilevel_hold_f(wb * ma);
    *sr = bp_bilevel_hold_f(*sr + wr);
    *sg = bp_bilevel_hold_f(*sg + wg);
    *sb = bp_bilevel_hold_f(*sb + wb);
    *sa = bp_bilevel_hold_f(*sa + wa);
}

/* Inline copy of the common direct-RGBA8 NORMAL composite cases from
 * composite_straight_px_u8(); returns false for an uncommon state so the
 * caller can fall back to bp_composite_pixel(). */
static inline bool bp_bilevel_comp_u8_fast(uint8_t *dst, float sr, float sg, float sb, float sa) {
    if (sa <= 1e-7f) return true;
    if (sa > 1.0f) sa = 1.0f;
    if (sa >= 0.9999f) {
        dst[0] = bp_f32_to_u8(sr);
        dst[1] = bp_f32_to_u8(sg);
        dst[2] = bp_f32_to_u8(sb);
        dst[3] = 255u;
        return true;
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
        return true;
    }
    if (ba8 == 0u) {
        dst[0] = bp_f32_to_u8(sr);
        dst[1] = bp_f32_to_u8(sg);
        dst[2] = bp_f32_to_u8(sb);
        dst[3] = bp_f32_to_u8(sa);
        return true;
    }
    return false;
}

static bool bp_bilevel_fast_ok(const bp_norm_worker_args *w) {
    const bp_image_info *info = w->info;
    if (!info || !w->raw || w->smask || w->colorkey) return false;
    if (info->bpc != 1 || info->comps != 1) return false;
    if (!info->is_mask && info->cs_type != BP_CS_GRAY) return false;
    if (info->dmin[0] != 0.0 || info->dmax[0] != 1.0) return false;
    if (w->native_w != info->img_w || w->native_h != info->img_h) return false;
    if (info->img_w <= 0 || info->img_h <= 0) return false;
    size_t rb = ((size_t)info->img_w + 7u) >> 3;
    if (w->row_bytes != rb || rb == 0) return false;
    if ((size_t)info->img_h > w->raw_len / rb) return false;
    return true;
}

static void bp_render_bilevel_rows(const bp_norm_worker_args *w) {
    const bp_image_info *info = w->info;
    const uint8_t *raw = w->raw;
    const size_t rb = w->row_bytes;
    const int64_t nw = w->native_w, nh = w->native_h;
    const bp_mat inv = w->inv_ctm;
    const bool is_mask = info->is_mask;
    const bool downsample = (w->step_x > 1.5 || w->step_y > 1.5);
    const bool use_nearest = is_mask;
    const float fill_r = w->stencil_fill[0], fill_g = w->stencil_fill[1], fill_b = w->stencil_fill[2];
    bp_surface *surf = w->surf;
    const bool fast_u8 = surf->rgba8_direct && !surf->rgba && !surf->rgba16 &&
                         !surf->premul && !surf->sbatch && w->bm == BP_BM_NORMAL;

    for (int dy = w->y_start; dy < w->y_end; dy++) {
        double py = (double)dy + 0.5;
        for (int dx = w->dx0; dx < w->dx1; dx++) {
            double px = (double)dx + 0.5;
            double u, v;
            /* Keep c33e76f precision: apply the inverse linear part to p - t. */
            double qx = px - w->ctm_e, qy = py - w->ctm_f;
            u = inv.a * qx + inv.c * qy;
            v = inv.b * qx + inv.d * qy;
            if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) continue;

            double sx = u * (double)nw;
            double sy = (1.0 - v) * (double)nh;
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

            if (downsample) {
                int64_t ix0 = (int64_t)llround(sx - 0.5 * w->step_x);
                int64_t ix1 = (int64_t)llround(sx + 0.5 * w->step_x);
                int64_t iy0 = (int64_t)llround(sy - 0.5 * w->step_y);
                int64_t iy1 = (int64_t)llround(sy + 0.5 * w->step_y);
                if (ix0 < 0) ix0 = 0;
                if (iy0 < 0) iy0 = 0;
                if (ix1 > nw) ix1 = nw;
                if (iy1 > nh) iy1 = nh;
                if (ix0 >= ix1) ix1 = ix0 + 1 <= nw ? ix0 + 1 : ix0;
                if (iy0 >= iy1) iy1 = iy0 + 1 <= nh ? iy0 + 1 : iy0;

                int64_t stepx = (ix1 - ix0 > 8) ? (ix1 - ix0) / 8 : 1;
                int64_t stepy = (iy1 - iy0 > 8) ? (iy1 - iy0) / 8 : 1;
                unsigned bits = 0;
                int cnt = 0;
                if (stepx == 1) {
                    /* Contiguous span per row: count packed bits a byte at a time. */
                    int cols = (int)(ix1 - ix0);
                    for (int64_t iy = iy0; iy < iy1; iy += stepy) {
                        const uint8_t *row = raw + (size_t)iy * rb;
                        size_t b0 = (size_t)ix0 >> 3;
                        size_t b1 = (size_t)(ix1 - 1) >> 3;
                        unsigned fb = (unsigned)ix0 & 7u;
                        unsigned lb = (unsigned)(ix1 - 1) & 7u;
                        unsigned rb0 = bp_popcnt16((unsigned)(row[b0] & (0xFFu >> fb)));
                        if (b0 == b1) {
                            unsigned mask = (0xFFu >> fb) & (0xFFu << (7u - lb)) & 0xFFu;
                            rb0 = bp_popcnt16((unsigned)(row[b0] & mask));
                        } else {
                            unsigned rb1 = bp_popcnt16((unsigned)(row[b1] & ((0xFFu << (7u - lb)) & 0xFFu)));
                            rb0 += rb1;
                            for (size_t b = b0 + 1; b < b1; b++) rb0 += bp_popcnt16((unsigned)row[b]);
                        }
                        bits += rb0;
                        cnt += cols;
                    }
                } else {
                    for (int64_t iy = iy0; iy < iy1; iy += stepy) {
                        const uint8_t *row = raw + (size_t)iy * rb;
                        for (int64_t ix = ix0; ix < ix1; ix += stepx) {
                            bits += (unsigned)((row[(size_t)ix >> 3] >> (7 - ((int)ix & 7))) & 1);
                            cnt++;
                        }
                    }
                }
                if (!is_mask) {
                    /* Generic path: pr = pg = pb = bit, pa = ma = 1; sr = sum(bits), sa = cnt.
                     * The expressions mirror how the generic loop's float arithmetic is
                     * evaluated so coverage is rounded identically. */
                    if (cnt > 0) {
#if defined(__FAST_MATH__) || defined(__RECIPROCAL_MATH__)
                        /* Under -ffast-math/reciprocal-math the generic loop's shared sr/sa,
                         * sg/sa and sb/sa divisions compile to one reciprocal
                         * (1.0f/sa) plus multiplies, and sa/cnt simplifies to
                         * 1.0f for a non-mask scan.  Hold the reciprocal so it
                         * is not folded back into a true division. */
                        float inv_sa = bp_bilevel_hold_f(1.0f / (float)cnt);
                        a = 1.0f;
                        r = g = b = (float)bits * inv_sa;
#else
                        /* Portable build (no reciprocal-math): the generic
                         * path uses a true sr/sa division and sa * (1.0f/cnt)
                         * coverage.  Mirror those expressions exactly. */
                        float sr_b = (float)bits;
                        float sa_b = (float)cnt;
                        float inv_c = 1.0f / (float)cnt;
                        a = sa_b * inv_c;
                        r = g = b = sr_b / sa_b;
#endif
                    }
                } else {
                    /* ImageMask stencil: pa = 1 - bit, sr = 0, sa = sum(1 - bit). */
                    if (cnt > 0 && bits < (unsigned)cnt) {
                        float sa_b = (float)((unsigned)cnt - bits);
                        float inv_c = 1.0f / (float)cnt;
                        a = sa_b * inv_c;
                    }
                }
            } else if (use_nearest) {
                int64_t ix = (int64_t)floor(sx);
                int64_t iy = (int64_t)floor(sy);
                unsigned bit = bp_bilevel_bit_clamped(raw, rb, nw, nh, ix, iy);
                a = 1.0f - (float)bit;
            } else {
                double fx = sx - 0.5;
                double fy = sy - 0.5;
                int64_t x0 = (int64_t)floor(fx);
                int64_t y0 = (int64_t)floor(fy);
                float tx = (float)(fx - (double)x0);
                float ty = (float)(fy - (double)y0);
                unsigned b00 = bp_bilevel_bit_clamped(raw, rb, nw, nh, x0,     y0);
                unsigned b10 = bp_bilevel_bit_clamped(raw, rb, nw, nh, x0 + 1, y0);
                unsigned b01 = bp_bilevel_bit_clamped(raw, rb, nw, nh, x0,     y0 + 1);
                unsigned b11 = bp_bilevel_bit_clamped(raw, rb, nw, nh, x0 + 1, y0 + 1);
                float w00 = (1.0f - tx) * (1.0f - ty);
                float w10 = tx * (1.0f - ty);
                float w01 = (1.0f - tx) * ty;
                float w11 = tx * ty;
                if (!is_mask) {
                    float r00 = bp_bilevel_hold_f(b00 ? 1.0f : 0.0f);
                    float r10 = bp_bilevel_hold_f(b10 ? 1.0f : 0.0f);
                    float r01 = bp_bilevel_hold_f(b01 ? 1.0f : 0.0f);
                    float r11 = bp_bilevel_hold_f(b11 ? 1.0f : 0.0f);
                    float a00 = bp_bilevel_hold_f(1.0f), a10 = bp_bilevel_hold_f(1.0f);
                    float a01 = bp_bilevel_hold_f(1.0f), a11 = bp_bilevel_hold_f(1.0f);
                    r = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
                    g = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
                    b = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
                    a = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;
                } else {
                    float a00 = bp_bilevel_hold_f(b00 ? 0.0f : 1.0f);
                    float a10 = bp_bilevel_hold_f(b10 ? 0.0f : 1.0f);
                    float a01 = bp_bilevel_hold_f(b01 ? 0.0f : 1.0f);
                    float a11 = bp_bilevel_hold_f(b11 ? 0.0f : 1.0f);
                    r = 0.0f * w00 + 0.0f * w10 + 0.0f * w01 + 0.0f * w11;
                    g = r;
                    b = r;
                    a = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;
                }
            }

            if (is_mask) {
                r = fill_r;
                g = fill_g;
                b = fill_b;
            }
            float sa = a * w->alpha;
            if (sa > 0.0f) {
                size_t idx = (size_t)dy * (size_t)surf->w + (size_t)dx;
                if (fast_u8 && bp_bilevel_comp_u8_fast(surf->rgba8_direct + idx * 4u, r, g, b, sa)) {
                    /* composited inline */
                } else {
                    bp_composite_pixel(surf, dy * surf->w + dx, r, g, b, sa, w->bm);
                }
            }
        }
    }
}

/* ---- Fast path for direct 8-bit Gray/RGB scans with identity /Decode and no
 * soft mask or colour key.  Manuals and datasheets are mostly such images.
 * The generic sampler repeats bounds checks, double-precision range mapping
 * and a colour-space switch for every tap; this path reads the decoded bytes
 * directly while keeping the same interpolation and averaging expressions so
 * output pixels stay identical. */
static bool bp_direct8_fast_ok(const bp_norm_worker_args *w) {
    const bp_image_info *info = w->info;
    if (!info || !w->raw || w->smask || w->colorkey || info->is_mask) return false;
    if (info->bpc != 8) return false;
    if (!((info->cs_type == BP_CS_RGB && info->comps == 3) ||
          (info->cs_type == BP_CS_GRAY && info->comps == 1))) return false;
    for (int c = 0; c < info->comps; c++) {
        if (info->dmin[c] != 0.0 || info->dmax[c] != 1.0) return false;
    }
    if (info->img_w <= 0 || info->img_h <= 0) return false;
    size_t rb = (size_t)info->img_w * (size_t)info->comps;
    if (w->row_bytes != rb || rb == 0) return false;
    if ((size_t)info->img_h > w->raw_len / rb) return false;
    return true;
}

static void bp_render_direct8_rows(const bp_norm_worker_args *w) {
    const bp_image_info *info = w->info;
    const uint8_t *raw = w->raw;
    const size_t rb = w->row_bytes;
    const int64_t nw = info->img_w, nh = info->img_h;
    const bp_mat inv = w->inv_ctm;
    const bool gray = (info->cs_type == BP_CS_GRAY);
    const int comps = info->comps;
    const double eff_step_x = (w->native_w > 0 && w->native_w != nw)
                              ? (w->step_x * (double)nw / (double)w->native_w) : w->step_x;
    const double eff_step_y = (w->native_h > 0 && w->native_h != nh)
                              ? (w->step_y * (double)nh / (double)w->native_h) : w->step_y;
    const bool downsample = (eff_step_x > 1.5 || eff_step_y > 1.5);
    bp_surface *surf = w->surf;
    const bool fast_u8 = surf->rgba8_direct && !surf->rgba && !surf->rgba16 &&
                         !surf->premul && !surf->sbatch && w->bm == BP_BM_NORMAL;
    const bool opaque_u8 = fast_u8 && (w->alpha >= 0.9999f);
    const double half_sx = 0.5 * eff_step_x;
    const double half_sy = 0.5 * eff_step_y;
    const float inv255 = 1.0f / 255.0f;

    for (int dy = w->y_start; dy < w->y_end; dy++) {
        double py = (double)dy + 0.5;
        double qy = py - w->ctm_f;
        double qx0 = ((double)w->dx0 + 0.5) - w->ctm_e;
        double u = inv.a * qx0 + inv.c * qy;
        double v = inv.b * qx0 + inv.d * qy;
        uint8_t *dst_row = fast_u8 ? (surf->rgba8_direct + (size_t)dy * (size_t)surf->w * 4u) : NULL;

        for (int dx = w->dx0; dx < w->dx1; dx++, u += inv.a, v += inv.b) {
            if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) continue;

            double sx = u * (double)nw;
            double sy = (1.0 - v) * (double)nh;
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;

            if (downsample) {
                int64_t ix0 = (int64_t)floor(sx - half_sx);
                int64_t ix1 = (int64_t)ceil(sx + half_sx);
                int64_t iy0 = (int64_t)floor(sy - half_sy);
                int64_t iy1 = (int64_t)ceil(sy + half_sy);
                if (ix0 < 0) ix0 = 0;
                if (iy0 < 0) iy0 = 0;
                if (ix1 > nw) ix1 = nw;
                if (iy1 > nh) iy1 = nh;
                if (ix0 >= ix1) ix1 = ix0 + 1 <= nw ? ix0 + 1 : ix0;
                if (iy0 >= iy1) iy1 = iy0 + 1 <= nh ? iy0 + 1 : iy0;

                int64_t stepx = (ix1 - ix0 > 8) ? (ix1 - ix0) / 8 : 1;
                int64_t stepy = (iy1 - iy0 > 8) ? (iy1 - iy0) / 8 : 1;
                uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                if (gray) {
                    for (int64_t iy = iy0; iy < iy1; iy += stepy) {
                        const uint8_t *row_p = raw + (size_t)iy * rb;
                        for (int64_t ix = ix0; ix < ix1; ix += stepx) {
                            sr += row_p[ix];
                            cnt++;
                        }
                    }
                    if (cnt == 0) continue;
                    if (opaque_u8) {
                        uint8_t gv = (uint8_t)((sr + (cnt >> 1)) / cnt);
                        uint8_t *dp = dst_row + (size_t)dx * 4u;
                        dp[0] = gv; dp[1] = gv; dp[2] = gv; dp[3] = 255u;
                        continue;
                    }
                    r = g = b = (float)sr / ((float)cnt * 255.0f);
                } else {
                    for (int64_t iy = iy0; iy < iy1; iy += stepy) {
                        const uint8_t *row_p = raw + (size_t)iy * rb;
                        for (int64_t ix = ix0; ix < ix1; ix += stepx) {
                            const uint8_t *p = row_p + (size_t)ix * 3u;
                            sr += p[0]; sg += p[1]; sb += p[2];
                            cnt++;
                        }
                    }
                    if (cnt == 0) continue;
                    if (opaque_u8) {
                        uint32_t half = cnt >> 1;
                        uint8_t *dp = dst_row + (size_t)dx * 4u;
                        dp[0] = (uint8_t)((sr + half) / cnt);
                        dp[1] = (uint8_t)((sg + half) / cnt);
                        dp[2] = (uint8_t)((sb + half) / cnt);
                        dp[3] = 255u;
                        continue;
                    }
                    float inv_c = 1.0f / ((float)cnt * 255.0f);
                    r = (float)sr * inv_c;
                    g = (float)sg * inv_c;
                    b = (float)sb * inv_c;
                }
            } else {
                double fx = sx - 0.5;
                double fy = sy - 0.5;
                int64_t x0 = (int64_t)floor(fx);
                int64_t y0 = (int64_t)floor(fy);
                float tx = (float)(fx - (double)x0);
                float ty = (float)(fy - (double)y0);
                int64_t cx0 = x0 < 0 ? 0 : (x0 >= nw ? nw - 1 : x0);
                int64_t cx1 = (x0 + 1) < 0 ? 0 : ((x0 + 1) >= nw ? nw - 1 : (x0 + 1));
                int64_t cy0 = y0 < 0 ? 0 : (y0 >= nh ? nh - 1 : y0);
                int64_t cy1 = (y0 + 1) < 0 ? 0 : ((y0 + 1) >= nh ? nh - 1 : (y0 + 1));
                float wx0 = 1.0f - tx, wy0 = 1.0f - ty;
                float w00 = wx0 * wy0, w10 = tx * wy0, w01 = wx0 * ty, w11 = tx * ty;
                const uint8_t *r0 = raw + (size_t)cy0 * rb;
                const uint8_t *r1 = raw + (size_t)cy1 * rb;
                if (gray) {
                    float v0 = (float)r0[cx0] * w00 + (float)r0[cx1] * w10 +
                               (float)r1[cx0] * w01 + (float)r1[cx1] * w11;
                    if (opaque_u8) {
                        uint8_t gv = (uint8_t)(v0 + 0.5f);
                        uint8_t *dp = dst_row + (size_t)dx * 4u;
                        dp[0] = gv; dp[1] = gv; dp[2] = gv; dp[3] = 255u;
                        continue;
                    }
                    r = g = b = v0 * inv255;
                } else {
                    const uint8_t *p00 = r0 + (size_t)cx0 * (size_t)comps;
                    const uint8_t *p10 = r0 + (size_t)cx1 * (size_t)comps;
                    const uint8_t *p01 = r1 + (size_t)cx0 * (size_t)comps;
                    const uint8_t *p11 = r1 + (size_t)cx1 * (size_t)comps;
                    float vr = (float)p00[0] * w00 + (float)p10[0] * w10 + (float)p01[0] * w01 + (float)p11[0] * w11;
                    float vg = (float)p00[1] * w00 + (float)p10[1] * w10 + (float)p01[1] * w01 + (float)p11[1] * w11;
                    float vb = (float)p00[2] * w00 + (float)p10[2] * w10 + (float)p01[2] * w01 + (float)p11[2] * w11;
                    if (opaque_u8) {
                        uint8_t *dp = dst_row + (size_t)dx * 4u;
                        dp[0] = (uint8_t)(vr + 0.5f);
                        dp[1] = (uint8_t)(vg + 0.5f);
                        dp[2] = (uint8_t)(vb + 0.5f);
                        dp[3] = 255u;
                        continue;
                    }
                    r = vr * inv255;
                    g = vg * inv255;
                    b = vb * inv255;
                }
            }

            float sa = a * w->alpha;
            if (sa > 0.0f) {
                size_t idx = (size_t)dy * (size_t)surf->w + (size_t)dx;
                if (fast_u8 && bp_bilevel_comp_u8_fast(surf->rgba8_direct + idx * 4u, r, g, b, sa)) {
                    /* composited inline */
                } else {
                    bp_composite_pixel(surf, dy * surf->w + dx, r, g, b, sa, w->bm);
                }
            }
        }
    }
}

static void *bp_render_normal_worker(void *arg) {
    bp_norm_worker_args *w = (bp_norm_worker_args *)arg;
    if (bp_bilevel_fast_ok(w)) {
        bp_render_bilevel_rows(w);
        return NULL;
    }
    if (bp_direct8_fast_ok(w)) {
        bp_render_direct8_rows(w);
        return NULL;
    }
    const bp_image_info *info = w->info;
    bp_mat inv = w->inv_ctm;
    bool use_nearest = (info->is_mask || info->cs_type == BP_CS_INDEXED || w->colorkey != NULL);
    bool downsample = (w->step_x > 1.5 || w->step_y > 1.5);
    bool highres_mask = (w->smask && w->smask->raw &&
                         ((w->smask->info.img_w > w->native_w * 2 && w->smask->info.img_w >= 64) ||
                          (w->smask->info.img_h > w->native_h * 2 && w->smask->info.img_h >= 64)));
    double mstep_x = highres_mask ? (w->step_x * (double)w->smask->info.img_w / (double)w->native_w) : 0.0;
    double mstep_y = highres_mask ? (w->step_y * (double)w->smask->info.img_h / (double)w->native_h) : 0.0;

    for (int dy = w->y_start; dy < w->y_end; dy++) {
        double py = (double)dy + 0.5;
        for (int dx = w->dx0; dx < w->dx1; dx++) {
            double px = (double)dx + 0.5;
            double u, v;
            /* Apply the inverse linear part to the offset from the image
             * origin.  Folding the translation into the inverse matrix and
             * adding it back loses low bits through cancellation, which moves
             * pixel centres lying on a sample boundary to the wrong sample. */
            double qx = px - w->ctm_e, qy = py - w->ctm_f;
            u = inv.a * qx + inv.c * qy;
            v = inv.b * qx + inv.d * qy;
            if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) continue;

            double sx = u * (double)w->native_w;
            double sy = (1.0 - v) * (double)w->native_h;
            float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

            if (downsample) {
                int64_t ix0 = (int64_t)floor(sx - 0.5 * w->step_x);
                int64_t ix1 = (int64_t)ceil(sx + 0.5 * w->step_x);
                int64_t iy0 = (int64_t)floor(sy - 0.5 * w->step_y);
                int64_t iy1 = (int64_t)ceil(sy + 0.5 * w->step_y);
                if (ix0 < 0) ix0 = 0;
                if (iy0 < 0) iy0 = 0;
                if (ix1 > w->native_w) ix1 = w->native_w;
                if (iy1 > w->native_h) iy1 = w->native_h;
                if (ix0 >= ix1) ix1 = ix0 + 1 <= w->native_w ? ix0 + 1 : ix0;
                if (iy0 >= iy1) iy1 = iy0 + 1 <= w->native_h ? iy0 + 1 : iy0;

                int64_t stepx = (ix1 - ix0 > 8) ? (ix1 - ix0) / 8 : 1;
                int64_t stepy = (iy1 - iy0 > 8) ? (iy1 - iy0) / 8 : 1;
                float sr = 0, sg = 0, sb = 0, sa = 0;
                int cnt = 0;
                for (int64_t iy = iy0; iy < iy1; iy += stepy) {
                    for (int64_t ix = ix0; ix < ix1; ix += stepx) {
                        float ma = bp_smask_alpha(w->smask, w->native_w, w->native_h, ix, iy);
                        if (ma <= 0.0f) { cnt++; continue; }
                        if (w->colorkey && bp_colorkey_masked(w->ck_raw, w->ck_raw_len,
                                                              w->ck_row_bytes, w->ck_info,
                                                              w->colorkey, ix, iy)) { cnt++; continue; }
                        float pr = 0.0f, pg = 0.0f, pb = 0.0f, pa = 0.0f;
                        bp_sample_native_color(w, ix, iy, &pr, &pg, &pb, &pa);
                        bp_box_add(&sr, &sg, &sb, &sa, pr, pg, pb, pa, ma);
                        cnt++;
                    }
                }
                if (sa <= 0.0f) continue;
                bp_box_finish(sr, sg, sb, sa, cnt, &r, &g, &b, &a);
            } else if (use_nearest) {
                int64_t ix = (int64_t)floor(sx);
                int64_t iy = (int64_t)floor(sy);
                float ma = highres_mask
                    ? bp_smask_alpha_uv(w->smask, u, v, mstep_x, mstep_y)
                    : bp_smask_alpha(w->smask, w->native_w, w->native_h, ix, iy);
                if (ma <= 0.0f) continue;
                if (w->colorkey && bp_colorkey_masked(w->ck_raw, w->ck_raw_len,
                                                      w->ck_row_bytes, w->ck_info,
                                                      w->colorkey, ix, iy)) continue;
                bp_sample_native_color(w, ix, iy, &r, &g, &b, &a);
                a *= ma;
            } else {
                double fx = sx - 0.5;
                double fy = sy - 0.5;
                int64_t x0 = (int64_t)floor(fx);
                int64_t y0 = (int64_t)floor(fy);
                float tx = (float)(fx - (double)x0);
                float ty = (float)(fy - (double)y0);

                float ma00 = 1.0f, ma10 = 1.0f, ma01 = 1.0f, ma11 = 1.0f;
                float hr_ma = 1.0f;
                if (highres_mask) {
                    hr_ma = bp_smask_alpha_uv(w->smask, u, v, mstep_x, mstep_y);
                    if (hr_ma <= 0.0f) continue;
                } else if (w->smask && w->smask->raw) {
                    ma00 = bp_smask_alpha(w->smask, w->native_w, w->native_h, x0,     y0);
                    ma10 = bp_smask_alpha(w->smask, w->native_w, w->native_h, x0 + 1, y0);
                    ma01 = bp_smask_alpha(w->smask, w->native_w, w->native_h, x0,     y0 + 1);
                    ma11 = bp_smask_alpha(w->smask, w->native_w, w->native_h, x0 + 1, y0 + 1);
                    if (ma00 + ma10 + ma01 + ma11 <= 0.0f) continue;
                }
                bp_bilinear_taps taps = {0};
                if (ma00 > 0.0f) { bp_sample_native_color(w, x0,     y0,     &taps.r00, &taps.g00, &taps.b00, &taps.a00); taps.a00 *= ma00 * hr_ma; }
                if (ma10 > 0.0f) { bp_sample_native_color(w, x0 + 1, y0,     &taps.r10, &taps.g10, &taps.b10, &taps.a10); taps.a10 *= ma10 * hr_ma; }
                if (ma01 > 0.0f) { bp_sample_native_color(w, x0,     y0 + 1, &taps.r01, &taps.g01, &taps.b01, &taps.a01); taps.a01 *= ma01 * hr_ma; }
                if (ma11 > 0.0f) { bp_sample_native_color(w, x0 + 1, y0 + 1, &taps.r11, &taps.g11, &taps.b11, &taps.a11); taps.a11 *= ma11 * hr_ma; }
                if (w->colorkey) {
                    if (bp_colorkey_masked(w->ck_raw, w->ck_raw_len, w->ck_row_bytes, w->ck_info, w->colorkey, x0,     y0))     taps.a00 = 0.0f;
                    if (bp_colorkey_masked(w->ck_raw, w->ck_raw_len, w->ck_row_bytes, w->ck_info, w->colorkey, x0 + 1, y0))     taps.a10 = 0.0f;
                    if (bp_colorkey_masked(w->ck_raw, w->ck_raw_len, w->ck_row_bytes, w->ck_info, w->colorkey, x0,     y0 + 1)) taps.a01 = 0.0f;
                    if (bp_colorkey_masked(w->ck_raw, w->ck_raw_len, w->ck_row_bytes, w->ck_info, w->colorkey, x0 + 1, y0 + 1)) taps.a11 = 0.0f;
                }
                bp_bilinear_interp(&taps, tx, ty, &r, &g, &b, &a);
            }

            if (info->is_mask) {
                /* Stencil /ImageMask XObjects paint with the current fill colour. */
                r = w->stencil_fill[0];
                g = w->stencil_fill[1];
                b = w->stencil_fill[2];
            }
            float sa = a * w->alpha;
            if (sa > 0.0f) {
                bp_composite_pixel(w->surf, dy * w->surf->w + dx, r, g, b, sa, w->bm);
            }
        }
    }
    return NULL;
}

/* JPX scans can be decoded natively at a coarser OpenJPEG wavelet resolution
 * when the image projects to fewer device pixels than its stored dimensions.
 * The target is expressed on the longest side, adjusted for anisotropic
 * scaling so that BOTH decoded sides stay at least as large as their
 * projected device extents. Returns 0 for full resolution (already small
 * enough, zoomed to native detail, or degenerate transforms). */
static int bp_jpx_projected_target(int iw, int ih, bp_mat ctm) {
    if (iw <= 0 || ih <= 0) return 0;
    double len_x = hypot(ctm.a, ctm.b);
    double len_y = hypot(ctm.c, ctm.d);
    if (!(len_x > 0.0) || !(len_y > 0.0) || !isfinite(len_x) || !isfinite(len_y))
        return 0;
    double M = (iw > ih) ? (double)iw : (double)ih;
    double need_x = len_x * M / (double)iw;
    double need_y = len_y * M / (double)ih;
    double need = (need_x > need_y) ? need_x : need_y;
    if (!(need > 0.0) || !isfinite(need) || need >= M) return 0;
    double c = ceil(need);
    if (c < 1.0) c = 1.0;
    if (c >= M) return 0;
    return (int)c;
}

/* ==================== Public Image XObject Entry Point ==================== */

static int bp_render_image_xobject_impl(bp_doc *doc, bp_arena *arena, const bp_val *img_stm,
                                        bp_mat ctm, float alpha, bp_blend_mode bm,
                                        bp_surface *surf, int num_threads,
                                        float fill_r, float fill_g, float fill_b) {
    if (!doc || !img_stm || !surf || (!surf->rgba && !surf->rgba8_direct) || surf->w <= 0 || surf->h <= 0) return -1;
    if (alpha <= 0.0f) return 0;

    bp_image_info info;
    if (!bp_parse_image_info(doc, arena, img_stm, &info)) return -1;

    /* Image XObject mask: /SMask (soft mask, luminance = alpha) or /Mask
     * referencing an /ImageMask stencil stream (alpha = 1 - stencil sample).
     * Kept off the streaming giant fast paths, which compose source samples
     * directly without mask data. */
    bp_val *smask_val = bp_dict_get_resolved(doc, arena, img_stm->u.stream.dict, "SMask");
    bool mask_is_stencil = false;
    bool has_smask = (smask_val && smask_val->type == BP_VAL_STREAM);
    double colorkey_vals[16];
    int colorkey_n = 0;
    if (!has_smask) {
        bp_val *mask_val = bp_dict_get_resolved(doc, arena, img_stm->u.stream.dict, "Mask");
        if (mask_val && mask_val->type == BP_VAL_STREAM) {
            smask_val = mask_val;
            mask_is_stencil = true;
            has_smask = true;
        } else if (mask_val && mask_val->type == BP_VAL_ARRAY) {
            int len = (int)mask_val->u.arr.len;
            bool ok = (len >= 2 && len <= 16 && (len & 1) == 0);
            for (int i = 0; ok && i < len; i++) {
                bp_val *v = bp_resolve(doc, arena, mask_val->u.arr.items[i]);
                if (!v || (v->type != BP_VAL_INT && v->type != BP_VAL_REAL)) ok = false;
                else colorkey_vals[i] = bp_val_num(v, 0.0);
            }
            if (ok) colorkey_n = len / 2;
        }
    }
    bool has_colorkey = (colorkey_n > 0);

    /* Compute destination bounding box on surf from unit square [0..1]^2 */
    double xs[4], ys[4];
    bp_mat_apply(ctm, 0.0, 0.0, &xs[0], &ys[0]);
    bp_mat_apply(ctm, 1.0, 0.0, &xs[1], &ys[1]);
    bp_mat_apply(ctm, 0.0, 1.0, &xs[2], &ys[2]);
    bp_mat_apply(ctm, 1.0, 1.0, &xs[3], &ys[3]);

    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < 4; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }

    int dx0 = (int)floor(minx);
    int dy0 = (int)floor(miny);
    int dx1 = (int)ceil(maxx);
    int dy1 = (int)ceil(maxy);
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > surf->w) dx1 = surf->w;
    if (dy1 > surf->h) dy1 = surf->h;
    if (dx0 >= dx1 || dy0 >= dy1) return 0;

    /* Overflow-safe 64-bit byte count check */
    uint64_t total_px = 0;
    uint64_t total_bytes = 0;
    if ((uint64_t)info.img_w <= UINT64_MAX / (uint64_t)info.img_h) {
        total_px = (uint64_t)info.img_w * (uint64_t)info.img_h;
        if (total_px <= UINT64_MAX / (uint64_t)info.comps) {
            total_bytes = total_px * (uint64_t)info.comps;
        } else {
            total_bytes = UINT64_MAX;
        }
    } else {
        total_bytes = UINT64_MAX;
    }

    /* CRITICAL STREAMING GIANT-IMAGE FAST PATH */
    bool pred_ok = (info.predictor <= 1) ||
                   ((info.predictor == 2 || info.predictor >= 10) &&
                    info.pred_cols == info.img_w &&
                    info.pred_colors == info.comps &&
                    info.pred_bpc == 8);

    if (!doc->encrypted &&
        (info.is_flate || info.is_raw) && info.bpc == 8 && !has_smask && !has_colorkey &&
        !info.is_mask && !info.is_tint_cs && info.cs_type != BP_CS_LAB && info.cs_type != BP_CS_CALRGB && pred_ok &&
        !img_stm->u.stream.mem_data &&
        total_bytes > 16ULL * 1024ULL * 1024ULL) {
        bp_icc_transform *gicc = NULL;
        bool gicc_active = false;
        if (info.is_icc && !info.is_dct && !info.is_jpx &&
            (info.comps == 1 || info.comps == 3 || info.comps == 4) &&
            info.img_w > 0 && (uint64_t)info.img_w <= BP_ICC_MAX_PIXELS) {
            gicc = bp_open_image_icc(doc, arena, img_stm, info.comps);
            if (gicc) gicc_active = true;
        }
        int grc = bp_render_giant_streaming(doc, img_stm, &info, ctm, alpha, bm,
                                            surf, dx0, dy0, dx1, dy1, num_threads,
                                            gicc, gicc_active);
        if (gicc) bp_icc_close(gicc);
        return grc;
    }

    /* Normal-sized image path uses bp_composite_pixel (supports float and direct RGBA8) */
    if (!surf->rgba && !surf->rgba8_direct) return -2;
    bp_mat inv_ctm;
    if (!bp_mat_invert(ctm, &inv_ctm)) return 0;

    size_t decoded_len = 0;
    int jpx_comps = 0;
    int jpx_w = 0, jpx_h = 0;
    int native_w = info.img_w, native_h = info.img_h;
    /* Projected device-size decode for JPX scans: reduce only when the image
     * is displayed below native size.  The original /Width x /Height grid is
     * kept for sampling geometry and full-resolution masks (/SMask, stencil
     * /Mask); only colour samples come from the smaller decoded grid.  A
     * colour-key /Mask compares raw samples, so it keeps the full decode. */
    int jpx_target = 0;
    if (info.is_jpx && !has_colorkey && !info.is_mask) {
        jpx_target = bp_jpx_projected_target(info.img_w, info.img_h, ctm);
        /* Under tight memory budgets (<= 256 MiB), OpenJPEG's full-resolution
         * 32-bit component buffers (~16 bytes/pixel) can OOM on 300-400 DPI
         * scanned books. Allow a small 1.15x tolerance toward native 2^r
         * wavelet reduction and cap peak JPX pixel count to fit the cgroup. */
        if (doc->mem_budget_bytes > 0 && doc->mem_budget_bytes <= 256u * 1024u * 1024u) {
            int max_side = info.img_w > info.img_h ? info.img_w : info.img_h;
            if (jpx_target > 0) {
                int relaxed = (int)((double)jpx_target * 0.86);
                if (relaxed < 1) relaxed = 1;
                jpx_target = relaxed;
            }
            /* OpenJPEG needs ~16 bytes/pixel across 3-4 int32 component planes;
             * keep JPX working set within ~1/3 of the container budget.
             * bp_jpx_decode_target() picks r such that decoded_max >= target,
             * so pass half of the max allowed side to ensure decoded pixels <= max_pix. */
            uint64_t npix = (uint64_t)info.img_w * (uint64_t)info.img_h;
            uint64_t max_pix = (uint64_t)(doc->mem_budget_bytes / 48u);
            if (max_pix < 500000u) max_pix = 500000u;
            if (npix > max_pix) {
                double ratio = sqrt((double)max_pix / (double)npix);
                int cap_dim = (int)((double)max_side * ratio * 0.52);
                if (cap_dim < 256) cap_dim = 256;
                if (jpx_target == 0 || jpx_target > cap_dim) jpx_target = cap_dim;
            }
        }
    }
    uint8_t *decoded = bp_decode_stream_depth(doc, arena, img_stm, &decoded_len, 0,
                                              &jpx_comps, jpx_target, &jpx_w, &jpx_h);
    if (!decoded) {
        if (jpx_target > 0)
            decoded = bp_decode_stream_depth(doc, arena, img_stm, &decoded_len, 0,
                                             &jpx_comps, 0, &jpx_w, &jpx_h);
        if (!decoded) return -1;
    }

    uint8_t *pixels = decoded;
    size_t pixels_len = decoded_len;
    bool free_stbi = false;

    if (info.is_dct && info.cs_type == BP_CS_CMYK && !info.is_mask) {
        /* DeviceCMYK DCTDecode (Adobe CMYK / YCCK JPEG): keep four samples per
         * pixel.  The codec must not invert the inks or composite them to RGB:
         * it returns CMYK samples as stored (YCCK converted to C=255-R etc.),
         * and the PDF /Decode array supplies any inversion (e.g. [1 0 ...]). */
        int jw = 0, jh = 0, jch = 0;
        stbi_uc *jpeg_cmyk = stbi_load_cmyk_from_memory(decoded, (int)decoded_len, &jw, &jh, &jch);
        free(decoded);
        if (!jpeg_cmyk || jw <= 0 || jh <= 0 || jch != 4) {
            if (jpeg_cmyk) stbi_image_free(jpeg_cmyk);
            return -1;
        }
        info.img_w = jw;
        info.img_h = jh;
        info.bpc = 8;
        info.comps = 4;
        info.cs_type = BP_CS_CMYK;
        pixels = jpeg_cmyk;
        pixels_len = (size_t)jw * (size_t)jh * 4u;
        free_stbi = true;
    } else if (info.is_dct) {
        int jw = 0, jh = 0, jch = 0;
        uint8_t *jpeg_rgb = NULL;
#ifdef BP_HAVE_LIBJPEG
        int tw_est = (!has_colorkey && !info.is_mask) ? (dx1 - dx0) : 0;
        int th_est = (!has_colorkey && !info.is_mask) ? (dy1 - dy0) : 0;
        jpeg_rgb = bp_jpeg_decode_rgb_fast(decoded, decoded_len, tw_est, th_est, &jw, &jh);
#endif
        if (jpeg_rgb && jw > 0 && jh > 0) {
            free(decoded);
            free_stbi = false;
        } else {
            free(jpeg_rgb);
            jpeg_rgb = stbi_load_from_memory(decoded, (int)decoded_len, &jw, &jh, &jch, 3);
            free(decoded);
            if (!jpeg_rgb || jw <= 0 || jh <= 0) {
                if (jpeg_rgb) stbi_image_free(jpeg_rgb);
                return -1;
            }
            free_stbi = true;
        }
        bool had_custom_dec = !info.is_default_decode;
        int orig_comps = info.comps;
        bool orig_icc = info.is_icc && (orig_comps == 3);
        info.img_w = jw;
        info.img_h = jh;
        info.bpc = 8;
        info.comps = 3;
        info.cs_type = BP_CS_RGB;
        if (had_custom_dec && orig_comps == 1) {
            info.dmin[1] = info.dmin[2] = info.dmin[0];
            info.dmax[1] = info.dmax[2] = info.dmax[0];
            info.is_default_decode = false;
        } else if (had_custom_dec && orig_comps == 3) {
            info.is_default_decode = false;
        } else {
            for (int c = 0; c < 3; c++) { info.dmin[c] = 0.0; info.dmax[c] = 1.0; }
            info.is_default_decode = true;
        }
        info.is_icc = orig_icc;
        pixels = jpeg_rgb;
        pixels_len = (size_t)jw * (size_t)jh * 3u;
    }

    if (info.is_jpx) {
        /* JPEG2000 image XObjects may omit BitsPerComponent and ColorSpace; the
         * codestream then supplies both. bp_jpx_decode returns interleaved 8-bit
         * samples, so the component count comes from the decoder. */
        if (jpx_comps <= 0 || jpx_comps > 4) {
            free(decoded);
            return -1;
        }
        bool infer_cs = info.cs_missing || (info.comps != jpx_comps);
        info.bpc = 8;
        info.comps = jpx_comps;
        if (jpx_w > 0 && jpx_h > 0) {
            info.img_w = jpx_w;
            info.img_h = jpx_h;
        }
        if (infer_cs) {
            if (jpx_comps == 1 || jpx_comps == 2) info.cs_type = BP_CS_GRAY;
            else if (jpx_comps == 3) info.cs_type = BP_CS_RGB;
            else info.cs_type = BP_CS_CMYK;
        }
        bp_image_set_decode(doc, arena, img_stm->u.stream.dict, &info);
    }

    if (has_colorkey && colorkey_n != info.comps) has_colorkey = false;
    if (info.is_jpx) {
        /* Keep the stored /Width x /Height grid when projection reduced the
         * codestream; otherwise the decoded image is the native grid. */
        if (jpx_target <= 0) {
            native_w = info.img_w;
            native_h = info.img_h;
        }
    } else {
        native_w = info.img_w;
        native_h = info.img_h;
    }

    bp_image_mask smask;
    memset(&smask, 0, sizeof(smask));
    bool smask_on = has_smask && bp_load_image_mask(doc, arena, smask_val, mask_is_stencil, &smask);

    size_t row_bytes = ((size_t)info.img_w * (size_t)info.comps * (size_t)info.bpc + 7u) / 8u;
    const uint8_t *render_raw = pixels;
    size_t render_raw_len = pixels_len;
    const bp_image_info *render_info = &info;
    const uint8_t *ck_raw = pixels;
    size_t ck_raw_len = pixels_len;
    size_t ck_row_bytes = row_bytes;
    const bp_image_info *ck_info = &info;
    bp_image_info icc_info;
    uint8_t *icc_rgb_buf = NULL;

    /* ICCBased native samples: expand to 8-bit device values, apply the PDF
     * /Decode mapping, then transform through the embedded profile with LCMS.
     * Colour-key masking still reads the untouched raw samples above. On any
     * failure the existing /Alternate or Device* conversion is kept. */
    if (info.is_icc && !info.is_mask && !free_stbi &&
        (info.comps == 1 || info.comps == 3 || info.comps == 4) &&
        (uint64_t)info.img_w <= UINT64_MAX / (uint64_t)info.img_h) {
        uint64_t icc_px = (uint64_t)info.img_w * (uint64_t)info.img_h;
        if (icc_px > 0 && icc_px <= BP_ICC_MAX_PIXELS) {
            bp_icc_transform *xform = bp_open_image_icc(doc, arena, img_stm, info.comps);
            if (xform) {
                size_t in_bytes = (size_t)icc_px * (size_t)info.comps;
                size_t out_bytes = (size_t)icc_px * 3u;
                uint8_t *in_buf = NULL;
                const uint8_t *in_src = NULL;
                bool direct = (info.bpc == 8 && info.is_default_decode &&
                               pixels_len >= in_bytes);
                if (direct) {
                    in_src = pixels;
                } else {
                    in_buf = (uint8_t *)malloc(in_bytes);
                    if (in_buf) {
                        bp_icc_expand_raw(pixels, pixels_len, row_bytes, &info,
                                          (size_t)icc_px, in_buf);
                        in_src = in_buf;
                    }
                }
                if (in_src) {
                    icc_rgb_buf = (uint8_t *)malloc(out_bytes);
                    if (icc_rgb_buf &&
                        bp_icc_apply(xform, in_src, (size_t)icc_px, icc_rgb_buf,
                                     out_bytes) == BP_ICC_OK) {
                        icc_info = info;
                        icc_info.cs_type = BP_CS_RGB;
                        icc_info.base_cs = BP_CS_RGB;
                        icc_info.comps = 3;
                        icc_info.bpc = 8;
                        for (int c = 0; c < 4; c++) {
                            icc_info.dmin[c] = 0.0;
                            icc_info.dmax[c] = 1.0;
                        }
                        icc_info.is_default_decode = true;
                        icc_info.is_icc = false;
                        render_raw = icc_rgb_buf;
                        render_raw_len = out_bytes;
                        row_bytes = (size_t)info.img_w * 3u;
                        render_info = &icc_info;
                    } else {
                        free(icc_rgb_buf);
                        icc_rgb_buf = NULL;
                    }
                }
                free(in_buf);
                bp_icc_close(xform);
            }
        }
    } else if (info.is_tint_cs && !info.is_mask && !free_stbi &&
               info.comps > 0 && info.comps <= BP_PAL_MAX_COMPS &&
               (uint64_t)info.img_w <= UINT64_MAX / (uint64_t)info.img_h) {
        uint64_t tpx = (uint64_t)info.img_w * (uint64_t)info.img_h;
        if (tpx > 0 && tpx <= BP_ICC_MAX_PIXELS) {
            bp_val *cs_v = bp_dict_get_resolved(doc, arena, img_stm->u.stream.dict, "ColorSpace");
            bp_pal_cs tcs;
            if (bp_pal_cs_parse(doc, arena, cs_v, &tcs, 0) && tcs.comps == info.comps) {
                size_t out_bytes = (size_t)tpx * 3u;
                icc_rgb_buf = (uint8_t *)malloc(out_bytes);
                if (icc_rgb_buf) {
                    const double max_s = (double)((1u << info.bpc) - 1u);
                    const double inv_s = (max_s > 0.0) ? (1.0 / max_s) : 1.0;
                    const int nc = info.comps;
                    const int bpc = info.bpc;
                    for (int64_t y = 0; y < info.img_h; y++) {
                        size_t roff = (size_t)y * row_bytes;
                        uint8_t *dst = icc_rgb_buf + (size_t)y * (size_t)info.img_w * 3u;
                        for (int64_t x = 0; x < info.img_w; x++) {
                            double vals[BP_PAL_MAX_COMPS];
                            for (int c = 0; c < nc; c++) {
                                double s = 0.0;
                                if (bpc == 8) {
                                    size_t idx = roff + (size_t)x * (size_t)nc + (size_t)c;
                                    if (idx < pixels_len) s = (double)pixels[idx];
                                } else if (bpc == 16) {
                                    size_t idx = roff + ((size_t)x * (size_t)nc + (size_t)c) * 2u;
                                    if (idx + 1 < pixels_len)
                                        s = (double)(((unsigned)pixels[idx] << 8) | pixels[idx + 1]);
                                } else {
                                    size_t bit = ((size_t)x * (size_t)nc + (size_t)c) * (size_t)bpc;
                                    size_t byte_i = roff + (bit >> 3);
                                    if (byte_i < pixels_len) {
                                        unsigned shift = (unsigned)(8 - bpc - (bit & 7u));
                                        unsigned mask = (1u << bpc) - 1u;
                                        s = (double)((pixels[byte_i] >> shift) & mask);
                                    }
                                }
                                double d0 = (c < 4) ? info.dmin[c] : 0.0;
                                double d1 = (c < 4) ? info.dmax[c] : 1.0;
                                vals[c] = d0 + (s * inv_s) * (d1 - d0);
                            }
                            bp_pal_to_rgb(&tcs, vals, nc, dst + (size_t)x * 3u, 0);
                        }
                    }
                    icc_info = info;
                    icc_info.cs_type = BP_CS_RGB;
                    icc_info.base_cs = BP_CS_RGB;
                    icc_info.comps = 3;
                    icc_info.bpc = 8;
                    for (int c = 0; c < 4; c++) {
                        icc_info.dmin[c] = 0.0;
                        icc_info.dmax[c] = 1.0;
                    }
                    icc_info.is_default_decode = true;
                    icc_info.is_tint_cs = false;
                    render_raw = icc_rgb_buf;
                    render_raw_len = out_bytes;
                    row_bytes = (size_t)info.img_w * 3u;
                    render_info = &icc_info;
                }
            }
            bp_pal_cs_destroy(&tcs);
        }
    }
    double step_x = hypot(inv_ctm.a, inv_ctm.c) * (double)native_w;
    double step_y = hypot(inv_ctm.b, inv_ctm.d) * (double)native_h;

    int dst_h = dy1 - dy0;
    int dst_w = dx1 - dx0;
    int nthreads = num_threads > 0 ? num_threads : 1;
    if (nthreads > dst_h) nthreads = dst_h;
    if ((int64_t)dst_w * (int64_t)dst_h < 65536) nthreads = 1;
    if (nthreads > 32) nthreads = 32;

    if (nthreads <= 1) {
        bp_norm_worker_args args = {
            .raw = render_raw, .raw_len = render_raw_len, .row_bytes = row_bytes,
            .info = render_info, .native_w = native_w, .native_h = native_h,
            .smask = smask_on ? &smask : NULL,
            .colorkey = has_colorkey ? colorkey_vals : NULL,
            .ck_raw = ck_raw, .ck_raw_len = ck_raw_len, .ck_row_bytes = ck_row_bytes,
            .ck_info = ck_info, .stencil_fill = { fill_r, fill_g, fill_b },
            .inv_ctm = inv_ctm, .ctm_e = ctm.e, .ctm_f = ctm.f,
            .alpha = alpha, .bm = bm,
            .surf = surf, .dx0 = dx0, .dx1 = dx1, .y_start = dy0, .y_end = dy1,
            .step_x = step_x, .step_y = step_y
        };
        bp_render_normal_worker(&args);
    } else {
        bp_norm_worker_args wargs[32];
        int rows_per = dst_h / nthreads;
        int rem = dst_h % nthreads;
        int cur_y = dy0;
        for (int t = 0; t < nthreads; t++) {
            int span = rows_per + (t < rem ? 1 : 0);
            wargs[t] = (bp_norm_worker_args){
                .raw = render_raw, .raw_len = render_raw_len, .row_bytes = row_bytes,
                .info = render_info, .native_w = native_w, .native_h = native_h,
                .smask = smask_on ? &smask : NULL,
                .colorkey = has_colorkey ? colorkey_vals : NULL,
                .ck_raw = ck_raw, .ck_raw_len = ck_raw_len, .ck_row_bytes = ck_row_bytes,
                .ck_info = ck_info, .stencil_fill = { fill_r, fill_g, fill_b },
                .inv_ctm = inv_ctm, .ctm_e = ctm.e, .ctm_f = ctm.f,
                .alpha = alpha, .bm = bm,
                .surf = surf, .dx0 = dx0, .dx1 = dx1,
                .y_start = cur_y, .y_end = cur_y + span,
                .step_x = step_x, .step_y = step_y
            };
            cur_y += span;
        }
        if (nthreads <= BP_POOL_MAX_WORKERS + 1 && !bp_pool_is_busy()) {
            bp_pool_run_range(nthreads, bp_render_normal_worker, wargs, sizeof(wargs[0]));
        } else {
            pthread_t tids[32];
            bool tok[32] = {0};
            for (int t = 1; t < nthreads; t++) {
                if (bp_pthread_create_small(&tids[t], bp_render_normal_worker, &wargs[t]) == 0) {
                    tok[t] = true;
                } else {
                    bp_render_normal_worker(&wargs[t]);
                }
            }
            bp_render_normal_worker(&wargs[0]);
            for (int t = 1; t < nthreads; t++) {
                if (tok[t]) pthread_join(tids[t], NULL);
            }
        }
    }

    free(icc_rgb_buf);
    if (free_stbi) stbi_image_free(pixels);
    else free(pixels);
    if (smask_on) bp_free_image_mask(&smask);
#if defined(__linux__) && defined(__GLIBC__)
    if (info.is_jpx && doc->mem_budget_bytes > 0 &&
        doc->mem_budget_bytes <= 256u * 1024u * 1024u) {
        (void)malloc_trim(0);
    }
#endif

    return 0;
}

/* Public entry points. The legacy signature paints /ImageMask stencils black;
 * bp_render_image_xobject_fill() lets the content renderer supply the current
 * nonstroking fill colour for stencil image XObjects. */
int bp_render_image_xobject(bp_doc *doc, bp_arena *arena, const bp_val *img_stm,
                            bp_mat ctm, float alpha, bp_blend_mode bm,
                            bp_surface *surf, int num_threads) {
    return bp_render_image_xobject_impl(doc, arena, img_stm, ctm, alpha, bm, surf,
                                         num_threads, 0.0f, 0.0f, 0.0f);
}

int bp_render_image_xobject_fill(bp_doc *doc, bp_arena *arena, const bp_val *img_stm,
                                 bp_mat ctm, float alpha, bp_blend_mode bm,
                                 bp_surface *surf, int num_threads,
                                 float fill_r, float fill_g, float fill_b) {
    bp_surface_ensure_bg(surf);
    return bp_render_image_xobject_impl(doc, arena, img_stm, ctm, alpha, bm, surf,
                                         num_threads, fill_r, fill_g, fill_b);
}
