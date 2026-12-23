/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_save.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct bp_staged_edit {
    char *field_name;
    char *value;
} bp_staged_edit;

struct bp_form_edits {
    bp_staged_edit *items;
    int len;
    int cap;
};

static void form_set_err(char *err_buf, size_t err_cap, const char *msg) {
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "unknown error");
    }
}

static char *xstrdup_n(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *xstrdup(const char *s) {
    return s ? xstrdup_n(s, strlen(s)) : xstrdup_n("", 0);
}

static int ci_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Decode a PDF text string (UTF-16BE with BOM or PDFDocEncoding/UTF-8) to UTF-8. */
static char *pdf_str_to_utf8(const bp_val *v) {
    if (!v) return xstrdup("");
    if (v->type == BP_VAL_NAME) return xstrdup(v->u.str.s ? v->u.str.s : "");
    if (v->type != BP_VAL_STR) return xstrdup("");
    const uint8_t *s = (const uint8_t *)v->u.str.s;
    size_t len = v->u.str.len;
    if (!s || len == 0) return xstrdup("");

    /* UTF-16BE with BOM */
    if (len >= 2 && s[0] == 0xFE && s[1] == 0xFF) {
        bp_buf out;
        bp_buf_init(&out, len * 2);
        for (size_t i = 2; i + 1 < len; i += 2) {
            uint32_t cp = ((uint32_t)s[i] << 8) | (uint32_t)s[i + 1];
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 3 < len) {
                uint32_t lo = ((uint32_t)s[i + 2] << 8) | (uint32_t)s[i + 3];
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                    i += 2;
                }
            }
            if (cp < 0x80) {
                bp_buf_putc(&out, (char)cp);
            } else if (cp < 0x800) {
                bp_buf_putc(&out, (char)(0xC0 | (cp >> 6)));
                bp_buf_putc(&out, (char)(0x80 | (cp & 0x3F)));
            } else if (cp < 0x10000) {
                bp_buf_putc(&out, (char)(0xE0 | (cp >> 12)));
                bp_buf_putc(&out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                bp_buf_putc(&out, (char)(0x80 | (cp & 0x3F)));
            } else {
                bp_buf_putc(&out, (char)(0xF0 | (cp >> 18)));
                bp_buf_putc(&out, (char)(0x80 | ((cp >> 12) & 0x3F)));
                bp_buf_putc(&out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                bp_buf_putc(&out, (char)(0x80 | (cp & 0x3F)));
            }
        }
        bp_buf_putc(&out, '\0');
        return (char *)out.data;
    }
    /* UTF-8 BOM */
    if (len >= 3 && s[0] == 0xEF && s[1] == 0xBB && s[2] == 0xBF) {
        return xstrdup_n((const char *)(s + 3), len - 3);
    }
    return xstrdup_n((const char *)s, len);
}

void bp_form_edits_destroy(bp_doc *doc) {
    if (!doc || !doc->form_edits) return;
    struct bp_form_edits *fe = doc->form_edits;
    for (int i = 0; i < fe->len; i++) {
        free(fe->items[i].field_name);
        free(fe->items[i].value);
    }
    free(fe->items);
    free(fe);
    doc->form_edits = NULL;
}

static const char *find_staged_value(const bp_doc *doc, const char *name) {
    if (!doc || !doc->form_edits || !name) return NULL;
    const struct bp_form_edits *fe = doc->form_edits;
    for (int i = 0; i < fe->len; i++) {
        if (strcmp(fe->items[i].field_name, name) == 0) return fe->items[i].value;
    }
    return NULL;
}

/* Internal field descriptor collected while walking /AcroForm /Fields */
typedef struct form_node {
    char *name;
    bp_form_field_type type;
    char *value;
    char *on_state;
    char **options;
    int option_count;
    uint32_t flags;
    int page_idx;
    double x0, y0, x1, y1;     /* normalized [0..1] */
    double rect[4];            /* raw PDF user-space [llx, lly, urx, ury] */
    bool has_rect;
    int field_obj_num;         /* indirect obj_num of field dict */
    int widget_obj_num;        /* indirect obj_num of widget dict (same if merged) */
    int *kid_widget_objs;      /* for radio/split fields with multiple widgets */
    int n_kid_widgets;
} form_node;

typedef struct form_list {
    form_node *items;
    int len;
    int cap;
} form_list;

static void form_list_free(form_list *fl) {
    for (int i = 0; i < fl->len; i++) {
        free(fl->items[i].name);
        free(fl->items[i].value);
        free(fl->items[i].on_state);
        for (int j = 0; j < fl->items[i].option_count; j++) free(fl->items[i].options[j]);
        free(fl->items[i].options);
        free(fl->items[i].kid_widget_objs);
    }
    free(fl->items);
    memset(fl, 0, sizeof(*fl));
}

static form_node *form_list_push(form_list *fl) {
    if (fl->len >= fl->cap) {
        int nc = fl->cap ? fl->cap * 2 : 16;
        form_node *p = (form_node *)realloc(fl->items, (size_t)nc * sizeof(*p));
        if (!p) return NULL;
        fl->items = p;
        fl->cap = nc;
    }
    form_node *n = &fl->items[fl->len++];
    memset(n, 0, sizeof(*n));
    n->page_idx = -1;
    return n;
}

/* Map a widget object number or /P page object number to 0-based page_idx */
static int find_page_index_for_widget(bp_doc *doc, bp_arena *arena,
                                      const bp_val *widget_dict, int widget_obj_num) {
    bp_val *p_ref = bp_dict_get(widget_dict, "P");
    int target_page_obj = (p_ref && p_ref->type == BP_VAL_REF) ? p_ref->u.ref.num : -1;
    int npages = bp_page_count(doc);
    for (int i = 0; i < npages; i++) {
        bp_page_resolved pi;
        if (bp_resolve_page(doc, arena, i, &pi) != 0) continue;
        if (target_page_obj > 0 && pi.page_obj_num == target_page_obj) return i;
        if (target_page_obj <= 0 && widget_obj_num > 0 && pi.page_dict) {
            bp_val *annots = bp_dict_get_resolved(doc, arena, pi.page_dict, "Annots");
            if (annots && annots->type == BP_VAL_ARRAY) {
                for (int k = 0; k < annots->u.arr.len; k++) {
                    bp_val *a = annots->u.arr.items[k];
                    if (a && a->type == BP_VAL_REF && a->u.ref.num == widget_obj_num) {
                        return i;
                    }
                }
            }
        }
    }
    return -1;
}

static void extract_on_state(bp_doc *doc, bp_arena *arena, const bp_val *widget_dict,
                             char **out_on_state) {
    if (*out_on_state) return;
    bp_val *ap = bp_dict_get_resolved(doc, arena, widget_dict, "AP");
    if (!ap || ap->type != BP_VAL_DICT) return;
    bp_val *n_ap = bp_dict_get_resolved(doc, arena, ap, "N");
    if (!n_ap || n_ap->type != BP_VAL_DICT) return;
    for (int i = 0; i < n_ap->u.dict.len; i++) {
        const char *k = n_ap->u.dict.kvs[i].key;
        if (k && strcmp(k, "Off") != 0) {
            *out_on_state = xstrdup(k);
            return;
        }
    }
}

static void normalize_widget_rect(bp_doc *doc, int page_idx, const double rect[4],
                                  double *x0, double *y0, double *x1, double *y1) {
    *x0 = *y0 = *x1 = *y1 = 0.0;
    if (page_idx < 0) return;
    bp_page_box pb;
    if (bp_page_info(doc, page_idx, &pb) != 0) return;
    double pw = pb.x1 - pb.x0;
    double ph = pb.y1 - pb.y0;
    if (pw <= 0.0 || ph <= 0.0) return;
    double rx0 = rect[0] < rect[2] ? rect[0] : rect[2];
    double rx1 = rect[0] > rect[2] ? rect[0] : rect[2];
    double ry0 = rect[1] < rect[3] ? rect[1] : rect[3];
    double ry1 = rect[1] > rect[3] ? rect[1] : rect[3];
    *x0 = (rx0 - pb.x0) / pw;
    *x1 = (rx1 - pb.x0) / pw;
    *y0 = 1.0 - (ry1 - pb.y0) / ph;
    *y1 = 1.0 - (ry0 - pb.y0) / ph;
}

static bp_form_field_type classify_ft(const char *ft, uint32_t ff) {
    if (!ft) return BP_FIELD_UNKNOWN;
    if (strcmp(ft, "Tx") == 0) return BP_FIELD_TEXT;
    if (strcmp(ft, "Ch") == 0) return BP_FIELD_CHOICE;
    if (strcmp(ft, "Sig") == 0) return BP_FIELD_SIGNATURE;
    if (strcmp(ft, "Btn") == 0) {
        if (ff & (1u << 16)) return BP_FIELD_PUSHBUTTON;
        if (ff & (1u << 15)) return BP_FIELD_RADIO;
        return BP_FIELD_CHECKBOX;
    }
    return BP_FIELD_UNKNOWN;
}

static void walk_field_tree(bp_doc *doc, bp_arena *arena, const bp_val *item,
                            const char *prefix, const char *inh_ft, uint32_t inh_ff,
                            const bp_val *inh_v, const bp_val *inh_opt,
                            form_list *fl, int depth) {
    if (!item || depth > 16) return;
    int obj_num = -1;
    const bp_val *d = item;
    if (item->type == BP_VAL_REF) {
        obj_num = item->u.ref.num;
        d = bp_load_obj(doc, arena, obj_num);
    }
    if (!d || d->type != BP_VAL_DICT) return;

    bp_val *t_val = bp_dict_get_resolved(doc, arena, d, "T");
    char *t_str = t_val ? pdf_str_to_utf8(t_val) : NULL;
    char *full_name = NULL;
    if (t_str && t_str[0]) {
        if (prefix && prefix[0]) {
            size_t lp = strlen(prefix), lt = strlen(t_str);
            full_name = (char *)malloc(lp + 1 + lt + 1);
            if (full_name) {
                memcpy(full_name, prefix, lp);
                full_name[lp] = '.';
                memcpy(full_name + lp + 1, t_str, lt + 1);
            }
        } else {
            full_name = xstrdup(t_str);
        }
    } else {
        full_name = xstrdup(prefix ? prefix : "");
    }
    free(t_str);

    bp_val *ft_val = bp_dict_get_resolved(doc, arena, d, "FT");
    const char *ft = (ft_val && ft_val->type == BP_VAL_NAME) ? ft_val->u.str.s : inh_ft;
    bp_val *ff_val = bp_dict_get_resolved(doc, arena, d, "Ff");
    uint32_t ff = ff_val ? (uint32_t)bp_val_int(ff_val, (int64_t)inh_ff) : inh_ff;
    bp_val *v_val = bp_dict_get_resolved(doc, arena, d, "V");
    if (!v_val) v_val = (bp_val *)inh_v;
    bp_val *opt_val = bp_dict_get_resolved(doc, arena, d, "Opt");
    if (!opt_val) opt_val = (bp_val *)inh_opt;

    bp_val *kids = bp_dict_get_resolved(doc, arena, d, "Kids");
    bool has_subfields = false;
    if (kids && kids->type == BP_VAL_ARRAY && kids->u.arr.len > 0) {
        for (int i = 0; i < kids->u.arr.len; i++) {
            bp_val *kd = bp_resolve(doc, arena, kids->u.arr.items[i]);
            if (kd && kd->type == BP_VAL_DICT && bp_dict_get(kd, "T") != NULL) {
                has_subfields = true;
                break;
            }
        }
    }

    if (has_subfields) {
        for (int i = 0; i < kids->u.arr.len; i++) {
            walk_field_tree(doc, arena, kids->u.arr.items[i],
                            full_name, ft, ff, v_val, opt_val, fl, depth + 1);
        }
        free(full_name);
        return;
    }

    /* Terminal field (either merged widget or parent with widget-only /Kids) */
    form_node *fn = form_list_push(fl);
    if (!fn) { free(full_name); return; }
    fn->name = full_name;
    fn->type = classify_ft(ft, ff);
    fn->flags = ff;
    fn->field_obj_num = obj_num;
    fn->widget_obj_num = obj_num;

    /* Value: check staged edit first, else /V, else /AS for checkboxes */
    const char *staged = find_staged_value(doc, fn->name);
    if (staged) {
        fn->value = xstrdup(staged);
    } else if (v_val && (v_val->type == BP_VAL_STR || v_val->type == BP_VAL_NAME)) {
        fn->value = pdf_str_to_utf8(v_val);
    } else {
        bp_val *as_val = bp_dict_get_resolved(doc, arena, d, "AS");
        fn->value = as_val ? pdf_str_to_utf8(as_val) : xstrdup("");
    }

    /* Options for /Ch */
    if (opt_val && opt_val->type == BP_VAL_ARRAY && opt_val->u.arr.len > 0) {
        fn->options = (char **)calloc((size_t)opt_val->u.arr.len, sizeof(char *));
        if (fn->options) {
            for (int i = 0; i < opt_val->u.arr.len; i++) {
                bp_val *oi = bp_resolve(doc, arena, opt_val->u.arr.items[i]);
                if (oi && oi->type == BP_VAL_ARRAY && oi->u.arr.len >= 2) {
                    oi = bp_resolve(doc, arena, oi->u.arr.items[1]);
                }
                fn->options[fn->option_count++] = pdf_str_to_utf8(oi);
            }
        }
    }

    /* Widget geometry & on_state */
    const bp_val *wdict = d;
    int wobj = obj_num;
    if (kids && kids->type == BP_VAL_ARRAY && kids->u.arr.len > 0) {
        fn->kid_widget_objs = (int *)calloc((size_t)kids->u.arr.len, sizeof(int));
        for (int i = 0; i < kids->u.arr.len; i++) {
            bp_val *ki = kids->u.arr.items[i];
            int kobj = (ki && ki->type == BP_VAL_REF) ? ki->u.ref.num : -1;
            if (fn->kid_widget_objs && kobj > 0) {
                fn->kid_widget_objs[fn->n_kid_widgets++] = kobj;
            }
            bp_val *kd = bp_resolve(doc, arena, ki);
            if (kd && kd->type == BP_VAL_DICT) {
                if (i == 0) { wdict = kd; wobj = kobj; }
                extract_on_state(doc, arena, kd, &fn->on_state);
            }
        }
        fn->widget_obj_num = wobj;
    } else {
        extract_on_state(doc, arena, d, &fn->on_state);
    }

    if (fn->type == BP_FIELD_CHECKBOX && !fn->on_state) {
        fn->on_state = xstrdup("Yes");
    }

    bp_val *rect = bp_dict_get_resolved(doc, arena, wdict, "Rect");
    if (rect && rect->type == BP_VAL_ARRAY && rect->u.arr.len >= 4) {
        for (int i = 0; i < 4; i++) {
            fn->rect[i] = bp_val_num(bp_resolve(doc, arena, rect->u.arr.items[i]), 0.0);
        }
        fn->has_rect = true;
    }
    fn->page_idx = find_page_index_for_widget(doc, arena, wdict, wobj);
    if (fn->has_rect && fn->page_idx >= 0) {
        normalize_widget_rect(doc, fn->page_idx, fn->rect, &fn->x0, &fn->y0, &fn->x1, &fn->y1);
    }
}

static bool collect_all_fields(bp_doc *doc, bp_arena *arena, form_list *fl) {
    memset(fl, 0, sizeof(*fl));
    if (!doc || doc->root_obj_num <= 0) return false;
    bp_val *cat = bp_load_obj(doc, arena, doc->root_obj_num);
    if (!cat || cat->type != BP_VAL_DICT) return false;
    bp_val *acro = bp_dict_get_resolved(doc, arena, cat, "AcroForm");
    if (!acro || acro->type != BP_VAL_DICT) return true; /* 0 fields is valid */
    bp_val *fields = bp_dict_get_resolved(doc, arena, acro, "Fields");
    if (!fields || fields->type != BP_VAL_ARRAY) return true;
    for (int i = 0; i < fields->u.arr.len; i++) {
        walk_field_tree(doc, arena, fields->u.arr.items[i], "", NULL, 0, NULL, NULL, fl, 0);
    }
    return true;
}

int bp_list_form_fields(bp_doc *doc, bp_form_field **out_fields, int *out_count) {
    if (!doc || !out_fields || !out_count) return -1;
    *out_fields = NULL;
    *out_count = 0;

    bp_arena arena;
    bp_arena_init(&arena, 65536);
    form_list fl;
    if (!collect_all_fields(doc, &arena, &fl)) {
        bp_arena_free(&arena);
        return -1;
    }
    if (fl.len == 0) {
        form_list_free(&fl);
        bp_arena_free(&arena);
        return 0;
    }
    bp_form_field *arr = (bp_form_field *)calloc((size_t)fl.len, sizeof(*arr));
    if (!arr) {
        form_list_free(&fl);
        bp_arena_free(&arena);
        return -1;
    }
    for (int i = 0; i < fl.len; i++) {
        arr[i].name = fl.items[i].name; fl.items[i].name = NULL;
        arr[i].type = fl.items[i].type;
        arr[i].value = fl.items[i].value; fl.items[i].value = NULL;
        arr[i].on_state = fl.items[i].on_state; fl.items[i].on_state = NULL;
        arr[i].options = fl.items[i].options; fl.items[i].options = NULL;
        arr[i].option_count = fl.items[i].option_count; fl.items[i].option_count = 0;
        arr[i].flags = fl.items[i].flags;
        arr[i].page_idx = fl.items[i].page_idx;
        arr[i].x0 = fl.items[i].x0;
        arr[i].y0 = fl.items[i].y0;
        arr[i].x1 = fl.items[i].x1;
        arr[i].y1 = fl.items[i].y1;
        arr[i].obj_num = fl.items[i].field_obj_num;
    }
    *out_fields = arr;
    *out_count = fl.len;
    form_list_free(&fl);
    bp_arena_free(&arena);
    return 0;
}

void bp_free_form_fields(bp_form_field *fields, int count) {
    if (!fields) return;
    for (int i = 0; i < count; i++) {
        free(fields[i].name);
        free(fields[i].value);
        free(fields[i].on_state);
        for (int j = 0; j < fields[i].option_count; j++) free(fields[i].options[j]);
        free(fields[i].options);
    }
    free(fields);
}

int bp_set_form_field(bp_doc *doc, const char *field_name, const char *value,
                      char *err_buf, size_t err_cap) {
    if (!doc || !field_name || !field_name[0]) {
        form_set_err(err_buf, err_cap, "Invalid arguments");
        return -1;
    }
    if (!value) value = "";

    bp_arena arena;
    bp_arena_init(&arena, 65536);
    form_list fl;
    if (!collect_all_fields(doc, &arena, &fl)) {
        bp_arena_free(&arena);
        form_set_err(err_buf, err_cap, "Failed reading AcroForm");
        return -1;
    }

    int found = -1;
    for (int i = 0; i < fl.len; i++) {
        if (fl.items[i].name && strcmp(fl.items[i].name, field_name) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        form_list_free(&fl);
        bp_arena_free(&arena);
        form_set_err(err_buf, err_cap, "Form field not found");
        return -1;
    }
    form_node *fn = &fl.items[found];
    if (fn->flags & 1u) {
        form_list_free(&fl);
        bp_arena_free(&arena);
        form_set_err(err_buf, err_cap, "Form field is read-only");
        return -1;
    }
    if (fn->type == BP_FIELD_SIGNATURE || fn->type == BP_FIELD_PUSHBUTTON) {
        form_list_free(&fl);
        bp_arena_free(&arena);
        form_set_err(err_buf, err_cap, "Field type cannot be edited as a value");
        return -1;
    }

    /* Normalize checkbox value to on_state or "Off" */
    char *norm_val = NULL;
    if (fn->type == BP_FIELD_CHECKBOX) {
        const char *on_s = fn->on_state ? fn->on_state : "Yes";
        if (value[0] == '\0' || ci_eq(value, "off") || ci_eq(value, "false") ||
            strcmp(value, "0") == 0 || ci_eq(value, "no")) {
            norm_val = xstrdup("Off");
        } else if (ci_eq(value, "true") || strcmp(value, "1") == 0 ||
                   ci_eq(value, "yes") || ci_eq(value, "on") || strcmp(value, on_s) == 0) {
            norm_val = xstrdup(on_s);
        } else {
            norm_val = xstrdup(value);
        }
    } else {
        norm_val = xstrdup(value);
    }

    form_list_free(&fl);
    bp_arena_free(&arena);

    if (!doc->form_edits) {
        doc->form_edits = (struct bp_form_edits *)calloc(1, sizeof(*doc->form_edits));
        if (!doc->form_edits) {
            free(norm_val);
            form_set_err(err_buf, err_cap, "Out of memory");
            return -1;
        }
    }
    struct bp_form_edits *fe = doc->form_edits;
    for (int i = 0; i < fe->len; i++) {
        if (strcmp(fe->items[i].field_name, field_name) == 0) {
            free(fe->items[i].value);
            fe->items[i].value = norm_val;
            return 0;
        }
    }
    if (fe->len >= fe->cap) {
        int nc = fe->cap ? fe->cap * 2 : 8;
        bp_staged_edit *p = (bp_staged_edit *)realloc(fe->items, (size_t)nc * sizeof(*p));
        if (!p) {
            free(norm_val);
            form_set_err(err_buf, err_cap, "Out of memory");
            return -1;
        }
        fe->items = p;
        fe->cap = nc;
    }
    fe->items[fe->len].field_name = xstrdup(field_name);
    fe->items[fe->len].value = norm_val;
    fe->len++;
    return 0;
}

/* Generate a clean /AP /N Form XObject stream for a text or choice widget. */
static int write_text_appearance(bp_inc_writer *w, const double rect[4],
                                 const char *text, bool multiline) {
    double bw = fabs(rect[2] - rect[0]);
    double bh = fabs(rect[3] - rect[1]);
    if (bw < 1.0) bw = 100.0;
    if (bh < 1.0) bh = 16.0;

    double fsize = multiline ? 10.0 : (bh * 0.65);
    if (fsize < 6.0) fsize = 6.0;
    if (fsize > 14.0) fsize = 14.0;

    bp_buf stm;
    bp_buf_init(&stm, 256);
    bp_buf_printf(&stm, "/Tx BMC\nq\n1 1 %.2f %.2f re W n\nBT\n/Helv %.2f Tf\n0 0 0 rg\n",
                  bw > 2.0 ? bw - 2.0 : bw, bh > 2.0 ? bh - 2.0 : bh, fsize);

    if (!multiline) {
        double ty = (bh - fsize) * 0.5 + fsize * 0.15;
        if (ty < 2.0) ty = 2.0;
        bp_buf_printf(&stm, "3 %.2f Td\n", ty);
        bp_buf_append_pdf_str(&stm, (const uint8_t *)text, strlen(text));
        bp_buf_puts(&stm, " Tj\n");
    } else {
        double lead = fsize * 1.25;
        double ty = bh - fsize - 2.0;
        bp_buf_printf(&stm, "%.2f TL\n3 %.2f Td\n", lead, ty);
        const char *p = text;
        bool first = true;
        while (*p) {
            const char *nl = strchr(p, '\n');
            size_t seg = nl ? (size_t)(nl - p) : strlen(p);
            if (seg > 0 && p[seg - 1] == '\r') seg--;
            if (!first) bp_buf_puts(&stm, "T*\n");
            bp_buf_append_pdf_str(&stm, (const uint8_t *)p, seg);
            bp_buf_puts(&stm, " Tj\n");
            first = false;
            if (!nl) break;
            p = nl + 1;
        }
    }
    bp_buf_puts(&stm, "ET\nQ\nEMC\n");

    char extra[256];
    snprintf(extra, sizeof(extra),
             "/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 %.2f %.2f] "
             "/Resources << /Font << /Helv << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >>",
             bw, bh);
    int ap_obj = bp_inc_alloc_obj(w);
    bp_inc_write_stream_obj(w, ap_obj, extra, stm.data, stm.len);
    bp_buf_free(&stm);
    return ap_obj;
}

/* Generate crisp vector checkbox ON and OFF appearances. */
static void write_checkbox_appearances(bp_inc_writer *w, const double rect[4],
                                       int *out_on_obj, int *out_off_obj) {
    double bw = fabs(rect[2] - rect[0]);
    double bh = fabs(rect[3] - rect[1]);
    if (bw < 2.0) bw = 12.0;
    if (bh < 2.0) bh = 12.0;

    char extra[160];
    snprintf(extra, sizeof(extra),
             "/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 %.2f %.2f]", bw, bh);

    bp_buf on_stm;
    bp_buf_init(&on_stm, 128);
    double lw = (bw < bh ? bw : bh) * 0.14;
    if (lw < 1.0) lw = 1.0;
    bp_buf_printf(&on_stm,
                  "q 0 0 0 RG %.2f w 1 J 1 j %.2f %.2f m %.2f %.2f l %.2f %.2f l S Q\n",
                  lw, bw * 0.20, bh * 0.50, bw * 0.42, bh * 0.24, bw * 0.80, bh * 0.78);
    *out_on_obj = bp_inc_alloc_obj(w);
    bp_inc_write_stream_obj(w, *out_on_obj, extra, on_stm.data, on_stm.len);
    bp_buf_free(&on_stm);

    const char *off_s = "q Q\n";
    *out_off_obj = bp_inc_alloc_obj(w);
    bp_inc_write_stream_obj(w, *out_off_obj, extra, (const uint8_t *)off_s, strlen(off_s));
}

bool bp_form_apply_edits_to_writer(bp_doc *doc, bp_inc_writer *w,
                                   char *err_buf, size_t err_cap) {
    if (!doc || !doc->form_edits || doc->form_edits->len == 0) return true;

    bp_arena arena;
    bp_arena_init(&arena, 65536);
    form_list fl;
    if (!collect_all_fields(doc, &arena, &fl)) {
        bp_arena_free(&arena);
        form_set_err(err_buf, err_cap, "Failed reading AcroForm");
        return false;
    }

    struct bp_form_edits *fe = doc->form_edits;
    for (int e = 0; e < fe->len; e++) {
        const char *fname = fe->items[e].field_name;
        const char *fval = fe->items[e].value;
        form_node *fn = NULL;
        for (int i = 0; i < fl.len; i++) {
            if (fl.items[i].name && strcmp(fl.items[i].name, fname) == 0) {
                fn = &fl.items[i];
                break;
            }
        }
        if (!fn || fn->field_obj_num <= 0) continue;

        bp_val *fdict = bp_load_obj(doc, &arena, fn->field_obj_num);
        if (!fdict || fdict->type != BP_VAL_DICT) continue;

        if (fn->type == BP_FIELD_TEXT || fn->type == BP_FIELD_CHOICE) {
            bp_buf v_raw;
            bp_buf_init(&v_raw, strlen(fval) * 2 + 8);
            bp_buf_append_pdf_str(&v_raw, (const uint8_t *)fval, strlen(fval));
            bp_buf_putc(&v_raw, '\0');

            bool multi = (fn->flags & (1u << 12)) != 0;
            if (fn->n_kid_widgets == 0) {
                /* Merged field + widget */
                int ap_obj = write_text_appearance(w, fn->rect, fval, multi);
                char ap_raw[64];
                snprintf(ap_raw, sizeof(ap_raw), "<< /N %d 0 R >>", ap_obj);
                bp_dict_override ov[2] = {
                    {"V", (const char *)v_raw.data},
                    {"AP", ap_raw}
                };
                bp_inc_write_dict_obj(w, fn->field_obj_num, fdict, ov, 2);
            } else {
                /* Split parent field + kid widgets */
                bp_dict_override ov_p[1] = {{"V", (const char *)v_raw.data}};
                bp_inc_write_dict_obj(w, fn->field_obj_num, fdict, ov_p, 1);
                for (int k = 0; k < fn->n_kid_widgets; k++) {
                    int kobj = fn->kid_widget_objs[k];
                    bp_val *kd = bp_load_obj(doc, &arena, kobj);
                    if (!kd || kd->type != BP_VAL_DICT) continue;
                    double krect[4] = {0, 0, 100, 16};
                    bp_val *rv = bp_dict_get_resolved(doc, &arena, kd, "Rect");
                    if (rv && rv->type == BP_VAL_ARRAY && rv->u.arr.len >= 4) {
                        for (int r = 0; r < 4; r++) {
                            krect[r] = bp_val_num(bp_resolve(doc, &arena, rv->u.arr.items[r]), 0.0);
                        }
                    }
                    int ap_obj = write_text_appearance(w, krect, fval, multi);
                    char ap_raw[64];
                    snprintf(ap_raw, sizeof(ap_raw), "<< /N %d 0 R >>", ap_obj);
                    bp_dict_override ov_k[1] = {{"AP", ap_raw}};
                    bp_inc_write_dict_obj(w, kobj, kd, ov_k, 1);
                }
            }
            bp_buf_free(&v_raw);
        } else if (fn->type == BP_FIELD_CHECKBOX) {
            const char *on_s = fn->on_state ? fn->on_state : "Yes";
            bp_buf st_raw;
            bp_buf_init(&st_raw, strlen(fval) + 16);
            bp_buf_append_pdf_name(&st_raw, fval);
            bp_buf_putc(&st_raw, '\0');

            bp_val *ap = bp_dict_get_resolved(doc, &arena, fdict, "AP");
            if (ap && ap->type == BP_VAL_DICT) {
                bp_dict_override ov[2] = {
                    {"V", (const char *)st_raw.data},
                    {"AS", (const char *)st_raw.data}
                };
                bp_inc_write_dict_obj(w, fn->field_obj_num, fdict, ov, 2);
            } else {
                int on_obj = 0, off_obj = 0;
                write_checkbox_appearances(w, fn->rect, &on_obj, &off_obj);
                bp_buf ap_raw;
                bp_buf_init(&ap_raw, 128);
                bp_buf_puts(&ap_raw, "<< /N << ");
                bp_buf_append_pdf_name(&ap_raw, on_s);
                bp_buf_printf(&ap_raw, " %d 0 R /Off %d 0 R >> >>", on_obj, off_obj);
                bp_buf_putc(&ap_raw, '\0');
                bp_dict_override ov[3] = {
                    {"V", (const char *)st_raw.data},
                    {"AS", (const char *)st_raw.data},
                    {"AP", (const char *)ap_raw.data}
                };
                bp_inc_write_dict_obj(w, fn->field_obj_num, fdict, ov, 3);
                bp_buf_free(&ap_raw);
            }
            bp_buf_free(&st_raw);
        } else if (fn->type == BP_FIELD_RADIO) {
            bp_buf st_raw;
            bp_buf_init(&st_raw, strlen(fval) + 16);
            bp_buf_append_pdf_name(&st_raw, fval);
            bp_buf_putc(&st_raw, '\0');
            bp_dict_override ov_p[1] = {{"V", (const char *)st_raw.data}};
            bp_inc_write_dict_obj(w, fn->field_obj_num, fdict, ov_p, 1);

            for (int k = 0; k < fn->n_kid_widgets; k++) {
                int kobj = fn->kid_widget_objs[k];
                bp_val *kd = bp_load_obj(doc, &arena, kobj);
                if (!kd || kd->type != BP_VAL_DICT) continue;
                char *kid_on = NULL;
                extract_on_state(doc, &arena, kd, &kid_on);
                bool match = kid_on && strcmp(kid_on, fval) == 0;
                bp_dict_override ov_k[1] = {{"AS", match ? (const char *)st_raw.data : "/Off"}};
                bp_inc_write_dict_obj(w, kobj, kd, ov_k, 1);
                free(kid_on);
            }
            bp_buf_free(&st_raw);
        }
    }

    form_list_free(&fl);
    bp_arena_free(&arena);
    return !w->buf.oom;
}

int bp_save_memory(bp_doc *doc, uint8_t **out_data, size_t *out_len,
                   char *err_buf, size_t err_cap) {
    if (!doc || !out_data || !out_len) {
        form_set_err(err_buf, err_cap, "Invalid arguments");
        return -1;
    }
    *out_data = NULL;
    *out_len = 0;

    bp_inc_writer w;
    if (!bp_inc_init(&w, doc, err_buf, err_cap)) return -1;

    if (doc->form_edits && doc->form_edits->len > 0) {
        if (!bp_form_apply_edits_to_writer(doc, &w, err_buf, err_cap)) {
            bp_inc_free(&w);
            return -1;
        }
        if (!bp_inc_finish(&w, doc->root_obj_num)) {
            form_set_err(err_buf, err_cap, "Failed finalizing incremental PDF update");
            bp_inc_free(&w);
            return -1;
        }
    }

    *out_data = w.buf.data;
    *out_len = w.buf.len;
    w.buf.data = NULL;
    bp_inc_free(&w);
    return 0;
}

int bp_save_file(bp_doc *doc, const char *out_path, char *err_buf, size_t err_cap) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (bp_save_memory(doc, &data, &len, err_buf, err_cap) != 0) return -1;
    bool ok = bp_write_file_bytes(out_path, data, len, err_buf, err_cap);
    free(data);
    return ok ? 0 : -1;
}
