/* SPDX-License-Identifier: AGPL-3.0-only */
#ifndef KRET_PDF_ENGINE_H
#define KRET_PDF_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KRET_PDF_ENGINE_VERSION "0.1.0"

typedef struct bp_doc bp_doc;

typedef struct bp_page_box {
    double x0, y0, x1, y1;   /* CropBox (fallback MediaBox) in default PDF user units */
    double user_unit;        /* /UserUnit (default 1.0) */
    int rotate;              /* 0, 90, 180, 270 */
} bp_page_box;

typedef struct bp_render_opts {
    int num_threads;         /* 0 = auto (all available cores) */
    int use_viewport;        /* 0 = fit full page into wpx x hpx; 1 = render crop rect [vx0,vy0,vx1,vy1] in normalized [0..1] page coords */
    double vx0, vy0, vx1, vy1; /* Normalized viewport in rotated display coords (top-down y: 0=top, 1=bottom) */
    uint32_t bg_rgba;        /* Background RGBA8888 (default 0xFFFFFFFF white if 0) */
    const char *font_dir;    /* Optional directory containing fallback TTF fonts */
} bp_render_opts;

typedef struct bp_text_span {
    char *text;              /* UTF-8 string */
    double x0, y0, x1, y1;   /* Bounding box in rotated top-down normalized [0..1] page coords */
    double font_size;        /* Font size in points */
} bp_text_span;

typedef struct bp_search_hit {
    int page_idx;            /* 0-based page index */
    char snippet[256];       /* Context snippet around match */
    double x0, y0, x1, y1;   /* Normalized [0..1] match bbox */
} bp_search_hit;

typedef struct bp_outline_item {
    char *title;
    int page_idx;            /* 0-based target page, or -1 if unknown */
    int level;               /* Nesting depth (0 = top-level) */
} bp_outline_item;

typedef struct bp_annot {
    char *subtype;           /* Text, Highlight, Underline, StrikeOut, FreeText, etc. */
    char *author;            /* /T */
    char *contents;          /* /Contents */
    double x0, y0, x1, y1;   /* Normalized [0..1] top-down rect */
    float color[3];          /* RGB [0..1] */
} bp_annot;

/* Version string */
const char *bp_version(void);

/* Document lifecycle
 *
 * The historical bp_open_file()/bp_open_memory() entry points are unchanged:
 * they attempt the empty password. For an encrypted PDF protected by a valid
 * password they return NULL and fill err_buf with a message containing
 * "password".
 *
 * The _password variants authorize Standard security handler documents
 * (revision 2 RC4-40 /V 1, revision 3 RC4-128, revision 4 RC4-128/AES-128,
 * and revision 5/6 AES-256 /V 5 AESV3 crypt filters) using the caller-supplied
 * password. NULL or "" means the
 * empty password. A valid user or owner password opens the document; a
 * missing, incorrect or unsupported password returns NULL, fills err_buf when
 * err_buf/err_cap are non-NULL/nonzero (the message mentions "password" and
 * never echoes the supplied secret), and leaks no document handle.
 *
 * A user-password session honors the encryption dictionary's /P flags:
 * ISO 32000-1 Table 24 bit 2 (enable all permissions) or bit 5 (copy or
 * extract text and graphics) is required for text extraction and search;
 * otherwise those calls fail and return no spans or hits. Rendering and
 * owner-password sessions are not restricted by the copy bit. Decryption
 * happens only in memory; no plaintext temporary file is written.
 * Unencrypted PDFs ignore the password.
 */
bp_doc *bp_open_file(const char *path, char *err_buf, size_t err_cap);
bp_doc *bp_open_memory(const uint8_t *data, size_t len, char *err_buf, size_t err_cap);
bp_doc *bp_open_file_password(const char *path, const char *password,
                              char *err_buf, size_t err_cap);
bp_doc *bp_open_memory_password(const uint8_t *data, size_t len, const char *password,
                                char *err_buf, size_t err_cap);
void bp_close(bp_doc *doc);

/* Page metadata */
int bp_page_count(const bp_doc *doc);
int bp_page_info(bp_doc *doc, int page_idx, bp_page_box *out);

/* Render page (0-based) into caller-allocated RGBA8888 buffer (wpx * hpx * 4 bytes).
 * Returns 0 on success, non-zero on error. */
int bp_render_page(bp_doc *doc, int page_idx, int wpx, int hpx,
                   const bp_render_opts *opts, uint8_t *rgba_out);

/* Text extraction & search
 *
 * bp_extract_text() keeps its historical return contract: 0 for every
 * readable page, including one whose extraction stopped at an internal
 * budget or hit an allocation failure (the returned spans are then empty or
 * a valid prefix), -1 for invalid arguments/page or for a user-password
 * session whose /P flags withhold copying (bit 5 and bit 2 both clear). A
 * budget-limited result is a valid prefix, not the whole page. Use
 * bp_extract_text_ex() when that distinction matters. */
int bp_extract_text(bp_doc *doc, int page_idx, bp_text_span **out_spans, int *out_count);
void bp_free_text_spans(bp_text_span *spans, int count);

/* Work budgets of the content-stream extraction walk. A budget hit is never
 * silent in bp_extract_text_ex() / bp_extract_char_quads(): the report sets
 * the matching BP_EXTRACT_FLAG_*. Operator, span/run, cluster, form, depth
 * and decoded-text limits stop the walk; a page content stream over its raw
 * byte budget is skipped before parsing; an oversized Form XObject is skipped
 * and the surrounding walk continues. The output is always the valid prefix
 * accumulated before the cut, and TRUNCATED is also returned when only an
 * oversized Form was skipped, because such a page is not known to be complete. */
#define BP_EXTRACT_BUDGET_OPS          500000u
#define BP_EXTRACT_BUDGET_RUNS         20000u
#define BP_EXTRACT_BUDGET_CLUSTERS     100000u
#define BP_EXTRACT_BUDGET_FORMS        256u
#define BP_EXTRACT_BUDGET_FORM_DEPTH   16u
#define BP_EXTRACT_BUDGET_CONTENT_BYTES (4u * 1024u * 1024u)
#define BP_EXTRACT_BUDGET_FORM_BYTES    (4u * 1024u * 1024u)
#define BP_EXTRACT_BUDGET_RUN_TEXT      4096u
#define BP_EXTRACT_BUDGET_TEXT_BYTES    (16u * 1024u * 1024u)

typedef enum bp_extract_status {
    BP_EXTRACT_STATUS_INVALID   = -1, /* bad arguments or unreadable page; output is NULL/empty */
    BP_EXTRACT_STATUS_ALLOC     = -3, /* allocation failed; output is NULL/empty */
    BP_EXTRACT_STATUS_OK        = 0,  /* every stream reachable within the budgets was decoded */
    BP_EXTRACT_STATUS_TRUNCATED = 1   /* valid partial result; report.flags says which budgets stopped it */
} bp_extract_status;

#define BP_EXTRACT_FLAG_OPS          (1u << 0) /* BP_EXTRACT_BUDGET_OPS operators seen */
#define BP_EXTRACT_FLAG_RUNS         (1u << 1) /* BP_EXTRACT_BUDGET_RUNS spans/text-show runs collected */
#define BP_EXTRACT_FLAG_CLUSTERS     (1u << 2) /* BP_EXTRACT_BUDGET_CLUSTERS glyph clusters emitted (char API) */
#define BP_EXTRACT_FLAG_TEXT         (1u << 3) /* decoded UTF-8 did not fit the run or page text budget */
#define BP_EXTRACT_FLAG_FORMS        (1u << 4) /* BP_EXTRACT_BUDGET_FORMS Form visits made; the next Do stops the walk */
#define BP_EXTRACT_FLAG_DEPTH        (1u << 5) /* Form nesting reached BP_EXTRACT_BUDGET_FORM_DEPTH */
#define BP_EXTRACT_FLAG_CONTENT_SIZE (1u << 6) /* page content exceeds BP_EXTRACT_BUDGET_CONTENT_BYTES; not decoded */
#define BP_EXTRACT_FLAG_FORM_SIZE    (1u << 7) /* a Form XObject exceeds BP_EXTRACT_BUDGET_FORM_BYTES; skipped */
#define BP_EXTRACT_FLAG_ALLOC        (1u << 8) /* allocation failed while building the output */
#define BP_EXTRACT_FLAG_TRUNCATED    0xFFu    /* every flag except ALLOC means the walk stopped early */

typedef struct bp_extract_report {
    int status;          /* BP_EXTRACT_STATUS_*; same value returned by the function */
    unsigned int flags;  /* BP_EXTRACT_FLAG_* bit mask, 0 when status is OK */
} bp_extract_report;

/* Same parameters as bp_extract_text(), plus an explicit completion report
 * (out_report may be NULL). On BP_EXTRACT_STATUS_TRUNCATED, *out_spans and
 * *out_count hold the valid prefix; flags name every budget reached. On
 * INVALID/ALLOC, *out_spans is NULL and *out_count is 0. */
int bp_extract_text_ex(bp_doc *doc, int page_idx, bp_text_span **out_spans,
                       int *out_count, bp_extract_report *out_report);

/* /ActualText marked-content replacement (ISO 32000 14.9.4). BDC/DP property
 * lists are read inline or by name from the stream's /Properties resource
 * subdictionary. The replacement text of a completed BDC...EMC sequence
 * replaces the glyphs inside it in extraction and therefore in search; text
 * and paths inside the sequence only contribute geometry. An enclosing
 * replacement wins over nested /ActualText sequences. A non-empty replacement
 * becomes one span whose box is the union of the replaced glyph cells and
 * painted path bounds (emptied sequences use a half-em cell at the text pen
 * where BDC opened); vector-only content is still walked when it has
 * /ActualText, even on a page or Form with no Font or XObject resources. An
 * empty /ActualText string suppresses its content and emits no span. */

/* Per-character (glyph-cell) quads, in PDF content-stream order.
 *
 * bp_extract_char_quads() collects one bp_char_quad per decoded character code (one
 * glyph cluster) and concatenates the cluster texts into char_page->text.
 * Cluster i is the UTF-8 slice [text + text_start, text + text_start +
 * text_len), so total text maps byte-for-byte onto the quad array: clusters
 * are contiguous and never overlap. A ToUnicode mapping that expands one code
 * to several Unicode scalars, such as a fi ligature mapping to U+0066 U+0069,
 * stays one cluster with codepoint_count > 1 and BP_CHAR_FLAG_LIGATURE set;
 * both characters map to that one quad. An /ActualText replacement is one
 * such expanded cluster for the whole sequence (codepoint_count is its number
 * of Unicode scalars, with BP_CHAR_FLAG_LIGATURE when that is > 1); empty
 * /ActualText emits no cluster. The text contains only decoded clusters and
 * replacements: TJ numeric gaps do not insert synthetic spaces, while a real
 * space character (or whitespace in /ActualText) is kept as written.
 *
 * Geometry: x/y[0..3] are the four corners of the glyph's text cell in
 * rotated top-down normalized page coordinates [0,1]^2, ordered top-left,
 * top-right, bottom-right, bottom-left in the text's own coordinate system
 * (before rotation), then mapped through the text matrix, CTM and page
 * /Rotate/CropBox. Rotated or sheared text therefore yields a rotated or
 * sheared quad, not an axis-aligned approximation; each corner is clamped to
 * [0,1]. x0/y0/x1/y1 are the axis-aligned bounds of those corners. A
 * replacement sequence takes its orientation from its first shown text run
 * (so its quad bounds the replaced cells in that text space); a graphic-only
 * sequence uses page-axis corners over its replaced path bounds. Its
 * font_size comes from the first shown run, or the current font at BDC for
 * graphic-only content.
 *
 * Cells use the same text-space bands as bp_text_span: in horizontal writing
 * a cell spans the pen to the next pen and, for positive Tfs, y = rise +
 * [-0.20, +0.85] fs; in vertical (WMode 1) writing it spans x = [-0.50, +0.50]
 * |fs| scaled by Tz, with the cell hanging from the vertical origin at the
 * pen: [pen + advance + 0.12 fs, pen + 0.12 fs] for downward advances and
 * [pen - 0.88 fs, pen + advance - 0.88 fs] for upward advances, plus rise.
 * A negative Tfs reverses the advance direction and mirrors the cell in the
 * glyph's own space: horizontal y = rise + [-0.85, +0.20] |fs|, while the
 * vertical offsets become +0.88 |fs| (downward) and -0.12 |fs| (upward).
 * Horizontal advances and cell widths include Tz; Tc/Tw follow the font
 * decoder, and TJ adjustments move the pen without creating clusters.
 * font_size is the effective absolute size used (12 when Tf is zero),
 * including for /ActualText replacements shown with a negative Tfs.
 *
 * out_page receives an allocation to release with bp_free_char_quads(), even
 * when TRUNCATED is returned. On INVALID/ALLOC it is NULL. */
typedef struct bp_char_quad {
    double x[4];              /* corners: local TL, TR, BR, BL mapped to normalized page coords */
    double y[4];
    double x0, y0, x1, y1;    /* axis-aligned bounds of x[]/y[] after clamping */
    double font_size;         /* effective absolute font size in points */
    uint32_t text_start;      /* UTF-8 byte offset into bp_char_page.text */
    uint32_t text_len;        /* UTF-8 byte length of this cluster (>= 1) */
    uint32_t codepoint_count; /* Unicode scalars in this cluster (>= 1) */
    uint32_t flags;           /* BP_CHAR_FLAG_* */
    uint8_t writing_mode;     /* 0 = horizontal (WMode 0), 1 = vertical (WMode 1) */
    uint8_t reserved[7];      /* zero */
} bp_char_quad;

#define BP_CHAR_FLAG_VERTICAL (1u << 0) /* WMode 1 vertical writing */
#define BP_CHAR_FLAG_LIGATURE (1u << 1) /* one code mapped to >1 scalars (ligature/expansion) */

typedef struct bp_char_page {
    char *text;            /* all clusters concatenated in content-stream order, NUL-terminated */
    size_t text_len;       /* UTF-8 bytes, excluding the NUL */
    bp_char_quad *quads;   /* quad_count clusters, same order as text */
    int quad_count;
} bp_char_page;

int bp_extract_char_quads(bp_doc *doc, int page_idx, bp_char_page **out_page,
                          bp_extract_report *out_report);
void bp_free_char_quads(bp_char_page *page);

/* Search (bp_layout.c owns the search loop and span cache; its API and
 * report structure are declared in bp_layout.h).
 *
 * bp_search_text() delegates to bp_layout_search(), which scans every page
 * with layout-ordered, Unicode-aware cross-span matching and no hidden page
 * count or wall-clock cap. For explicit page/time budgets and a coverage
 * report, call bp_layout_search_ex(). Replacement text from /ActualText is
 * part of the span stream, so queries match and highlight that text.
 *
 * Extraction truncation is surfaced, not silent: bp_layout_search_ex()
 * extracts each page with bp_extract_text_ex(), and a page whose status is
 * not BP_EXTRACT_STATUS_OK (invalid, allocation failure, or a budget-
 * truncated prefix) is counted in report.pages_failed, marks the search
 * incomplete, is not searched, and is never stored in the reusable span
 * cache. The cache retains only complete reading-ordered span sets, so a
 * second search served from cache cannot lose a truncation status.
 *
 * Status codes: 0 every page was scanned and extracted, -1 invalid
 * arguments or a user-password session whose /P flags withhold copying,
 * -2 valid but incomplete because a page failed extraction, -3
 * allocation failure (hits returned so far remain valid). The per-page
 * reasons are in bp_layout_search_report and bp_extract_report.
 *
 * The cache stores text spans only; bp_char_page results (content-stream
 * ordered glyph quads, released with bp_free_char_quads()) are never cached
 * or merged into search spans. */
int bp_search_text(bp_doc *doc, const char *query, bp_search_hit **out_hits,
                   int *out_count, int max_hits);
void bp_free_search_hits(bp_search_hit *hits);

/* Outlines & Annotations */
int bp_get_outlines(bp_doc *doc, bp_outline_item **out_items, int *out_count, int max_items);
void bp_free_outlines(bp_outline_item *items, int count);

int bp_get_annotations(bp_doc *doc, int page_idx, bp_annot **out_annots, int *out_count);
void bp_free_annotations(bp_annot *annots, int count);

/* Release all non-essential internal render/font/ObjStm caches and trim heap back to OS */
void bp_trim_caches(bp_doc *doc);

/* Opt-in adjacent page prefetch for manual navigation (cooperative).
 *
 * Off unless the viewer calls bp_doc_prefetch_note_manual_nav(): with no call
 * there is no allocation, no extra render, no background thread and no change
 * to bp_render_page(). After a user-driven page change settles, call
 * note_manual_nav() with the page just rendered (0-based), its pixel size and
 * options, and the travel direction (+1 forward, -1 backward, 0 unknown). At
 * most the two immediate neighbours are queued; a new note replaces any older
 * queue. Options and opts->font_dir are copied. Nothing is queued when the
 * image cannot fit the document's page-cache budget, or when the page has no
 * neighbours. Returns the number of targets queued (0, 1 or 2).
 *
 * Prefetch is caller-scheduled because one bp_doc is not a concurrent-render
 * API. Call bp_doc_prefetch_step() from the document owner thread, or inside
 * the same per-document serialization used for foreground renders, only when
 * no foreground render of that document is in flight. Each call performs at
 * most one render pass of one adjacent page. Two passes prime the lazy page
 * cache so the next foreground render of that neighbour is a cache hit. It
 * returns 1 when a pass ran (call again while idle), 0 when there is nothing
 * to do, the work was superseded or the pass could not be allocated, and
 * negative when the render failed.
 *
 * bp_doc_prefetch_cancel() drops queued work and supersedes an in-flight
 * pass. bp_trim_caches() also trims prefetch (work and scratch image), and
 * bp_close() waits for an in-flight step and releases it. None of these may
 * be called concurrently with bp_close(). */
int bp_doc_prefetch_note_manual_nav(bp_doc *doc, int page_idx, int wpx, int hpx,
                                    const bp_render_opts *opts, int direction);
int bp_doc_prefetch_step(bp_doc *doc);
void bp_doc_prefetch_cancel(bp_doc *doc);

/* ==================== AcroForm Inspection, Editing & Saving ==================== */

typedef enum bp_form_field_type {
    BP_FIELD_UNKNOWN = 0,
    BP_FIELD_TEXT,       /* /FT /Tx */
    BP_FIELD_CHECKBOX,   /* /FT /Btn (not pushbutton, not radio) */
    BP_FIELD_RADIO,      /* /FT /Btn with /Ff bit 16 (Radio) */
    BP_FIELD_PUSHBUTTON, /* /FT /Btn with /Ff bit 17 (Pushbutton) */
    BP_FIELD_CHOICE,     /* /FT /Ch (dropdown or list box) */
    BP_FIELD_SIGNATURE   /* /FT /Sig */
} bp_form_field_type;

typedef struct bp_form_field {
    char *name;              /* Full dot-separated field name (/T hierarchy) */
    bp_form_field_type type;
    char *value;             /* Current UTF-8 value (or staged edited value) */
    char *on_state;          /* For checkbox/radio: "on" appearance state name, or NULL */
    char **options;          /* For choice fields (/Opt): option strings */
    int option_count;
    uint32_t flags;          /* /Ff field flags (bit 0 = ReadOnly, bit 1 = Required, etc.) */
    int page_idx;            /* 0-based page index of primary widget, or -1 if unplaced */
    double x0, y0, x1, y1;   /* Normalized [0..1] top-down bbox on page_idx */
    int obj_num;             /* Indirect object number of the field/widget */
} bp_form_field;

int bp_list_form_fields(bp_doc *doc, bp_form_field **out_fields, int *out_count);
void bp_free_form_fields(bp_form_field *fields, int count);

/* Stage a field value change in memory by full field name.
 * Text/Choice: value is UTF-8 text.
 * Checkbox: "true"/"1"/"Yes"/on_state checks it; ""/"false"/"0"/"Off" unchecks it.
 * Radio: value is the state name to select (or "Off").
 * Returns 0 on success, -1 on error (err_buf populated). */
int bp_set_form_field(bp_doc *doc, const char *field_name, const char *value,
                      char *err_buf, size_t err_cap);

/* Save the document with all staged form edits appended as a PDF incremental
 * update (preserving original bytes and any earlier digital signatures).
 * Generates fresh /AP /N appearance streams for edited widgets. */
int bp_save_file(bp_doc *doc, const char *out_path, char *err_buf, size_t err_cap);
int bp_save_memory(bp_doc *doc, uint8_t **out_data, size_t *out_len,
                   char *err_buf, size_t err_cap);
void bp_free_buffer(void *buf);

/* ==================== Digital Signature Verification & Signing ==================== */

typedef enum bp_sig_status {
    BP_SIG_VALID = 0,       /* Cryptographic signature valid AND certificate chain trusted */
    BP_SIG_VALID_UNTRUSTED, /* Cryptographic signature valid over ByteRange, cert not trusted */
    BP_SIG_INVALID_DIGEST,  /* Document bytes modified after signing or signature corrupted */
    BP_SIG_MALFORMED,       /* Missing/invalid /ByteRange, /Contents, or CMS structure */
    BP_SIG_UNSUPPORTED      /* Unsupported /SubFilter */
} bp_sig_status;

typedef struct bp_sig_info {
    char *field_name;       /* Full signature field name */
    char *sub_filter;       /* e.g. "adbe.pkcs7.detached", "ETSI.CAdES.detached", "adbe.pkcs7.sha1" */
    char *signer_name;      /* Certificate Subject CN (or /Name fallback) */
    char *signer_email;     /* Certificate email if present, else "" */
    char *issuer_name;      /* Certificate Issuer CN */
    char *reason;           /* /Reason from signature dict, or "" */
    char *location;         /* /Location from signature dict, or "" */
    char *signing_time;     /* /M from signature dict or CMS signingTime, or "" */
    bp_sig_status status;
    int covers_whole_doc;   /* 1 if /ByteRange reaches EOF, 0 if trailing modifications exist */
    int cert_expired;       /* 1 if signing cert is outside validity window */
    int cert_self_signed;   /* 1 if signer cert is self-signed */
    int64_t byte_range[4];  /* [off0, len0, off1, len1] */
    char detail[256];       /* Human-readable verification summary */
} bp_sig_info;

/* Verify all digital signatures in the document.
 * ca_bundle_path: optional PEM CA bundle path (NULL = system default trust store). */
int bp_verify_signatures(bp_doc *doc, const char *ca_bundle_path,
                         bp_sig_info **out_sigs, int *out_count);
void bp_free_signatures(bp_sig_info *sigs, int count);

typedef struct bp_sign_opts {
    const char *field_name;     /* Signature field name (default "Signature1") */
    const char *reason;         /* Optional /Reason */
    const char *location;       /* Optional /Location */
    const char *contact_info;   /* Optional /ContactInfo */
    /* Credential source: PEM (cert_pem_path + key_pem_path) OR PKCS#12 (p12_path) */
    const char *cert_pem_path;
    const char *key_pem_path;
    const char *chain_pem_path; /* Optional extra intermediate CA chain PEM */
    const char *p12_path;       /* Optional PKCS#12 (.p12 / .pfx) file */
    const char *key_password;   /* Optional passphrase for private key or .p12 */
    /* Optional visible signature box (set visible = 1) */
    int visible;
    int page_idx;               /* 0-based page index when visible != 0 */
    double x0, y0, x1, y1;      /* Normalized [0..1] top-down rect on page_idx */
    const char *header_label;   /* Optional right-column header (e.g. "Digitally signed by" / "Certificado por") */
    const uint8_t *sig_image_rgba; /* Optional RGBA8888 handwritten signature/logo for left column */
    int sig_image_w;            /* Width in pixels of sig_image_rgba */
    int sig_image_h;            /* Height in pixels of sig_image_rgba */
    /* Optional DocMDP certification level:
     * 0 = normal approval signature (default),
     * 1 = certify: no changes allowed,
     * 2 = certify: form filling & signing allowed,
     * 3 = certify: annotations, form filling & signing allowed */
    int certify_mdp;
    int show_email;             /* 1 = include certificate email in visible signature box */
    int hide_watermark;         /* 1 = omit center watermark emblem */
} bp_sign_opts;

typedef struct bp_digital_id_opts {
    const char *common_name;    /* Required: signer full name (CN) */
    const char *email;          /* Optional: emailAddress */
    const char *organization;   /* Optional: Organization (O) */
    const char *org_unit;       /* Optional: Organizational Unit (OU) */
    const char *country;        /* Optional: 2-letter Country code (C), e.g. "ES" or "US" */
    int key_bits;               /* RSA key size: 2048 (default) or 4096 */
    int validity_days;          /* Certificate lifetime in days (default 1825 = 5 years) */
    const char *password;       /* Passphrase to protect the output .p12 file (NULL or "" = empty) */
} bp_digital_id_opts;

/* Create a self-signed X.509 Digital ID (RSA key + certificate with digitalSignature
 * key usage) saved as a standard PKCS#12 (.p12/.pfx) file ready for bp_sign_file().
 * Returns 0 on success, -1 on error (err_buf populated). */
int bp_create_digital_id(const bp_digital_id_opts *opts, const char *out_p12_path,
                         char *err_buf, size_t err_cap);

/* Digitally sign the document (including any staged form edits) via a standard
 * incremental update using SHA-256 CMS detached signature (adbe.pkcs7.detached). */
int bp_sign_file(bp_doc *doc, const bp_sign_opts *opts, const char *out_path,
                 char *err_buf, size_t err_cap);
int bp_sign_memory(bp_doc *doc, const bp_sign_opts *opts,
                   uint8_t **out_data, size_t *out_len,
                   char *err_buf, size_t err_cap);

#ifdef __cplusplus
}
#endif

#endif /* KRET_PDF_ENGINE_H */
