/* SPDX-License-Identifier: AGPL-3.0-only */
#include "bp_save.h"
#include <openssl/bio.h>
#include <openssl/cms.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/x509_vfy.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

#define BP_SIG_HEX_RESERVE 16384u /* 8192 raw DER bytes */

static void sig_set_err(char *err_buf, size_t err_cap, const char *msg) {
    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", msg ? msg : "unknown error");
    }
}

static char *sig_strdup_n(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *sig_strdup(const char *s) {
    return s ? sig_strdup_n(s, strlen(s)) : sig_strdup_n("", 0);
}

static char *sig_val_to_str(const bp_val *v) {
    if (!v) return sig_strdup("");
    if (v->type == BP_VAL_NAME) return sig_strdup(v->u.str.s ? v->u.str.s : "");
    if (v->type != BP_VAL_STR || !v->u.str.s) return sig_strdup("");
    /* Handle UTF-16BE BOM simply */
    const uint8_t *s = (const uint8_t *)v->u.str.s;
    size_t len = v->u.str.len;
    if (len >= 2 && s[0] == 0xFE && s[1] == 0xFF) {
        bp_buf out;
        bp_buf_init(&out, len);
        for (size_t i = 2; i + 1 < len; i += 2) {
            uint32_t cp = ((uint32_t)s[i] << 8) | (uint32_t)s[i + 1];
            if (cp < 0x80) bp_buf_putc(&out, (char)cp);
            else if (cp < 0x800) {
                bp_buf_putc(&out, (char)(0xC0 | (cp >> 6)));
                bp_buf_putc(&out, (char)(0x80 | (cp & 0x3F)));
            } else {
                bp_buf_putc(&out, (char)(0xE0 | (cp >> 12)));
                bp_buf_putc(&out, (char)(0x80 | ((cp >> 6) & 0x3F)));
                bp_buf_putc(&out, (char)(0x80 | (cp & 0x3F)));
            }
        }
        bp_buf_putc(&out, '\0');
        return (char *)out.data;
    }
    return sig_strdup_n((const char *)s, len);
}

static char *x509_name_nid_str(const X509_NAME *name, int nid) {
    if (!name) return sig_strdup("");
    int idx = X509_NAME_get_index_by_NID(name, nid, -1);
    if (idx < 0) return sig_strdup("");
    const X509_NAME_ENTRY *ent = X509_NAME_get_entry(name, idx);
    if (!ent) return sig_strdup("");
    const ASN1_STRING *data = X509_NAME_ENTRY_get_data(ent);
    if (!data) return sig_strdup("");
    unsigned char *utf8 = NULL;
    int n = ASN1_STRING_to_UTF8(&utf8, data);
    if (n < 0 || !utf8) return sig_strdup("");
    char *res = sig_strdup_n((const char *)utf8, (size_t)n);
    OPENSSL_free(utf8);
    return res;
}

typedef struct sig_list {
    bp_sig_info *items;
    int len;
    int cap;
} sig_list;

static bp_sig_info *sig_list_push(sig_list *sl) {
    if (sl->len >= sl->cap) {
        int nc = sl->cap ? sl->cap * 2 : 4;
        bp_sig_info *p = (bp_sig_info *)realloc(sl->items, (size_t)nc * sizeof(*p));
        if (!p) return NULL;
        sl->items = p;
        sl->cap = nc;
    }
    bp_sig_info *si = &sl->items[sl->len++];
    memset(si, 0, sizeof(*si));
    return si;
}

static void verify_one_sig(const bp_doc *doc, bp_arena *arena, const char *field_name,
                           const bp_val *vdict, const char *ca_bundle_path,
                           sig_list *sl) {
    bp_sig_info *info = sig_list_push(sl);
    if (!info) return;

    info->field_name = sig_strdup(field_name);
    info->sub_filter = sig_val_to_str(bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "SubFilter"));
    info->reason = sig_val_to_str(bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "Reason"));
    info->location = sig_val_to_str(bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "Location"));
    info->signing_time = sig_val_to_str(bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "M"));
    info->signer_name = sig_val_to_str(bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "Name"));
    info->signer_email = sig_strdup("");
    info->issuer_name = sig_strdup("");
    info->status = BP_SIG_MALFORMED;

    bp_val *br = bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "ByteRange");
    bp_val *contents = bp_dict_get_resolved((bp_doc *)doc, arena, vdict, "Contents");
    if (!br || br->type != BP_VAL_ARRAY || br->u.arr.len != 4 ||
        !contents || contents->type != BP_VAL_STR || contents->u.str.len == 0) {
        snprintf(info->detail, sizeof(info->detail), "Missing or malformed /ByteRange or /Contents");
        return;
    }

    for (int i = 0; i < 4; i++) {
        info->byte_range[i] = bp_val_int(bp_resolve((bp_doc *)doc, arena, br->u.arr.items[i]), -1);
    }
    int64_t o0 = info->byte_range[0], l0 = info->byte_range[1];
    int64_t o1 = info->byte_range[2], l1 = info->byte_range[3];
    if (o0 < 0 || l0 < 0 || o1 < 0 || l1 < 0 ||
        (uint64_t)o0 + (uint64_t)l0 > (uint64_t)doc->data_len ||
        (uint64_t)o1 + (uint64_t)l1 > (uint64_t)doc->data_len ||
        o1 < o0 + l0) {
        snprintf(info->detail, sizeof(info->detail), "ByteRange out of document bounds");
        return;
    }
    info->covers_whole_doc = (o0 == 0 && (size_t)(o1 + l1) == doc->data_len) ? 1 : 0;

    bool is_detached = (strcmp(info->sub_filter, "adbe.pkcs7.detached") == 0 ||
                        strcmp(info->sub_filter, "ETSI.CAdES.detached") == 0);
    bool is_sha1 = (strcmp(info->sub_filter, "adbe.pkcs7.sha1") == 0);
    if (!is_detached && !is_sha1) {
        info->status = BP_SIG_UNSUPPORTED;
        snprintf(info->detail, sizeof(info->detail), "Unsupported SubFilter: %s", info->sub_filter);
        return;
    }

    const unsigned char *der = (const unsigned char *)contents->u.str.s;
    const unsigned char *der_p = der;
    CMS_ContentInfo *cms = d2i_CMS_ContentInfo(NULL, &der_p, (long)contents->u.str.len);
    if (!cms) {
        snprintf(info->detail, sizeof(info->detail), "Failed parsing CMS/PKCS#7 structure");
        return;
    }

    /* Build BIO of exact signed ByteRange bytes */
    BIO *content_bio = BIO_new(BIO_s_mem());
    if (!content_bio) {
        CMS_ContentInfo_free(cms);
        snprintf(info->detail, sizeof(info->detail), "Out of memory");
        return;
    }
    if (l0 > 0) BIO_write(content_bio, doc->data + (size_t)o0, (int)l0);
    if (l1 > 0) BIO_write(content_bio, doc->data + (size_t)o1, (int)l1);

    /* Step 1: Cryptographic signature & digest verification (ignoring cert chain trust first) */
    bool crypto_ok = false;
    if (is_detached) {
        crypto_ok = (CMS_verify(cms, NULL, NULL, content_bio, NULL,
                                CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY) == 1);
    } else {
        /* adbe.pkcs7.sha1: encapsulated content is the 20-byte SHA-1 digest of ByteRange */
        BIO *out_bio = BIO_new(BIO_s_mem());
        if (out_bio && CMS_verify(cms, NULL, NULL, NULL, out_bio,
                                  CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY) == 1) {
            BUF_MEM *bptr = NULL;
            BIO_get_mem_ptr(out_bio, &bptr);
            uint8_t md[EVP_MAX_MD_SIZE];
            unsigned int md_len = 0;
            EVP_MD_CTX *mctx = EVP_MD_CTX_new();
            if (mctx && EVP_DigestInit_ex(mctx, EVP_sha1(), NULL) == 1 &&
                (l0 == 0 || EVP_DigestUpdate(mctx, doc->data + (size_t)o0, (size_t)l0) == 1) &&
                (l1 == 0 || EVP_DigestUpdate(mctx, doc->data + (size_t)o1, (size_t)l1) == 1) &&
                EVP_DigestFinal_ex(mctx, md, &md_len) == 1) {
                if (bptr && bptr->length == md_len &&
                    CRYPTO_memcmp(bptr->data, md, md_len) == 0) {
                    crypto_ok = true;
                }
            }
            EVP_MD_CTX_free(mctx);
        }
        BIO_free(out_bio);
    }

    /* Extract signer cert metadata (CMS_get0_signers is populated by CMS_verify) */
    STACK_OF(X509) *signers = CMS_get0_signers(cms);
    X509 *signer_cert = (signers && sk_X509_num(signers) > 0) ? sk_X509_value(signers, 0) : NULL;
    if (signer_cert) {
        char *cn = x509_name_nid_str(X509_get_subject_name(signer_cert), NID_commonName);
        if (cn && cn[0]) { free(info->signer_name); info->signer_name = cn; }
        else free(cn);

        free(info->signer_email);
        info->signer_email = x509_name_nid_str(X509_get_subject_name(signer_cert), NID_pkcs9_emailAddress);
        free(info->issuer_name);
        info->issuer_name = x509_name_nid_str(X509_get_issuer_name(signer_cert), NID_commonName);

        info->cert_self_signed = (X509_NAME_cmp(X509_get_subject_name(signer_cert),
                                                X509_get_issuer_name(signer_cert)) == 0) ? 1 : 0;
        const ASN1_TIME *nb = X509_get0_notBefore(signer_cert);
        const ASN1_TIME *na = X509_get0_notAfter(signer_cert);
        time_t now_t = time(NULL);
        if ((nb && ASN1_TIME_cmp_time_t(nb, now_t) > 0) ||
            (na && ASN1_TIME_cmp_time_t(na, now_t) < 0)) {
            info->cert_expired = 1;
        }
    }

    if (!crypto_ok) {
        info->status = BP_SIG_INVALID_DIGEST;
        unsigned long e = ERR_get_error();
        if (e) ERR_error_string_n(e, info->detail, sizeof(info->detail));
        else snprintf(info->detail, sizeof(info->detail), "Signature digest mismatch or corrupted signature");
        ERR_clear_error();
        BIO_free(content_bio);
        sk_X509_free(signers);
        CMS_ContentInfo_free(cms);
        return;
    }

    /* Step 2: X.509 certificate chain verification against CA store */
    bool chain_ok = false;
    int vfy_err = X509_V_ERR_UNSPECIFIED;
    if (signer_cert) {
        X509_STORE *store = X509_STORE_new();
        if (store) {
            int loaded = 0;
            if (ca_bundle_path && ca_bundle_path[0]) {
                FILE *fca = fopen(ca_bundle_path, "rb");
                if (fca) {
                    X509 *ca_x = NULL;
                    while ((ca_x = PEM_read_X509(fca, NULL, NULL, NULL)) != NULL) {
                        if (X509_STORE_add_cert(store, ca_x) == 1) loaded = 1;
                        X509_free(ca_x);
                    }
                    ERR_clear_error();
                    fclose(fca);
                }
            } else {
                loaded = X509_STORE_set_default_paths(store);
            }
            if (loaded == 1) {
                STACK_OF(X509) *untrusted = CMS_get1_certs(cms);
                X509_STORE_CTX *sctx = X509_STORE_CTX_new();
                if (sctx && X509_STORE_CTX_init(sctx, store, signer_cert, untrusted) == 1) {
                    if (X509_verify_cert(sctx) == 1) {
                        chain_ok = true;
                    } else {
                        vfy_err = X509_STORE_CTX_get_error(sctx);
                    }
                }
                X509_STORE_CTX_free(sctx);
                sk_X509_pop_free(untrusted, X509_free);
            }
            X509_STORE_free(store);
        }
    }

    if (chain_ok) {
        info->status = BP_SIG_VALID;
        snprintf(info->detail, sizeof(info->detail),
                 info->covers_whole_doc ? "Valid signature (whole document)"
                                        : "Valid signature (incremental changes follow)");
    } else {
        info->status = BP_SIG_VALID_UNTRUSTED;
        snprintf(info->detail, sizeof(info->detail),
                 "Cryptographically valid, untrusted certificate: %s",
                 X509_verify_cert_error_string(vfy_err));
    }

    ERR_clear_error();
    BIO_free(content_bio);
    sk_X509_free(signers);
    CMS_ContentInfo_free(cms);
}

static void walk_sig_fields(const bp_doc *doc, bp_arena *arena, const bp_val *item,
                            const char *prefix, const char *inh_ft,
                            const char *ca_bundle_path, sig_list *sl, int depth) {
    if (!item || depth > 16) return;
    const bp_val *d = bp_resolve((bp_doc *)doc, arena, (bp_val *)item);
    if (!d || d->type != BP_VAL_DICT) return;

    bp_val *t_val = bp_dict_get_resolved((bp_doc *)doc, arena, d, "T");
    char *t_str = t_val ? sig_val_to_str(t_val) : NULL;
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
            full_name = sig_strdup(t_str);
        }
    } else {
        full_name = sig_strdup(prefix ? prefix : "");
    }
    free(t_str);

    bp_val *ft_val = bp_dict_get_resolved((bp_doc *)doc, arena, d, "FT");
    const char *ft = (ft_val && ft_val->type == BP_VAL_NAME) ? ft_val->u.str.s : inh_ft;

    if (ft && strcmp(ft, "Sig") == 0) {
        bp_val *v = bp_dict_get_resolved((bp_doc *)doc, arena, d, "V");
        if (v && v->type == BP_VAL_DICT) {
            verify_one_sig(doc, arena, full_name, v, ca_bundle_path, sl);
        }
    }

    bp_val *kids = bp_dict_get_resolved((bp_doc *)doc, arena, d, "Kids");
    if (kids && kids->type == BP_VAL_ARRAY) {
        for (int i = 0; i < kids->u.arr.len; i++) {
            walk_sig_fields(doc, arena, kids->u.arr.items[i], full_name, ft,
                            ca_bundle_path, sl, depth + 1);
        }
    }
    free(full_name);
}

int bp_verify_signatures(bp_doc *doc, const char *ca_bundle_path,
                         bp_sig_info **out_sigs, int *out_count) {
    if (!doc || !out_sigs || !out_count) return -1;
    *out_sigs = NULL;
    *out_count = 0;

    bp_arena arena;
    bp_arena_init(&arena, 65536);
    sig_list sl = {0};

    bp_val *cat = bp_load_obj(doc, &arena, doc->root_obj_num);
    if (cat && cat->type == BP_VAL_DICT) {
        bp_val *acro = bp_dict_get_resolved(doc, &arena, cat, "AcroForm");
        if (acro && acro->type == BP_VAL_DICT) {
            bp_val *fields = bp_dict_get_resolved(doc, &arena, acro, "Fields");
            if (fields && fields->type == BP_VAL_ARRAY) {
                for (int i = 0; i < fields->u.arr.len; i++) {
                    walk_sig_fields(doc, &arena, fields->u.arr.items[i], "", NULL,
                                    ca_bundle_path, &sl, 0);
                }
            }
        }
    }

    bp_arena_free(&arena);
    *out_sigs = sl.items;
    *out_count = sl.len;
    return 0;
}

void bp_free_signatures(bp_sig_info *sigs, int count) {
    if (!sigs) return;
    for (int i = 0; i < count; i++) {
        free(sigs[i].field_name);
        free(sigs[i].sub_filter);
        free(sigs[i].signer_name);
        free(sigs[i].signer_email);
        free(sigs[i].issuer_name);
        free(sigs[i].reason);
        free(sigs[i].location);
        free(sigs[i].signing_time);
    }
    free(sigs);
}

/* ==================== PDF Signing ==================== */

static bool load_signing_creds(const bp_sign_opts *opts,
                               X509 **out_cert, EVP_PKEY **out_key,
                               STACK_OF(X509) **out_chain,
                               char *err_buf, size_t err_cap) {
    *out_cert = NULL;
    *out_key = NULL;
    *out_chain = NULL;

    if (opts->p12_path && opts->p12_path[0]) {
        FILE *fp = fopen(opts->p12_path, "rb");
        if (!fp) { sig_set_err(err_buf, err_cap, "Cannot open PKCS#12 file"); return false; }
        PKCS12 *p12 = d2i_PKCS12_fp(fp, NULL);
        fclose(fp);
        if (!p12) { sig_set_err(err_buf, err_cap, "Failed parsing PKCS#12 bundle"); return false; }
        int ok = PKCS12_parse(p12, opts->key_password ? opts->key_password : "",
                              out_key, out_cert, out_chain);
        PKCS12_free(p12);
        if (ok != 1 || !*out_cert || !*out_key) {
            X509_free(*out_cert); *out_cert = NULL;
            EVP_PKEY_free(*out_key); *out_key = NULL;
            sk_X509_pop_free(*out_chain, X509_free); *out_chain = NULL;
            sig_set_err(err_buf, err_cap, "Failed unlocking PKCS#12 credentials");
            return false;
        }
        return true;
    }

    if (!opts->cert_pem_path || !opts->cert_pem_path[0] ||
        !opts->key_pem_path || !opts->key_pem_path[0]) {
        sig_set_err(err_buf, err_cap, "Must specify either p12_path or cert_pem_path + key_pem_path");
        return false;
    }

    FILE *fc = fopen(opts->cert_pem_path, "rb");
    if (!fc) { sig_set_err(err_buf, err_cap, "Cannot open certificate PEM file"); return false; }
    *out_cert = PEM_read_X509(fc, NULL, NULL, NULL);
    /* Any extra certs in the same PEM file go into the chain */
    STACK_OF(X509) *chain = sk_X509_new_null();
    if (*out_cert && chain) {
        X509 *extra = NULL;
        while ((extra = PEM_read_X509(fc, NULL, NULL, NULL)) != NULL) {
            sk_X509_push(chain, extra);
        }
        ERR_clear_error();
    }
    fclose(fc);
    if (!*out_cert) {
        sk_X509_pop_free(chain, X509_free);
        sig_set_err(err_buf, err_cap, "Failed reading certificate PEM");
        return false;
    }

    if (opts->chain_pem_path && opts->chain_pem_path[0] && chain) {
        FILE *fch = fopen(opts->chain_pem_path, "rb");
        if (fch) {
            X509 *extra = NULL;
            while ((extra = PEM_read_X509(fch, NULL, NULL, NULL)) != NULL) {
                sk_X509_push(chain, extra);
            }
            ERR_clear_error();
            fclose(fch);
        }
    }

    FILE *fk = fopen(opts->key_pem_path, "rb");
    if (!fk) {
        X509_free(*out_cert); *out_cert = NULL;
        sk_X509_pop_free(chain, X509_free);
        sig_set_err(err_buf, err_cap, "Cannot open private key PEM file");
        return false;
    }
    *out_key = PEM_read_PrivateKey(fk, NULL, NULL, (void *)opts->key_password);
    fclose(fk);
    if (!*out_key) {
        X509_free(*out_cert); *out_cert = NULL;
        sk_X509_pop_free(chain, X509_free);
        sig_set_err(err_buf, err_cap, "Failed reading private key PEM (wrong passphrase?)");
        return false;
    }

    *out_chain = (chain && sk_X509_num(chain) > 0) ? chain : NULL;
    if (!*out_chain) sk_X509_free(chain);
    return true;
}

static void format_pdf_date_utc(char out[80], char disp_date[40], char disp_time[40]) {
    time_t now = time(NULL);
    struct tm tm_utc;
#ifdef _WIN32
    gmtime_s(&tm_utc, &now);
#else
    gmtime_r(&now, &tm_utc);
#endif
    snprintf(out, 80, "D:%04d%02d%02d%02d%02d%02dZ",
             tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
             tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    snprintf(disp_date, 40, "%04d.%02d.%02d",
             tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday);
    snprintf(disp_time, 40, "%02d:%02d:%02d +00'00'",
             tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
}

static void sig_append_escaped_str(bp_buf *b, const char *s, size_t len) {
    bp_buf_putc(b, '(');
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '(' || c == ')' || c == '\\') bp_buf_putc(b, '\\');
        bp_buf_putc(b, c);
    }
    bp_buf_putc(b, ')');
}

/* Embed an RGBA8888 image as a Flate-compressed PDF /Image XObject + optional /SMask. */
static int write_rgba_image_xobject(bp_inc_writer *w, const uint8_t *rgba, int iw, int ih) {
    if (!rgba || iw <= 0 || ih <= 0) return 0;
    size_t npix = (size_t)iw * (size_t)ih;
    uint8_t *rgb = (uint8_t *)malloc(npix * 3u);
    uint8_t *alpha = (uint8_t *)malloc(npix);
    if (!rgb || !alpha) { free(rgb); free(alpha); return 0; }
    bool has_alpha = false;
    for (size_t i = 0; i < npix; i++) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
        uint8_t a = rgba[i * 4 + 3];
        alpha[i] = a;
        if (a < 255) has_alpha = true;
    }

    int smask_obj = 0;
    if (has_alpha) {
        uLongf zlen = compressBound((uLong)npix);
        uint8_t *zbuf = (uint8_t *)malloc(zlen);
        if (zbuf && compress2(zbuf, &zlen, alpha, (uLong)npix, 6) == Z_OK) {
            char ex[192];
            snprintf(ex, sizeof(ex),
                     "/Type /XObject /Subtype /Image /Width %d /Height %d "
                     "/ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode",
                     iw, ih);
            smask_obj = bp_inc_alloc_obj(w);
            bp_inc_write_stream_obj(w, smask_obj, ex, zbuf, (size_t)zlen);
        }
        free(zbuf);
    }

    int img_obj = 0;
    uLongf rlen = compressBound((uLong)(npix * 3u));
    uint8_t *zrgb = (uint8_t *)malloc(rlen);
    if (zrgb && compress2(zrgb, &rlen, rgb, (uLong)(npix * 3u), 6) == Z_OK) {
        char ex[256];
        if (smask_obj > 0) {
            snprintf(ex, sizeof(ex),
                     "/Type /XObject /Subtype /Image /Width %d /Height %d "
                     "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /SMask %d 0 R",
                     iw, ih, smask_obj);
        } else {
            snprintf(ex, sizeof(ex),
                     "/Type /XObject /Subtype /Image /Width %d /Height %d "
                     "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode",
                     iw, ih);
        }
        img_obj = bp_inc_alloc_obj(w);
        bp_inc_write_stream_obj(w, img_obj, ex, zrgb, (size_t)rlen);
    }
    free(zrgb);
    free(rgb);
    free(alpha);
    return img_obj;
}

/* Classic two-column Adobe Acrobat-style visible signature appearance:
 * - Subtle translucent center watermark emblem
 * - Left half: custom RGBA signature/logo image (if provided) OR large auto-wrapped signer name
 * - Right half: header label, signer name, date/time, optional reason & location */
static int write_visible_sig_appearance(bp_inc_writer *w, double bw, double bh,
                                        const bp_sign_opts *opts,
                                        const char *signer_cn, const char *signer_email,
                                        const char *disp_date, const char *disp_time) {
    if (bw < 20.0) bw = 220.0;
    if (bh < 12.0) bh = 64.0;
    if (!signer_cn || !signer_cn[0]) signer_cn = "Signer";

    int img_obj = 0;
    if (opts->sig_image_rgba && opts->sig_image_w > 0 && opts->sig_image_h > 0) {
        img_obj = write_rgba_image_xobject(w, opts->sig_image_rgba,
                                           opts->sig_image_w, opts->sig_image_h);
    }

    bp_buf stm;
    bp_buf_init(&stm, 1024);

    /* Clean white background (flush, matching Acrobat's signature box) */
    bp_buf_printf(&stm, "q\n1 1 1 rg 0 0 %.2f %.2f re f\n", bw, bh);

    /* Subtle smooth fountain-pen / verified seal watermark (omitted if hide_watermark != 0) */
    if (!opts->hide_watermark) {
        double cx = bw * 0.485, cy = bh * 0.50;
        double r = bh * 0.41;
        double k = r * 0.5523;
        bp_buf_printf(&stm,
                      "q /GS1 gs 0.16 0.42 0.72 RG %.2f w 1 J 1 j\n"
                      "%.2f %.2f m %.2f %.2f %.2f %.2f %.2f %.2f c "
                      "%.2f %.2f %.2f %.2f %.2f %.2f c "
                      "%.2f %.2f %.2f %.2f %.2f %.2f c "
                      "%.2f %.2f %.2f %.2f %.2f %.2f c S\n"
                      "%.2f %.2f m %.2f %.2f l %.2f %.2f l S Q\n",
                      bh * 0.024,
                      cx, cy + r, cx + k, cy + r, cx + r, cy + k, cx + r, cy,
                      cx + r, cy - k, cx + k, cy - r, cx, cy - r,
                      cx - k, cy - r, cx - r, cy - k, cx - r, cy,
                      cx - r, cy + k, cx - k, cy + r, cx, cy + r,
                      cx - r * 0.36, cy - r * 0.02,
                      cx - r * 0.08, cy - r * 0.32,
                      cx + r * 0.42, cy + r * 0.30);
    }

    /* Tight Adobe-style margins: text fills ~92% of box height */
    double pad_x = bw * 0.012;
    double pad_y = bh * 0.04;
    double lw = bw * 0.47 - pad_x;
    double lh = bh - pad_y * 2.0;

    if (img_obj > 0) {
        double iw = (double)opts->sig_image_w;
        double ih = (double)opts->sig_image_h;
        double scale = lw / iw;
        if (ih * scale > lh) scale = lh / ih;
        double dw = iw * scale;
        double dh = ih * scale;
        double dx = pad_x + (lw - dw) * 0.5;
        double dy = pad_y + (lh - dh) * 0.5;
        bp_buf_printf(&stm, "q %.2f 0 0 %.2f %.2f %.2f cm /SigImg Do Q\n",
                      dw, dh, dx, dy);
    } else {
        /* Split signer name into 1 or 2 balanced lines for the large left-column name */
        size_t slen = strlen(signer_cn);
        const char *split = NULL;
        if (slen > 6) {
            size_t best_dist = slen;
            for (size_t i = 1; i + 1 < slen; i++) {
                if (signer_cn[i] == ' ') {
                    size_t d = (i > slen / 2) ? (i - slen / 2) : (slen / 2 - i);
                    if (d < best_dist) { best_dist = d; split = signer_cn + i; }
                }
            }
        }
        const char *l1 = signer_cn;
        size_t l1_len = split ? (size_t)(split - signer_cn) : slen;
        const char *l2 = split ? (split + 1) : NULL;
        size_t l2_len = l2 ? strlen(l2) : 0;
        size_t max_chars = (l2_len > l1_len) ? l2_len : l1_len;
        if (max_chars < 1) max_chars = 1;

        int n_left = l2 ? 2 : 1;
        /* Cap height of Helvetica is ~0.72 * fs; fill lh tightly */
        double fs_h = (n_left == 1) ? (lh / 0.78) : (lh / 1.72);
        double fs_w = lw / ((double)max_chars * 0.54);
        double lfs = fs_h < fs_w ? fs_h : fs_w;
        if (lfs < 7.0) lfs = 7.0;

        bp_buf_printf(&stm, "BT /Helv %.2f Tf 0 0 0 rg\n", lfs);
        if (n_left == 1) {
            double y0 = (bh - lfs * 0.72) * 0.5;
            bp_buf_printf(&stm, "%.2f %.2f Td ", pad_x, y0);
            sig_append_escaped_str(&stm, l1, l1_len);
            bp_buf_puts(&stm, " Tj\n");
        } else {
            double lead = lfs * 0.98;
            double block_h = lead + lfs * 0.72;
            double y1 = (bh + block_h) * 0.5 - lfs * 0.72;
            bp_buf_printf(&stm, "%.2f %.2f Td ", pad_x, y1);
            sig_append_escaped_str(&stm, l1, l1_len);
            bp_buf_printf(&stm, " Tj 0 %.2f Td ", -lead);
            sig_append_escaped_str(&stm, l2, l2_len);
            bp_buf_puts(&stm, " Tj\n");
        }
        bp_buf_puts(&stm, "ET\n");
    }

    /* Right column [0.50*bw .. bw - pad_x] */
    const char *hdr = (opts->header_label && opts->header_label[0])
                      ? opts->header_label
                      : (opts->certify_mdp > 0 ? "Certified by" : "Digitally signed by");
    char lines[7][160];
    int n_lines = 0;
    snprintf(lines[n_lines++], 160, "%s", hdr);
    snprintf(lines[n_lines++], 160, "%s", signer_cn);
    if (opts->show_email && signer_email && signer_email[0] && n_lines < 7) {
        snprintf(lines[n_lines++], 160, "%s", signer_email);
    }
    snprintf(lines[n_lines++], 160, "Date: %s", disp_date);
    snprintf(lines[n_lines++], 160, "%s", disp_time);
    if (opts->reason && opts->reason[0] && n_lines < 7) {
        snprintf(lines[n_lines++], 160, "Reason: %s", opts->reason);
    }
    if (opts->location && opts->location[0] && n_lines < 7) {
        snprintf(lines[n_lines++], 160, "Location: %s", opts->location);
    }

    size_t max_rchars = 10;
    for (int i = 0; i < n_lines; i++) {
        size_t ll = strlen(lines[i]);
        if (ll > max_rchars) max_rchars = ll;
    }
    double rx = bw * 0.50;
    double rw = bw - rx - pad_x;
    double rfs_h = lh / ((double)(n_lines - 1) * 1.08 + 0.76);
    double rfs_w = rw / ((double)max_rchars * 0.49);
    double rfs = rfs_h < rfs_w ? rfs_h : rfs_w;
    if (rfs < 4.5) rfs = 4.5;

    double rlead = rfs * 1.08;
    double rblock_h = (double)(n_lines - 1) * rlead + rfs * 0.72;
    double ry = (bh + rblock_h) * 0.5 - rfs * 0.72;

    bp_buf_printf(&stm, "BT /Helv %.2f Tf 0 0 0 rg\n%.2f %.2f Td ", rfs, rx, ry);
    for (int i = 0; i < n_lines; i++) {
        if (i > 0) bp_buf_printf(&stm, "0 %.2f Td ", -rlead);
        sig_append_escaped_str(&stm, lines[i], strlen(lines[i]));
        bp_buf_puts(&stm, " Tj\n");
    }
    bp_buf_puts(&stm, "ET\nQ\n");

    char extra[512];
    if (img_obj > 0) {
        snprintf(extra, sizeof(extra),
                 "/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 %.2f %.2f] "
                 "/Resources << /Font << /Helv << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> "
                 "/ExtGState << /GS1 << /Type /ExtGState /ca 0.14 /CA 0.14 >> >> "
                 "/XObject << /SigImg %d 0 R >> >>",
                 bw, bh, img_obj);
    } else {
        snprintf(extra, sizeof(extra),
                 "/Type /XObject /Subtype /Form /FormType 1 /BBox [0 0 %.2f %.2f] "
                 "/Resources << /Font << /Helv << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> "
                 "/ExtGState << /GS1 << /Type /ExtGState /ca 0.14 /CA 0.14 >> >> >>",
                 bw, bh);
    }
    int ap_obj = bp_inc_alloc_obj(w);
    bp_inc_write_stream_obj(w, ap_obj, extra, stm.data, stm.len);
    bp_buf_free(&stm);
    return ap_obj;
}

int bp_sign_memory(bp_doc *doc, const bp_sign_opts *opts,
                   uint8_t **out_data, size_t *out_len,
                   char *err_buf, size_t err_cap) {
    if (!doc || !opts || !out_data || !out_len) {
        sig_set_err(err_buf, err_cap, "Invalid arguments");
        return -1;
    }
    *out_data = NULL;
    *out_len = 0;

    X509 *cert = NULL;
    EVP_PKEY *pkey = NULL;
    STACK_OF(X509) *chain = NULL;
    if (!load_signing_creds(opts, &cert, &pkey, &chain, err_buf, err_cap)) {
        return -1;
    }

    bp_inc_writer w;
    if (!bp_inc_init(&w, doc, err_buf, err_cap)) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        sk_X509_pop_free(chain, X509_free);
        return -1;
    }

    /* Apply any staged form edits before signing so they are covered by the signature */
    if (!bp_form_apply_edits_to_writer(doc, &w, err_buf, err_cap)) {
        bp_inc_free(&w);
        X509_free(cert);
        EVP_PKEY_free(pkey);
        sk_X509_pop_free(chain, X509_free);
        return -1;
    }

    bp_arena arena;
    bp_arena_init(&arena, 65536);

    char pdf_date[80], disp_date[40], disp_time[40];
    format_pdf_date_utc(pdf_date, disp_date, disp_time);
    char *signer_cn = x509_name_nid_str(X509_get_subject_name(cert), NID_commonName);
    char *signer_email = x509_name_nid_str(X509_get_subject_name(cert), NID_pkcs9_emailAddress);
    char auto_fname[32];
    const char *fname = NULL;
    if (opts->field_name && opts->field_name[0]) {
        fname = opts->field_name;
    } else {
        /* Auto-pick Signature1, Signature2, ... so counter-signing never collides */
        int existing_sigs = 0;
        bp_val *cat_tmp = bp_load_obj(doc, &arena, doc->root_obj_num);
        bp_val *af_tmp = cat_tmp ? bp_dict_get_resolved(doc, &arena, cat_tmp, "AcroForm") : NULL;
        bp_val *fl_tmp = af_tmp ? bp_dict_get_resolved(doc, &arena, af_tmp, "Fields") : NULL;
        if (fl_tmp && fl_tmp->type == BP_VAL_ARRAY) {
            for (int i = 0; i < fl_tmp->u.arr.len; i++) {
                bp_val *fd = bp_resolve(doc, &arena, fl_tmp->u.arr.items[i]);
                if (fd && fd->type == BP_VAL_DICT &&
                    bp_val_is_name(bp_dict_get_resolved(doc, &arena, fd, "FT"), "Sig")) {
                    existing_sigs++;
                }
            }
        }
        snprintf(auto_fname, sizeof(auto_fname), "Signature%d", existing_sigs + 1);
        fname = auto_fname;
    }

    /* Target page for the signature widget */
    int target_page = (opts->visible && opts->page_idx >= 0 && opts->page_idx < bp_page_count(doc))
                      ? opts->page_idx : 0;
    bp_page_resolved pi;
    bool have_page = (bp_resolve_page(doc, &arena, target_page, &pi) == 0);

    double rect[4] = {0, 0, 0, 0};
    int ap_obj = 0;
    if (opts->visible && have_page) {
        bp_page_box pb;
        if (bp_page_info(doc, target_page, &pb) == 0) {
            double pw = pb.x1 - pb.x0, ph = pb.y1 - pb.y0;
            rect[0] = pb.x0 + opts->x0 * pw;
            rect[2] = pb.x0 + opts->x1 * pw;
            rect[1] = pb.y0 + (1.0 - opts->y1) * ph;
            rect[3] = pb.y0 + (1.0 - opts->y0) * ph;
            ap_obj = write_visible_sig_appearance(&w, rect[2] - rect[0], rect[3] - rect[1],
                                                  opts, signer_cn, signer_email,
                                                  disp_date, disp_time);
        }
    }

    int sig_val_obj = bp_inc_alloc_obj(&w);
    int sig_field_obj = bp_inc_alloc_obj(&w);
    int mdp_p = (opts->certify_mdp >= 1 && opts->certify_mdp <= 3) ? opts->certify_mdp : 0;

    /* Write signature value dictionary with exact fixed-width ByteRange & Contents placeholders */
    bp_inc_begin_obj(&w, sig_val_obj);
    bp_buf_puts(&w.buf, "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached ");
    bp_buf_puts(&w.buf, "/Name ");
    bp_buf_append_pdf_str(&w.buf, (const uint8_t *)signer_cn, strlen(signer_cn));
    bp_buf_puts(&w.buf, " /M ");
    bp_buf_append_pdf_str(&w.buf, (const uint8_t *)pdf_date, strlen(pdf_date));
    if (opts->reason && opts->reason[0]) {
        bp_buf_puts(&w.buf, " /Reason ");
        bp_buf_append_pdf_str(&w.buf, (const uint8_t *)opts->reason, strlen(opts->reason));
    }
    if (opts->location && opts->location[0]) {
        bp_buf_puts(&w.buf, " /Location ");
        bp_buf_append_pdf_str(&w.buf, (const uint8_t *)opts->location, strlen(opts->location));
    }
    if (opts->contact_info && opts->contact_info[0]) {
        bp_buf_puts(&w.buf, " /ContactInfo ");
        bp_buf_append_pdf_str(&w.buf, (const uint8_t *)opts->contact_info, strlen(opts->contact_info));
    }
    if (mdp_p > 0) {
        bp_buf_printf(&w.buf,
                      " /Reference [<< /Type /SigRef /TransformMethod /DocMDP "
                      "/TransformParams << /Type /TransformParams /P %d /V /1.2 >> >>]",
                      mdp_p);
    }
    bp_buf_puts(&w.buf, " /ByteRange ");
    size_t br_pos = w.buf.len;
    const char *br_placeholder = "[0000000000 0000000000 0000000000 0000000000]";
    size_t br_len = strlen(br_placeholder);
    bp_buf_puts(&w.buf, br_placeholder);
    bp_buf_puts(&w.buf, " /Contents ");
    size_t lt_pos = w.buf.len;
    bp_buf_putc(&w.buf, '<');
    for (size_t i = 0; i < BP_SIG_HEX_RESERVE; i++) bp_buf_putc(&w.buf, '0');
    size_t gt_pos = w.buf.len;
    bp_buf_putc(&w.buf, '>');
    bp_buf_puts(&w.buf, " >>");
    bp_inc_end_obj(&w);

    /* Write signature field + widget dictionary */
    bp_inc_begin_obj(&w, sig_field_obj);
    bp_buf_puts(&w.buf, "<< /Type /Annot /Subtype /Widget /FT /Sig /F 132 /T ");
    bp_buf_append_pdf_str(&w.buf, (const uint8_t *)fname, strlen(fname));
    bp_buf_printf(&w.buf, " /V %d 0 R /Rect [%.2f %.2f %.2f %.2f]",
                  sig_val_obj, rect[0], rect[1], rect[2], rect[3]);
    if (have_page && pi.page_obj_num > 0) {
        bp_buf_printf(&w.buf, " /P %d 0 R", pi.page_obj_num);
    }
    if (ap_obj > 0) {
        bp_buf_printf(&w.buf, " /AP << /N %d 0 R >>", ap_obj);
    }
    bp_buf_puts(&w.buf, " >>");
    bp_inc_end_obj(&w);

    /* Attach widget to target page's /Annots */
    if (have_page && pi.page_obj_num > 0 && pi.page_dict) {
        bp_buf annots_raw;
        bp_buf_init(&annots_raw, 128);
        bp_buf_putc(&annots_raw, '[');
        bp_val *old_annots = bp_dict_get_resolved(doc, &arena, pi.page_dict, "Annots");
        if (old_annots && old_annots->type == BP_VAL_ARRAY) {
            for (int i = 0; i < old_annots->u.arr.len; i++) {
                if (i > 0) bp_buf_putc(&annots_raw, ' ');
                bp_buf_append_val(&annots_raw, doc, old_annots->u.arr.items[i]);
            }
            if (old_annots->u.arr.len > 0) bp_buf_putc(&annots_raw, ' ');
        }
        bp_buf_printf(&annots_raw, "%d 0 R]", sig_field_obj);
        bp_buf_putc(&annots_raw, '\0');
        bp_dict_override ov_p[1] = {{"Annots", (const char *)annots_raw.data}};
        bp_inc_write_dict_obj(&w, pi.page_obj_num, pi.page_dict, ov_p, 1);
        bp_buf_free(&annots_raw);
    }

    /* Update /Catalog and /AcroForm to include sig_field_obj and /SigFlags 3 */
    bp_val *cat = bp_load_obj(doc, &arena, doc->root_obj_num);
    bp_val *acro_raw_ref = cat ? bp_dict_get(cat, "AcroForm") : NULL;
    bp_val *acro_dict = cat ? bp_dict_get_resolved(doc, &arena, cat, "AcroForm") : NULL;

    bp_buf fields_raw;
    bp_buf_init(&fields_raw, 128);
    bp_buf_putc(&fields_raw, '[');
    if (acro_dict && acro_dict->type == BP_VAL_DICT) {
        bp_val *old_f = bp_dict_get_resolved(doc, &arena, acro_dict, "Fields");
        if (old_f && old_f->type == BP_VAL_ARRAY) {
            for (int i = 0; i < old_f->u.arr.len; i++) {
                if (i > 0) bp_buf_putc(&fields_raw, ' ');
                bp_buf_append_val(&fields_raw, doc, old_f->u.arr.items[i]);
            }
            if (old_f->u.arr.len > 0) bp_buf_putc(&fields_raw, ' ');
        }
    }
    bp_buf_printf(&fields_raw, "%d 0 R]", sig_field_obj);
    bp_buf_putc(&fields_raw, '\0');

    bp_dict_override ov_af[2] = {
        {"Fields", (const char *)fields_raw.data},
        {"SigFlags", "3"}
    };

    char perms_raw[64] = {0};
    if (mdp_p > 0) {
        snprintf(perms_raw, sizeof(perms_raw), "<< /DocMDP %d 0 R >>", sig_val_obj);
    }

    if (acro_raw_ref && acro_raw_ref->type == BP_VAL_REF && acro_dict) {
        bp_inc_write_dict_obj(&w, acro_raw_ref->u.ref.num, acro_dict, ov_af, 2);
        if (mdp_p > 0) {
            bp_dict_override ov_cat[1] = {{"Perms", perms_raw}};
            bp_inc_write_dict_obj(&w, doc->root_obj_num, cat, ov_cat, 1);
        }
    } else {
        int af_obj = bp_inc_alloc_obj(&w);
        bp_inc_write_dict_obj(&w, af_obj, acro_dict, ov_af, 2);
        char af_ref_s[32];
        snprintf(af_ref_s, sizeof(af_ref_s), "%d 0 R", af_obj);
        if (mdp_p > 0) {
            bp_dict_override ov_cat[2] = {{"AcroForm", af_ref_s}, {"Perms", perms_raw}};
            bp_inc_write_dict_obj(&w, doc->root_obj_num, cat, ov_cat, 2);
        } else {
            bp_dict_override ov_cat[1] = {{"AcroForm", af_ref_s}};
            bp_inc_write_dict_obj(&w, doc->root_obj_num, cat, ov_cat, 1);
        }
    }
    bp_buf_free(&fields_raw);
    free(signer_cn);
    free(signer_email);
    bp_arena_free(&arena);

    if (!bp_inc_finish(&w, doc->root_obj_num)) {
        bp_inc_free(&w);
        X509_free(cert);
        EVP_PKEY_free(pkey);
        sk_X509_pop_free(chain, X509_free);
        sig_set_err(err_buf, err_cap, "Failed finalizing incremental PDF update");
        return -1;
    }

    /* Patch exact /ByteRange in place without shifting any byte offsets */
    size_t total_len = w.buf.len;
    size_t l0 = lt_pos;
    size_t r1 = gt_pos + 1;
    size_t l1 = total_len - r1;
    char br_real[64];
    int n_br = snprintf(br_real, sizeof(br_real), "[0 %zu %zu %zu]", l0, r1, l1);
    if (n_br <= 0 || (size_t)n_br > br_len) {
        bp_inc_free(&w);
        X509_free(cert);
        EVP_PKEY_free(pkey);
        sk_X509_pop_free(chain, X509_free);
        sig_set_err(err_buf, err_cap, "ByteRange exceeds placeholder width");
        return -1;
    }
    memcpy(w.buf.data + br_pos, br_real, (size_t)n_br);
    if ((size_t)n_br < br_len) {
        memset(w.buf.data + br_pos + (size_t)n_br, ' ', br_len - (size_t)n_br);
    }

    /* Compute CMS SHA-256 detached signature over the exact ByteRange */
    BIO *bio = BIO_new(BIO_s_mem());
    bool sign_ok = false;
    unsigned char *der = NULL;
    int der_len = 0;

    if (bio) {
        BIO_write(bio, w.buf.data, (int)l0);
        BIO_write(bio, w.buf.data + r1, (int)l1);
        unsigned int flags = CMS_DETACHED | CMS_BINARY | CMS_PARTIAL;
        CMS_ContentInfo *cms = CMS_sign(NULL, NULL, chain, NULL, flags);
        if (cms &&
            CMS_add1_signer(cms, cert, pkey, EVP_sha256(), CMS_DETACHED | CMS_BINARY) != NULL &&
            CMS_final(cms, bio, NULL, CMS_DETACHED | CMS_BINARY) == 1) {
            der_len = i2d_CMS_ContentInfo(cms, &der);
            if (der_len > 0 && (size_t)der_len * 2u <= BP_SIG_HEX_RESERVE) {
                sign_ok = true;
            }
        }
        CMS_ContentInfo_free(cms);
        BIO_free(bio);
    }

    X509_free(cert);
    EVP_PKEY_free(pkey);
    sk_X509_pop_free(chain, X509_free);

    if (!sign_ok || !der) {
        OPENSSL_free(der);
        bp_inc_free(&w);
        sig_set_err(err_buf, err_cap, "Failed generating CMS signature");
        ERR_clear_error();
        return -1;
    }

    static const char hex[] = "0123456789ABCDEF";
    uint8_t *dst = w.buf.data + lt_pos + 1;
    for (int i = 0; i < der_len; i++) {
        dst[i * 2] = (uint8_t)hex[der[i] >> 4];
        dst[i * 2 + 1] = (uint8_t)hex[der[i] & 0x0F];
    }
    OPENSSL_free(der);

    *out_data = w.buf.data;
    *out_len = w.buf.len;
    w.buf.data = NULL;
    bp_inc_free(&w);
    return 0;
}

int bp_sign_file(bp_doc *doc, const bp_sign_opts *opts, const char *out_path,
                 char *err_buf, size_t err_cap) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (bp_sign_memory(doc, opts, &data, &len, err_buf, err_cap) != 0) return -1;
    bool ok = bp_write_file_bytes(out_path, data, len, err_buf, err_cap);
    free(data);
    return ok ? 0 : -1;
}

static bool add_x509_ext(X509 *cert, int nid, const char *val) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, cert, cert, NULL, NULL, 0);
    X509_EXTENSION *ex = X509V3_EXT_conf_nid(NULL, &ctx, nid, val);
    if (!ex) return false;
    bool ok = (X509_add_ext(cert, ex, -1) == 1);
    X509_EXTENSION_free(ex);
    return ok;
}

int bp_create_digital_id(const bp_digital_id_opts *opts, const char *out_p12_path,
                         char *err_buf, size_t err_cap) {
    if (!opts || !opts->common_name || !opts->common_name[0] ||
        !out_p12_path || !out_p12_path[0]) {
        sig_set_err(err_buf, err_cap, "common_name and out_p12_path are required");
        return -1;
    }
    int bits = (opts->key_bits == 4096) ? 4096 : 2048;
    int days = (opts->validity_days > 0) ? opts->validity_days : 1825;

    EVP_PKEY *pkey = EVP_RSA_gen((unsigned int)bits);
    if (!pkey) {
        sig_set_err(err_buf, err_cap, "Failed generating RSA key pair");
        return -1;
    }

    X509 *cert = X509_new();
    if (!cert) {
        EVP_PKEY_free(pkey);
        sig_set_err(err_buf, err_cap, "Out of memory");
        return -1;
    }

    bool ok = true;
    ok = ok && (X509_set_version(cert, 2) == 1); /* X.509 v3 */

    uint64_t serial = 0;
    if (RAND_bytes((unsigned char *)&serial, sizeof(serial)) != 1) serial = (uint64_t)time(NULL);
    serial &= 0x7FFFFFFFFFFFFFFFULL;
    if (serial == 0) serial = 1;
    ASN1_INTEGER *ser = ASN1_INTEGER_new();
    if (!ser || ASN1_INTEGER_set_uint64(ser, serial) != 1 || X509_set_serialNumber(cert, ser) != 1) {
        ok = false;
    }
    ASN1_INTEGER_free(ser);

    ok = ok && (X509_gmtime_adj(X509_getm_notBefore(cert), 0) != NULL);
    ok = ok && (X509_gmtime_adj(X509_getm_notAfter(cert), (long)days * 86400L) != NULL);
    ok = ok && (X509_set_pubkey(cert, pkey) == 1);

    X509_NAME *subj = X509_NAME_new();
    ok = ok && (subj != NULL);
    if (ok) ok = (X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_UTF8,
                                             (const unsigned char *)opts->common_name, -1, -1, 0) == 1);
    if (ok && opts->email && opts->email[0]) {
        ok = (X509_NAME_add_entry_by_txt(subj, "emailAddress", MBSTRING_UTF8,
                                         (const unsigned char *)opts->email, -1, -1, 0) == 1);
    }
    if (ok && opts->organization && opts->organization[0]) {
        ok = (X509_NAME_add_entry_by_txt(subj, "O", MBSTRING_UTF8,
                                         (const unsigned char *)opts->organization, -1, -1, 0) == 1);
    }
    if (ok && opts->org_unit && opts->org_unit[0]) {
        ok = (X509_NAME_add_entry_by_txt(subj, "OU", MBSTRING_UTF8,
                                         (const unsigned char *)opts->org_unit, -1, -1, 0) == 1);
    }
    if (ok && opts->country && opts->country[0]) {
        ok = (X509_NAME_add_entry_by_txt(subj, "C", MBSTRING_ASC,
                                         (const unsigned char *)opts->country, -1, -1, 0) == 1);
    }
    if (ok) ok = (X509_set_subject_name(cert, subj) == 1);
    if (ok) ok = (X509_set_issuer_name(cert, subj) == 1);
    X509_NAME_free(subj);
    if (ok) ok = add_x509_ext(cert, NID_basic_constraints, "critical,CA:FALSE");
    if (ok) ok = add_x509_ext(cert, NID_key_usage, "critical,digitalSignature,nonRepudiation");
    if (ok) ok = (X509_sign(cert, pkey, EVP_sha256()) > 0);

    if (!ok) {
        X509_free(cert);
        EVP_PKEY_free(pkey);
        ERR_clear_error();
        sig_set_err(err_buf, err_cap, "Failed creating self-signed X.509 certificate");
        return -1;
    }

    const char *pw = opts->password ? opts->password : "";
    PKCS12 *p12 = PKCS12_create(pw, opts->common_name, pkey, cert, NULL, 0, 0, 0, 0, 0);
    X509_free(cert);
    EVP_PKEY_free(pkey);
    if (!p12) {
        ERR_clear_error();
        sig_set_err(err_buf, err_cap, "Failed creating PKCS#12 Digital ID");
        return -1;
    }

    FILE *fp = fopen(out_p12_path, "wb");
    if (!fp) {
        PKCS12_free(p12);
        sig_set_err(err_buf, err_cap, "Cannot open output .p12 path for writing");
        return -1;
    }
    int wrote = i2d_PKCS12_fp(fp, p12);
    if (fclose(fp) != 0) wrote = 0;
    PKCS12_free(p12);
    if (wrote != 1) {
        ERR_clear_error();
        sig_set_err(err_buf, err_cap, "Failed writing PKCS#12 file");
        return -1;
    }
    return 0;
}
