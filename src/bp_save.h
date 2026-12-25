/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef BP_SAVE_H
#define BP_SAVE_H

#include "bp_internal.h"
#include <stdarg.h>

typedef struct bp_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool oom;
} bp_buf;

void bp_buf_init(bp_buf *b, size_t init_cap);
void bp_buf_free(bp_buf *b);
bool bp_buf_reserve(bp_buf *b, size_t add);
bool bp_buf_append(bp_buf *b, const void *src, size_t n);
bool bp_buf_puts(bp_buf *b, const char *s);
bool bp_buf_putc(bp_buf *b, char c);
bool bp_buf_printf(bp_buf *b, const char *fmt, ...);

/* PDF literal serialization helpers */
void bp_buf_append_pdf_name(bp_buf *b, const char *name);
void bp_buf_append_pdf_str(bp_buf *b, const uint8_t *s, size_t len);
void bp_buf_append_pdf_hex(bp_buf *b, const uint8_t *s, size_t len);
void bp_buf_append_val(bp_buf *b, const bp_doc *doc, const bp_val *v);

/* Serialize a dictionary with optional key replacements/additions/deletions.
 * overrides[i].raw_pdf == NULL deletes overrides[i].key from the output dict;
 * non-NULL replaces or adds it with the given raw PDF value tokens. */
typedef struct bp_dict_override {
    const char *key;
    const char *raw_pdf;
} bp_dict_override;

void bp_buf_append_dict_patched(bp_buf *b, const bp_doc *doc, const bp_val *dict,
                                const bp_dict_override *ov, int n_ov);

typedef struct bp_inc_entry {
    int obj_num;
    size_t offset;
} bp_inc_entry;

typedef struct bp_inc_writer {
    const bp_doc *doc;
    bp_buf buf;
    int next_obj_num;
    bp_inc_entry *entries;
    int n_entries;
    int cap_entries;
} bp_inc_writer;

bool bp_inc_init(bp_inc_writer *w, const bp_doc *doc, char *err_buf, size_t err_cap);
void bp_inc_free(bp_inc_writer *w);
int  bp_inc_alloc_obj(bp_inc_writer *w);
bool bp_inc_begin_obj(bp_inc_writer *w, int obj_num);
bool bp_inc_end_obj(bp_inc_writer *w);
bool bp_inc_write_dict_obj(bp_inc_writer *w, int obj_num, const bp_val *orig_dict,
                           const bp_dict_override *ov, int n_ov);
bool bp_inc_write_stream_obj(bp_inc_writer *w, int obj_num, const char *extra_dict_entries,
                             const uint8_t *stream_data, size_t stream_len);
bool bp_inc_finish(bp_inc_writer *w, int root_obj_num);

/* Write bytes to disk safely */
bool bp_write_file_bytes(const char *path, const uint8_t *data, size_t len,
                         char *err_buf, size_t err_cap);

/* Helper shared with bp_sig.c to emit all staged form edits into an incremental writer */
bool bp_form_apply_edits_to_writer(bp_doc *doc, bp_inc_writer *w,
                                   char *err_buf, size_t err_cap);

#endif /* BP_SAVE_H */
