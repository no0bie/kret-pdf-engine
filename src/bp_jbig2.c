/* SPDX-License-Identifier: AGPL-3.0-only */
/* Bounded JBIG2 image decoder for PDF /JBIG2Decode streams. See bp_jbig2.h. */
#include "bp_jbig2.h"

#ifdef BP_HAVE_JBIG2DEC

#include <jbig2.h>
#include <stddef.h>

/* Feed the decoder in modest chunks so jbig2dec's input buffer stays small
 * even when the page or globals stream itself is large. */
#define BP_JBIG2_FEED_CHUNK ((size_t)64u * 1024u)

/* Every decoder allocation is prefixed with this header. It stores the total
 * block size for the accounting and aligns the payload for any C type. */
typedef union bp_jbig2_block {
    struct {
        size_t total;
    } s;
    max_align_t align;
} bp_jbig2_block;

typedef struct {
    Jbig2Allocator alloc; /* must be first: jbig2dec passes a pointer to it */
    size_t used;
    size_t limit;
    bool alloc_failed;
    bool fatal;
} bp_jbig2_state;

static void *bp_jbig2_alloc(Jbig2Allocator *allocator, size_t size) {
    bp_jbig2_state *st = (bp_jbig2_state *)allocator;
    if (size == 0) return NULL; /* jbig2dec's own CLI allocator does the same */
    if (size > SIZE_MAX - sizeof(bp_jbig2_block)) {
        st->alloc_failed = true;
        return NULL;
    }
    size_t total = sizeof(bp_jbig2_block) + size;
    if (st->used > st->limit || total > st->limit - st->used) {
        st->alloc_failed = true;
        return NULL;
    }
    bp_jbig2_block *block = (bp_jbig2_block *)malloc(total);
    if (!block) {
        st->alloc_failed = true;
        return NULL;
    }
    block->s.total = total;
    st->used += total;
    return (void *)(block + 1);
}

static void bp_jbig2_free(Jbig2Allocator *allocator, void *p) {
    bp_jbig2_state *st = (bp_jbig2_state *)allocator;
    if (!p) return;
    bp_jbig2_block *block = ((bp_jbig2_block *)p) - 1;
    size_t total = block->s.total;
    if (total <= st->used) st->used -= total;
    free(block);
}

static void *bp_jbig2_realloc(Jbig2Allocator *allocator, void *p, size_t size) {
    bp_jbig2_state *st = (bp_jbig2_state *)allocator;
    if (!p) return bp_jbig2_alloc(allocator, size);
    if (size == 0) {
        bp_jbig2_free(allocator, p);
        return NULL;
    }
    if (size > SIZE_MAX - sizeof(bp_jbig2_block)) {
        st->alloc_failed = true;
        return NULL;
    }
    bp_jbig2_block *block = ((bp_jbig2_block *)p) - 1;
    size_t old_total = block->s.total;
    size_t total = sizeof(bp_jbig2_block) + size;
    if (old_total > st->used) {
        st->alloc_failed = true;
        return NULL;
    }
    size_t other = st->used - old_total;
    if (total > st->limit || other > st->limit - total) {
        st->alloc_failed = true;
        return NULL;
    }
    bp_jbig2_block *moved = (bp_jbig2_block *)realloc(block, total);
    if (!moved) {
        st->alloc_failed = true;
        return NULL;
    }
    moved->s.total = total;
    st->used = other + total;
    return (void *)(moved + 1);
}

/* Suppress jbig2dec's default stderr diagnostics and remember fatal errors. */
static void bp_jbig2_error(void *data, const char *msg, Jbig2Severity severity,
                           uint32_t seg_idx) {
    (void)msg;
    (void)seg_idx;
    bp_jbig2_state *st = (bp_jbig2_state *)data;
    if (severity >= JBIG2_SEVERITY_FATAL) st->fatal = true;
}

static bool bp_jbig2_feed(Jbig2Ctx *ctx, const uint8_t *data, size_t len,
                          bp_jbig2_state *st) {
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > BP_JBIG2_FEED_CHUNK) chunk = BP_JBIG2_FEED_CHUNK;
        if (jbig2_data_in(ctx, data + off, chunk) < 0) return false;
        off += chunk;
        if (st->alloc_failed || st->fatal) return false;
    }
    return true;
}

uint8_t *bp_jbig2_decode(const uint8_t *data, size_t len, int width, int height,
                         const uint8_t *globals, size_t globals_len) {
    if (!data || len == 0 || len > BP_JBIG2_MAX_INPUT_BYTES) return NULL;
    if (width <= 0 || height <= 0 || width > BP_JBIG2_MAX_DIM ||
        height > BP_JBIG2_MAX_DIM) {
        return NULL;
    }
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    if (pixels > BP_JBIG2_MAX_PIXELS) return NULL;
    size_t stride = ((size_t)width + 7u) / 8u;
    if ((uint64_t)stride * (uint64_t)height > (uint64_t)BP_JBIG2_MAX_OUTPUT_BYTES) {
        return NULL;
    }
    if (globals_len > 0) {
        if (!globals || globals_len > BP_JBIG2_MAX_INPUT_BYTES) return NULL;
    } else {
        globals = NULL; /* non-NULL with zero length means no globals */
    }
    size_t out_len = stride * (size_t)height; /* bounds checked above */

    bp_jbig2_state st;
    memset(&st, 0, sizeof(st));
    st.alloc.alloc = bp_jbig2_alloc;
    st.alloc.free = bp_jbig2_free;
    st.alloc.realloc = bp_jbig2_realloc;
    st.limit = BP_JBIG2_MAX_MEMORY_BYTES;

    Jbig2Ctx *globals_ctx = NULL;
    Jbig2GlobalCtx *global_ctx = NULL;
    Jbig2Ctx *ctx = NULL;
    Jbig2Image *image = NULL;
    uint8_t *out = NULL;

    if (globals) {
        globals_ctx = jbig2_ctx_new(&st.alloc, JBIG2_OPTIONS_EMBEDDED, NULL,
                                    bp_jbig2_error, &st);
        if (!globals_ctx || st.alloc_failed || st.fatal) goto done;
        if (!bp_jbig2_feed(globals_ctx, globals, globals_len, &st)) goto done;
        Jbig2GlobalCtx *made = jbig2_make_global_ctx(globals_ctx);
        if (!made) goto done;
        global_ctx = made;
        globals_ctx = NULL; /* owned by global_ctx now */
    }

    ctx = jbig2_ctx_new(&st.alloc, JBIG2_OPTIONS_EMBEDDED, global_ctx,
                        bp_jbig2_error, &st);
    if (!ctx || st.alloc_failed || st.fatal) goto done;
    if (!bp_jbig2_feed(ctx, data, len, &st)) goto done;
    if (jbig2_complete_page(ctx) < 0) goto done;
    if (st.alloc_failed || st.fatal) goto done;
    image = jbig2_page_out(ctx);
    if (!image || st.alloc_failed || st.fatal) goto done;
    if (image->width != (uint32_t)width || image->height != (uint32_t)height) goto done;
    if (!image->data || image->stride < stride) goto done;

    out = (uint8_t *)malloc(out_len);
    if (!out) goto done;

    /* jbig2dec returns JBIG2 foreground bits (1 = black/foreground). PDF 1-bit
     * image samples are the opposite: 0 = black, 1 = white. Invert each valid
     * pixel and clear the unused tail bits so every row is cleanly byte-packed. */
    unsigned tail_bits = (unsigned)width & 7u;
    uint8_t tail_mask = tail_bits ? (uint8_t)(0xffu << (8u - tail_bits)) : 0xffu;
    for (int y = 0; y < height; y++) {
        const uint8_t *src = image->data + (size_t)(uint32_t)y * image->stride;
        uint8_t *dst = out + (size_t)y * stride;
        for (size_t x = 0; x < stride; x++) dst[x] = (uint8_t)~src[x];
        dst[stride - 1] &= tail_mask;
    }

done:
    if (image) jbig2_release_page(ctx, image);
    if (ctx) jbig2_ctx_free(ctx);
    if (global_ctx) jbig2_global_ctx_free(global_ctx);
    else if (globals_ctx) jbig2_ctx_free(globals_ctx);
    return out;
}

#else /* !BP_HAVE_JBIG2DEC */

uint8_t *bp_jbig2_decode(const uint8_t *data, size_t len, int width, int height,
                         const uint8_t *globals, size_t globals_len) {
    (void)data;
    (void)len;
    (void)width;
    (void)height;
    (void)globals;
    (void)globals_len;
    return NULL;
}

#endif /* BP_HAVE_JBIG2DEC */
