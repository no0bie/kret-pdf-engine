/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_PAR_FLATE_H
#define BP_PAR_FLATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Callback invoked IN PARALLEL across worker threads for each resolved chunk in a wave.
 * global_off: exact uncompressed byte offset from the start of the stream.
 * data, len:  resolved uncompressed bytes for this chunk (valid until callback returns).
 * Return 0 on success, non-zero to abort stream. */
typedef int (*bp_par_flate_chunk_fn)(int thread_idx, uint64_t global_off,
                                     const uint8_t *data, size_t len, void *ctx);

/* Optional callback invoked on the coordinating thread at the end of each wave
 * (after all parallel on_chunk callbacks for that wave have finished).
 * total_out_so_far: exact cumulative uncompressed bytes decoded across all waves so far. */
typedef int (*bp_par_flate_wave_fn)(uint64_t total_out_so_far, void *ctx);

typedef struct bp_par_flate_opts {
    const uint8_t *src;      /* Non-NULL if reading from memory */
    int fd;                  /* >= 0 if reading via pread */
    size_t file_off;         /* Stream start offset in fd */
    size_t src_len;          /* Total compressed zlib stream length */
    bool use_pread;
    bool work_steal;         /* True if on_chunk(tid, ...) may be called multiple times per tid per wave */
    bool pass_chunk_idx;     /* If true, pass wave chunk index k (0..63) instead of worker tid to on_chunk */
    int num_threads;         /* Desired worker threads (clamped to 1..32) */
    size_t chunk_comp_bytes; /* Compressed bytes per thread per wave (0 -> default 2 MiB) */
    size_t stream_slice_align; /* Optional >0: stream resolved chunks in L2-hot aligned slices */
    bp_par_flate_chunk_fn on_chunk;
    bp_par_flate_wave_fn  on_wave;
    void *ctx;
} bp_par_flate_opts;

/* Wave-based parallel RFC 1951 DEFLATE decompressor (for standard zlib streams).
 * Returns:
 *   0 on success (entire stream decoded),
 *   1 if stream is not suitable for parallel decode (caller should fallback cleanly),
 *  -1 on error or callback abort. */
int bp_par_flate_run(const bp_par_flate_opts *opts, uint64_t *total_out_bytes);

/* Fast single-thread pure-u8 RFC 1951 zlib decompressor into a caller-supplied buffer.
 * Returns:
 *   0 on success (*out_len set to exact uncompressed byte count),
 *   1 if the buffer is too small or stream uses an uncommon variant (caller falls back to libz),
 *  -1 on corrupt input. */
int bp_fast_zlib_inflate_into(const uint8_t *src, size_t src_len,
                              uint8_t *dst, size_t dst_cap, size_t *out_len);

#endif /* BP_PAR_FLATE_H */
