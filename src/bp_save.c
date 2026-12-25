/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_save.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static void save_set_err(char *err_buf, size_t err_cap, const char *msg) {
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "unknown error");
    }
}

void bp_buf_init(bp_buf *b, size_t init_cap) {
    memset(b, 0, sizeof(*b));
    if (init_cap > 0) {
        b->data = (uint8_t *)malloc(init_cap);
        if (b->data) b->cap = init_cap;
        else b->oom = true;
    }
}

void bp_buf_free(bp_buf *b) {
    if (!b) return;
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

bool bp_buf_reserve(bp_buf *b, size_t add) {
    if (b->oom) return false;
    if (add > SIZE_MAX - b->len) { b->oom = true; return false; }
    size_t need = b->len + add;
    if (need <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 4096u;
    while (nc < need) {
        if (nc > SIZE_MAX / 2u) { nc = need; break; }
        nc *= 2u;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, nc);
    if (!p) { b->oom = true; return false; }
    b->data = p;
    b->cap = nc;
    return true;
}

bool bp_buf_append(bp_buf *b, const void *src, size_t n) {
    if (n == 0) return !b->oom;
    if (!bp_buf_reserve(b, n)) return false;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return true;
}

bool bp_buf_puts(bp_buf *b, const char *s) {
    return s ? bp_buf_append(b, s, strlen(s)) : !b->oom;
}

bool bp_buf_putc(bp_buf *b, char c) {
    return bp_buf_append(b, &c, 1);
}

bool bp_buf_printf(bp_buf *b, const char *fmt, ...) {
    if (b->oom) return false;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); b->oom = true; return false; }
    if (!bp_buf_reserve(b, (size_t)n + 1u)) { va_end(ap2); return false; }
    vsnprintf((char *)(b->data + b->len), (size_t)n + 1u, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
    return true;
}

static bool is_name_regular(unsigned char c) {
    if (c < 0x21 || c > 0x7E) return false;
    switch (c) {
        case '#': case '(': case ')': case '<': case '>':
        case '[': case ']': case '{': case '}': case '/': case '%':
            return false;
        default:
            return true;
    }
}

void bp_buf_append_pdf_name(bp_buf *b, const char *name) {
    bp_buf_putc(b, '/');
    if (!name) return;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (is_name_regular(*p)) bp_buf_putc(b, (char)*p);
        else bp_buf_printf(b, "#%02X", (unsigned)*p);
    }
}

void bp_buf_append_pdf_str(bp_buf *b, const uint8_t *s, size_t len) {
    bp_buf_putc(b, '(');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = s[i];
        if (c == '(' || c == ')' || c == '\\') {
            bp_buf_putc(b, '\\');
            bp_buf_putc(b, (char)c);
        } else if (c == '\r') {
            bp_buf_puts(b, "\\r");
        } else if (c == '\n') {
            bp_buf_puts(b, "\\n");
        } else if (c < 0x20 || c >= 0x7F) {
            bp_buf_printf(b, "\\%03o", (unsigned)c);
        } else {
            bp_buf_putc(b, (char)c);
        }
    }
    bp_buf_putc(b, ')');
}

void bp_buf_append_pdf_hex(bp_buf *b, const uint8_t *s, size_t len) {
    static const char hex[] = "0123456789ABCDEF";
    bp_buf_putc(b, '<');
    if (bp_buf_reserve(b, len * 2u + 1u)) {
        for (size_t i = 0; i < len; i++) {
            b->data[b->len++] = (uint8_t)hex[s[i] >> 4];
            b->data[b->len++] = (uint8_t)hex[s[i] & 0x0F];
        }
    }
    bp_buf_putc(b, '>');
}

void bp_buf_append_val(bp_buf *b, const bp_doc *doc, const bp_val *v) {
    if (!v) { bp_buf_puts(b, "null"); return; }
    switch (v->type) {
        case BP_VAL_NULL:
            bp_buf_puts(b, "null");
            break;
        case BP_VAL_BOOL:
            bp_buf_puts(b, v->u.b ? "true" : "false");
            break;
        case BP_VAL_INT:
            bp_buf_printf(b, "%lld", (long long)v->u.i);
            break;
        case BP_VAL_REAL: {
            double r = v->u.r;
            if (!isfinite(r)) r = 0.0;
            bp_buf_printf(b, "%.6g", r);
            break;
        }
        case BP_VAL_NAME:
            bp_buf_append_pdf_name(b, v->u.str.s);
            break;
        case BP_VAL_STR: {
            bool bin = false;
            for (size_t i = 0; i < v->u.str.len; i++) {
                unsigned char c = (unsigned char)v->u.str.s[i];
                if (c < 0x09 || (c > 0x0D && c < 0x20) || c >= 0x7F) { bin = true; break; }
            }
            if (bin) bp_buf_append_pdf_hex(b, (const uint8_t *)v->u.str.s, v->u.str.len);
            else bp_buf_append_pdf_str(b, (const uint8_t *)v->u.str.s, v->u.str.len);
            break;
        }
        case BP_VAL_REF:
            bp_buf_printf(b, "%d %d R", v->u.ref.num, v->u.ref.gen);
            break;
        case BP_VAL_ARRAY:
            bp_buf_putc(b, '[');
            for (int i = 0; i < v->u.arr.len; i++) {
                if (i > 0) bp_buf_putc(b, ' ');
                bp_buf_append_val(b, doc, v->u.arr.items[i]);
            }
            bp_buf_putc(b, ']');
            break;
        case BP_VAL_DICT:
            bp_buf_puts(b, "<<");
            for (int i = 0; i < v->u.dict.len; i++) {
                bp_buf_putc(b, ' ');
                bp_buf_append_pdf_name(b, v->u.dict.kvs[i].key);
                bp_buf_putc(b, ' ');
                bp_buf_append_val(b, doc, v->u.dict.kvs[i].val);
            }
            bp_buf_puts(b, " >>");
            break;
        case BP_VAL_STREAM: {
            const uint8_t *raw = v->u.stream.mem_data;
            if (!raw && doc && doc->data &&
                v->u.stream.data_off + v->u.stream.data_len <= doc->data_len) {
                raw = doc->data + v->u.stream.data_off;
            }
            bp_buf_append_val(b, doc, v->u.stream.dict);
            bp_buf_puts(b, "\nstream\n");
            if (raw && v->u.stream.data_len > 0) {
                bp_buf_append(b, raw, v->u.stream.data_len);
            }
            bp_buf_puts(b, "\nendstream");
            break;
        }
    }
}

void bp_buf_append_dict_patched(bp_buf *b, const bp_doc *doc, const bp_val *dict,
                                const bp_dict_override *ov, int n_ov) {
    bp_buf_puts(b, "<<");
    if (dict && dict->type == BP_VAL_DICT) {
        for (int i = 0; i < dict->u.dict.len; i++) {
            const char *k = dict->u.dict.kvs[i].key;
            bool overridden = false;
            for (int j = 0; j < n_ov; j++) {
                if (strcmp(k, ov[j].key) == 0) { overridden = true; break; }
            }
            if (overridden) continue;
            bp_buf_putc(b, ' ');
            bp_buf_append_pdf_name(b, k);
            bp_buf_putc(b, ' ');
            bp_buf_append_val(b, doc, dict->u.dict.kvs[i].val);
        }
    }
    for (int j = 0; j < n_ov; j++) {
        if (!ov[j].raw_pdf) continue;
        bp_buf_putc(b, ' ');
        bp_buf_append_pdf_name(b, ov[j].key);
        bp_buf_putc(b, ' ');
        bp_buf_puts(b, ov[j].raw_pdf);
    }
    bp_buf_puts(b, " >>");
}

bool bp_inc_init(bp_inc_writer *w, const bp_doc *doc, char *err_buf, size_t err_cap) {
    memset(w, 0, sizeof(*w));
    if (!doc || !doc->data || doc->data_len == 0) {
        save_set_err(err_buf, err_cap, "Invalid document");
        return false;
    }
    if (doc->encrypted) {
        save_set_err(err_buf, err_cap, "Incremental saving/signing of encrypted PDFs is not supported");
        return false;
    }
    w->doc = doc;
    w->next_obj_num = (doc->xref_cap > 0) ? doc->xref_cap : 1;
    bp_buf_init(&w->buf, doc->data_len + 8192u);
    if (!bp_buf_append(&w->buf, doc->data, doc->data_len)) {
        save_set_err(err_buf, err_cap, "Out of memory");
        bp_inc_free(w);
        return false;
    }
    if (w->buf.len > 0 && w->buf.data[w->buf.len - 1] != '\n') {
        bp_buf_putc(&w->buf, '\n');
    }
    return !w->buf.oom;
}

void bp_inc_free(bp_inc_writer *w) {
    if (!w) return;
    bp_buf_free(&w->buf);
    free(w->entries);
    memset(w, 0, sizeof(*w));
}

int bp_inc_alloc_obj(bp_inc_writer *w) {
    return w->next_obj_num++;
}

static bool inc_record(bp_inc_writer *w, int obj_num, size_t offset) {
    for (int i = 0; i < w->n_entries; i++) {
        if (w->entries[i].obj_num == obj_num) {
            w->entries[i].offset = offset;
            return true;
        }
    }
    if (w->n_entries >= w->cap_entries) {
        int nc = w->cap_entries ? w->cap_entries * 2 : 32;
        bp_inc_entry *p = (bp_inc_entry *)realloc(w->entries, (size_t)nc * sizeof(*p));
        if (!p) { w->buf.oom = true; return false; }
        w->entries = p;
        w->cap_entries = nc;
    }
    w->entries[w->n_entries].obj_num = obj_num;
    w->entries[w->n_entries].offset = offset;
    w->n_entries++;
    if (obj_num >= w->next_obj_num) w->next_obj_num = obj_num + 1;
    return true;
}

bool bp_inc_begin_obj(bp_inc_writer *w, int obj_num) {
    size_t off = w->buf.len;
    if (!inc_record(w, obj_num, off)) return false;
    return bp_buf_printf(&w->buf, "%d 0 obj\n", obj_num);
}

bool bp_inc_end_obj(bp_inc_writer *w) {
    return bp_buf_puts(&w->buf, "\nendobj\n");
}

bool bp_inc_write_dict_obj(bp_inc_writer *w, int obj_num, const bp_val *orig_dict,
                           const bp_dict_override *ov, int n_ov) {
    if (!bp_inc_begin_obj(w, obj_num)) return false;
    bp_buf_append_dict_patched(&w->buf, w->doc, orig_dict, ov, n_ov);
    return bp_inc_end_obj(w);
}

bool bp_inc_write_stream_obj(bp_inc_writer *w, int obj_num, const char *extra_dict_entries,
                             const uint8_t *stream_data, size_t stream_len) {
    if (!bp_inc_begin_obj(w, obj_num)) return false;
    bp_buf_printf(&w->buf, "<< /Length %zu", stream_len);
    if (extra_dict_entries && extra_dict_entries[0]) {
        bp_buf_putc(&w->buf, ' ');
        bp_buf_puts(&w->buf, extra_dict_entries);
    }
    bp_buf_puts(&w->buf, " >>\nstream\n");
    if (stream_data && stream_len > 0) bp_buf_append(&w->buf, stream_data, stream_len);
    bp_buf_puts(&w->buf, "\nendstream");
    return bp_inc_end_obj(w);
}

static int cmp_inc_entry(const void *a, const void *b) {
    const bp_inc_entry *ea = (const bp_inc_entry *)a;
    const bp_inc_entry *eb = (const bp_inc_entry *)b;
    return (ea->obj_num > eb->obj_num) - (ea->obj_num < eb->obj_num);
}

static void put_be64(uint8_t out[8], uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        out[i] = (uint8_t)(v & 0xFFu);
        v >>= 8;
    }
}

bool bp_inc_finish(bp_inc_writer *w, int root_obj_num) {
    if (w->buf.oom) return false;
    if (root_obj_num <= 0) root_obj_num = w->doc->root_obj_num;

    if (!w->doc->last_xref_is_stream) {
        if (w->n_entries > 1) {
            qsort(w->entries, (size_t)w->n_entries, sizeof(w->entries[0]), cmp_inc_entry);
        }
        size_t xref_off = w->buf.len;
        bp_buf_puts(&w->buf, "xref\n");
        int i = 0;
        while (i < w->n_entries) {
            int start = w->entries[i].obj_num;
            int j = i + 1;
            while (j < w->n_entries && w->entries[j].obj_num == start + (j - i)) j++;
            bp_buf_printf(&w->buf, "%d %d\n", start, j - i);
            for (int k = i; k < j; k++) {
                bp_buf_printf(&w->buf, "%010zu 00000 n \n", w->entries[k].offset);
            }
            i = j;
        }
        bp_buf_printf(&w->buf, "trailer\n<< /Size %d /Root %d 0 R /Prev %lld >>\n",
                      w->next_obj_num, root_obj_num, (long long)w->doc->last_startxref);
        bp_buf_printf(&w->buf, "startxref\n%zu\n%%%%EOF\n", xref_off);
    } else {
        /* Append an uncompressed /Type /XRef stream to match xref-stream base PDFs. */
        int xref_obj = bp_inc_alloc_obj(w);
        size_t xref_off = w->buf.len;
        if (!inc_record(w, xref_obj, xref_off)) return false;
        qsort(w->entries, (size_t)w->n_entries, sizeof(w->entries[0]), cmp_inc_entry);

        bp_buf idx_buf, stm_buf;
        bp_buf_init(&idx_buf, 128);
        bp_buf_init(&stm_buf, (size_t)w->n_entries * 11u);

        int i = 0;
        while (i < w->n_entries) {
            int start = w->entries[i].obj_num;
            int j = i + 1;
            while (j < w->n_entries && w->entries[j].obj_num == start + (j - i)) j++;
            if (idx_buf.len > 0) bp_buf_putc(&idx_buf, ' ');
            bp_buf_printf(&idx_buf, "%d %d", start, j - i);
            for (int k = i; k < j; k++) {
                uint8_t row[11];
                row[0] = 1; /* type 1: uncompressed indirect object */
                put_be64(row + 1, (uint64_t)w->entries[k].offset);
                row[9] = 0;
                row[10] = 0;
                bp_buf_append(&stm_buf, row, 11);
            }
            i = j;
        }
        bp_buf_putc(&idx_buf, '\0');

        bp_buf_printf(&w->buf,
                      "%d 0 obj\n<< /Type /XRef /Size %d /W [1 8 2] /Index [%s] "
                      "/Root %d 0 R /Prev %lld /Length %zu >>\nstream\n",
                      xref_obj, w->next_obj_num,
                      idx_buf.data ? (const char *)idx_buf.data : "",
                      root_obj_num, (long long)w->doc->last_startxref, stm_buf.len);
        bp_buf_append(&w->buf, stm_buf.data, stm_buf.len);
        bp_buf_puts(&w->buf, "\nendstream\nendobj\n");
        bp_buf_printf(&w->buf, "startxref\n%zu\n%%%%EOF\n", xref_off);

        bp_buf_free(&idx_buf);
        bp_buf_free(&stm_buf);
    }

    return !w->buf.oom;
}

bool bp_write_file_bytes(const char *path, const uint8_t *data, size_t len,
                         char *err_buf, size_t err_cap) {
    if (!path || !path[0]) {
        save_set_err(err_buf, err_cap, "Invalid output path");
        return false;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        save_set_err(err_buf, err_cap, "Cannot open output file for writing");
        return false;
    }
    bool ok = (len == 0) || (fwrite(data, 1, len, f) == len);
    if (fclose(f) != 0) ok = false;
    if (!ok) save_set_err(err_buf, err_cap, "Failed writing output file");
    return ok;
}

void bp_free_buffer(void *buf) {
    free(buf);
}
