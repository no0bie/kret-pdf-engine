/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Standard security handler password authentication and object decryption.
 *
 * Supported algorithms are the 40-bit RC4 of the PDF Standard security
 * handler revision 2 (V1/R2) and the 128-bit RC4 and AES-128 (V2/AESV2
 * crypt filters) revisions (R3/V2 and R4/V4). All cryptography goes through
 * OpenSSL's EVP interfaces; the legacy provider is loaded only into a
 * private library context so RC4 is available without changing the
 * process-wide provider configuration. Plaintext exists only in
 * the caller's memory: file-backed documents are decrypted after mmap/read
 * into library-managed buffers, never through temporary files.
 */
#include "bp_internal.h"

#ifdef BP_HAVE_OPENSSL

#include <stdarg.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#if OPENSSL_VERSION_NUMBER < 0x30000000L
#error "PDF encryption support requires OpenSSL 3.0 or newer"
#endif
#include <openssl/core_names.h>
#include <openssl/provider.h>

#define BP_CRYPT_KEY_LEN 16            /* 128-bit file/object key (R3/R4) */
#define BP_CRYPT_KEY_MAX 32            /* 256-bit file key (R5/R6 AESV3) */
#define BP_CRYPT_RC4_40_KEY_LEN 5      /* ISO 32000-1, revision 2 (40 bits) */
#define BP_CRYPT_MAX_ID_LEN 4096
#define BP_CRYPT_STR_DEPTH 256

#define BP_CRYPT_ERR_UNSUPPORTED \
    "Unsupported encrypted PDF password security: only RC4-40 (V1/R2), RC4-128, AES-128 and AES-256 (V5/R5/R6) are supported"
#define BP_CRYPT_ERR_MALFORMED "Invalid encrypted PDF password security dictionary"
#define BP_CRYPT_ERR_MISSING "PDF is encrypted; a valid password is required"
#define BP_CRYPT_ERR_WRONG "Incorrect PDF password"
#define BP_CRYPT_ERR_NOMEM "Out of memory while checking PDF password"

/* ISO 32000-1, Algorithm 2, padding string. */
static const uint8_t bp_crypt_padding[32] = {
    0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41,
    0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
    0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80,
    0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A
};

typedef struct bp_crypt_lib {
    OSSL_LIB_CTX *libctx;
    OSSL_PROVIDER *default_provider;
    OSSL_PROVIDER *legacy_provider;
    EVP_CIPHER *rc4;
    EVP_CIPHER *aes128_cbc;
    EVP_CIPHER *aes256_cbc;
    EVP_CIPHER *aes256_ecb;
    EVP_MD *md5;
    EVP_MD *sha256;
    EVP_MD *sha384;
    EVP_MD *sha512;
} bp_crypt_lib;

static bp_crypt_lib bp_crypt_evp;
static pthread_once_t bp_crypt_once = PTHREAD_ONCE_INIT;

static void bp_crypt_set_err(char *err_buf, size_t err_cap, const char *fmt, ...) {
    if (!err_buf || err_cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(err_buf, err_cap, fmt, ap);
    va_end(ap);
    if (n < 0) err_buf[0] = '\0';
}

static void bp_crypt_lib_init(void) {
    bp_crypt_evp.libctx = OSSL_LIB_CTX_new();
    if (!bp_crypt_evp.libctx) return;
    bp_crypt_evp.default_provider = OSSL_PROVIDER_load(bp_crypt_evp.libctx, "default");
    if (!bp_crypt_evp.default_provider) return;
    /* RC4 lives in the legacy provider on OpenSSL 3+. If it is not installed
     * AES-128 still works; RC4 authentication/decryption fails closed. */
    bp_crypt_evp.legacy_provider = OSSL_PROVIDER_load(bp_crypt_evp.libctx, "legacy");
    bp_crypt_evp.md5 = EVP_MD_fetch(bp_crypt_evp.libctx, "MD5", NULL);
    bp_crypt_evp.sha256 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA2-256", NULL);
    if (!bp_crypt_evp.sha256) bp_crypt_evp.sha256 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA256", NULL);
    bp_crypt_evp.sha384 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA2-384", NULL);
    if (!bp_crypt_evp.sha384) bp_crypt_evp.sha384 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA384", NULL);
    bp_crypt_evp.sha512 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA2-512", NULL);
    if (!bp_crypt_evp.sha512) bp_crypt_evp.sha512 = EVP_MD_fetch(bp_crypt_evp.libctx, "SHA512", NULL);
    bp_crypt_evp.aes128_cbc = EVP_CIPHER_fetch(bp_crypt_evp.libctx, "AES-128-CBC", NULL);
    bp_crypt_evp.aes256_cbc = EVP_CIPHER_fetch(bp_crypt_evp.libctx, "AES-256-CBC", NULL);
    bp_crypt_evp.aes256_ecb = EVP_CIPHER_fetch(bp_crypt_evp.libctx, "AES-256-ECB", NULL);
    if (bp_crypt_evp.legacy_provider)
        bp_crypt_evp.rc4 = EVP_CIPHER_fetch(bp_crypt_evp.libctx, "RC4", NULL);
}

static void bp_crypt_lib_ensure(void) {
    (void)pthread_once(&bp_crypt_once, bp_crypt_lib_init);
}

static bool bp_crypt_available(bp_crypt_alg alg) {
    bp_crypt_lib_ensure();
    if (alg == BP_CRYPT_ALG_RC4) return bp_crypt_evp.rc4 != NULL;
    if (alg == BP_CRYPT_ALG_AES128)
        return bp_crypt_evp.aes128_cbc != NULL && bp_crypt_evp.md5 != NULL;
    if (alg == BP_CRYPT_ALG_AES256)
        return bp_crypt_evp.aes256_cbc != NULL && bp_crypt_evp.aes128_cbc != NULL &&
               bp_crypt_evp.aes256_ecb != NULL && bp_crypt_evp.sha256 != NULL &&
               bp_crypt_evp.sha384 != NULL && bp_crypt_evp.sha512 != NULL;
    return true;
}

static bool bp_crypt_md5_parts(const uint8_t *const *parts, const size_t *lens,
                               int n_parts, uint8_t out[16]) {
    if (!bp_crypt_evp.md5) return false;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DigestInit_ex2(ctx, bp_crypt_evp.md5, NULL) == 1;
    for (int i = 0; ok && i < n_parts; i++) {
        if (lens[i] > 0 && EVP_DigestUpdate(ctx, parts[i], lens[i]) != 1) ok = false;
    }
    unsigned int out_len = 0;
    if (ok && (EVP_DigestFinal_ex(ctx, out, &out_len) != 1 || out_len != 16)) ok = false;
    EVP_MD_CTX_free(ctx);
    return ok;
}

static bool bp_crypt_md5(const uint8_t *data, size_t len, uint8_t out[16]) {
    const uint8_t *parts[1] = {data};
    size_t lens[1] = {len};
    return bp_crypt_md5_parts(parts, lens, 1, out);
}

/* RC4 is symmetric. EVP output is staged in a small scratch buffer so the
 * call never relies on in-place EVP stream-cipher behaviour. */
static bool bp_crypt_rc4_apply(const uint8_t *key, int key_len,
                               uint8_t *buf, size_t len) {
    EVP_CIPHER *cipher = bp_crypt_evp.rc4;
    if (!cipher || key_len <= 0 || key_len > BP_CRYPT_KEY_LEN) return false;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;

    bool ok = EVP_EncryptInit_ex2(ctx, cipher, NULL, NULL, NULL) == 1 &&
              EVP_CIPHER_CTX_set_key_length(ctx, key_len) == 1 &&
              EVP_EncryptInit_ex2(ctx, NULL, key, NULL, NULL) == 1;
    uint8_t scratch[4096];
    size_t off = 0;
    while (ok && off < len) {
        size_t n = len - off;
        if (n > sizeof(scratch)) n = sizeof(scratch);
        int out_len = 0;
        if (EVP_EncryptUpdate(ctx, scratch, &out_len, buf + off, (int)n) != 1 ||
            out_len != (int)n) {
            ok = false;
            break;
        }
        memcpy(buf + off, scratch, n);
        off += n;
    }
    if (ok) {
        int fin_len = 0;
        uint8_t fin[EVP_MAX_BLOCK_LENGTH];
        if (EVP_EncryptFinal_ex(ctx, fin, &fin_len) != 1 || fin_len != 0) ok = false;
        OPENSSL_cleanse(fin, sizeof(fin));
    }
    OPENSSL_cleanse(scratch, sizeof(scratch));
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

/* AES-CBC with the PDF AESV2/AESV3 layout: 16-byte IV prefix followed by
 * PKCS#7-padded ciphertext. EVP handles CBC; the final block's padding is
 * checked here and removed. On success the caller owns *plain_out. */
static bool bp_crypt_aes_cbc_decrypt(EVP_CIPHER *cipher, const uint8_t *key,
                                     const uint8_t *in, size_t in_len,
                                     uint8_t **plain_out, size_t *plain_len_out) {
    if (!cipher || !in || in_len < 32 || (in_len - 16) % 16 != 0)
        return false;
    size_t ct_len = in_len - 16;
    uint8_t *plain = (uint8_t *)malloc(ct_len);
    if (!plain) return false;

    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    bool ok = ctx != NULL;
    if (ok) ok = EVP_DecryptInit_ex2(ctx, cipher, key, in, NULL) == 1;
    if (ok) ok = EVP_CIPHER_CTX_set_padding(ctx, 0) == 1;

    size_t off = 0, total = 0;
    while (ok && off < ct_len) {
        size_t chunk = ct_len - off;
        if (chunk > 0x40000000u) chunk = 0x40000000u;
        chunk -= chunk % 16u;
        if (chunk == 0) { ok = false; break; }
        int out_len = 0;
        if (EVP_DecryptUpdate(ctx, plain + total, &out_len,
                              in + 16 + off, (int)chunk) != 1) {
            ok = false;
            break;
        }
        off += chunk;
        total += (size_t)out_len;
    }
    uint8_t fin[EVP_MAX_BLOCK_LENGTH];
    int fin_len = 0;
    if (ok) {
        if (EVP_DecryptFinal_ex(ctx, fin, &fin_len) != 1 ||
            fin_len < 0 || (size_t)fin_len > ct_len - total) {
            ok = false;
        } else if (fin_len > 0) {
            memcpy(plain + total, fin, (size_t)fin_len);
            total += (size_t)fin_len;
        }
    }
    OPENSSL_cleanse(fin, sizeof(fin));
    if (ctx) EVP_CIPHER_CTX_free(ctx);
    if (ok && total != ct_len) ok = false;

    size_t pad = 0;
    if (ok) {
        pad = plain[ct_len - 1];
        if (pad < 1 || pad > 16 || pad > ct_len) {
            ok = false;
        } else {
            for (size_t i = 0; i < pad; i++) {
                if (plain[ct_len - 1 - i] != pad) { ok = false; break; }
            }
        }
    }
    if (!ok) {
        OPENSSL_cleanse(plain, ct_len);
        free(plain);
        return false;
    }
    *plain_out = plain;
    *plain_len_out = ct_len - pad;
    return true;
}

/* Object key from ISO 32000-1 Algorithm 1. AESV2 appends the "sAlT" salt.
 * The object key is min(n + 5, 16) bytes: 10 bytes for a 40-bit file key
 * (revision 2) and 16 bytes for the 128-bit revisions. */
static bool bp_crypt_object_key(const bp_doc *doc, bp_crypt_alg alg,
                                int obj_num, int gen_num, uint8_t key[BP_CRYPT_KEY_MAX],
                                int *key_len_out) {
    if (!key_len_out || doc->encrypt_key_len <= 0 ||
        doc->encrypt_key_len > BP_CRYPT_KEY_MAX)
        return false;
    /* ISO 32000-2 §7.6.3.3: AES-256 (AESV3) uses the 32-byte file key directly
     * without per-object MD5 derivation. */
    if (alg == BP_CRYPT_ALG_AES256) {
        if (doc->encrypt_key_len != 32) return false;
        memcpy(key, doc->encrypt_key, 32);
        *key_len_out = 32;
        return true;
    }
    if (doc->encrypt_key_len > BP_CRYPT_KEY_LEN) return false;
    uint8_t suffix[9];
    size_t suffix_len = 0;
    uint32_t onum = (uint32_t)obj_num;
    uint32_t gnum = (uint32_t)gen_num;
    suffix[suffix_len++] = (uint8_t)(onum & 0xFFu);
    suffix[suffix_len++] = (uint8_t)((onum >> 8) & 0xFFu);
    suffix[suffix_len++] = (uint8_t)((onum >> 16) & 0xFFu);
    suffix[suffix_len++] = (uint8_t)(gnum & 0xFFu);
    suffix[suffix_len++] = (uint8_t)((gnum >> 8) & 0xFFu);
    if (alg == BP_CRYPT_ALG_AES128) {
        suffix[suffix_len++] = 0x73; /* s */
        suffix[suffix_len++] = 0x41; /* A */
        suffix[suffix_len++] = 0x6C; /* l */
        suffix[suffix_len++] = 0x54; /* T */
    }
    const uint8_t *parts[2] = {doc->encrypt_key, suffix};
    size_t lens[2] = {(size_t)doc->encrypt_key_len, suffix_len};
    uint8_t digest[16];
    if (!bp_crypt_md5_parts(parts, lens, 2, digest)) return false;
    int key_len = doc->encrypt_key_len + 5;
    if (key_len > BP_CRYPT_KEY_LEN) key_len = BP_CRYPT_KEY_LEN;
    memcpy(key, digest, (size_t)key_len);
    OPENSSL_cleanse(digest, sizeof(digest));
    *key_len_out = key_len;
    return true;
}

static bool bp_decrypt_one_string(const uint8_t obj_key[BP_CRYPT_KEY_MAX],
                                  int obj_key_len, bp_crypt_alg alg, bp_arena *arena,
                                  bp_val *val) {
    const uint8_t *src = (const uint8_t *)val->u.str.s;
    size_t src_len = val->u.str.len;
    if (!src) return false;
    if (alg == BP_CRYPT_ALG_RC4) {
        char *dst = (char *)bp_arena_alloc(arena, src_len + 1);
        if (!dst) return false;
        if (src_len > 0) memcpy(dst, src, src_len);
        dst[src_len] = '\0';
        if (src_len > 0 && !bp_crypt_rc4_apply(obj_key, obj_key_len,
                                                 (uint8_t *)dst, src_len))
            return false;
        val->u.str.s = dst;
        return true;
    }
    if (alg == BP_CRYPT_ALG_AES128 || alg == BP_CRYPT_ALG_AES256) {
        int want_len = (alg == BP_CRYPT_ALG_AES256) ? 32 : BP_CRYPT_KEY_LEN;
        if (obj_key_len != want_len) return false;
        if (alg == BP_CRYPT_ALG_AES256 && src_len == 0) return true;
        EVP_CIPHER *cipher = (alg == BP_CRYPT_ALG_AES256) ? bp_crypt_evp.aes256_cbc : bp_crypt_evp.aes128_cbc;
        uint8_t *plain = NULL;
        size_t plain_len = 0;
        if (!bp_crypt_aes_cbc_decrypt(cipher, obj_key, src, src_len, &plain, &plain_len))
            return false;
        char *dst = (char *)bp_arena_alloc(arena, plain_len + 1);
        if (!dst) {
            OPENSSL_cleanse(plain, plain_len);
            free(plain);
            return false;
        }
        if (plain_len > 0) memcpy(dst, plain, plain_len);
        dst[plain_len] = '\0';
        OPENSSL_cleanse(plain, plain_len);
        free(plain);
        val->u.str.s = dst;
        val->u.str.len = plain_len;
        return true;
    }
    return true;
}

static bool bp_decrypt_strings_rec(const uint8_t obj_key[BP_CRYPT_KEY_MAX],
                                   int obj_key_len, bp_crypt_alg alg, bp_arena *arena,
                                   bp_val *val, int depth) {
    if (!val) return true;
    if (depth > BP_CRYPT_STR_DEPTH) return false;
    switch (val->type) {
        case BP_VAL_STR:
            return bp_decrypt_one_string(obj_key, obj_key_len, alg, arena, val);
        case BP_VAL_ARRAY:
            for (int i = 0; i < val->u.arr.len; i++) {
                if (!bp_decrypt_strings_rec(obj_key, obj_key_len, alg, arena,
                                            val->u.arr.items[i], depth + 1))
                    return false;
            }
            return true;
        case BP_VAL_DICT:
            for (int i = 0; i < val->u.dict.len; i++) {
                if (!bp_decrypt_strings_rec(obj_key, obj_key_len, alg, arena,
                                            val->u.dict.kvs[i].val, depth + 1))
                    return false;
            }
            return true;
        case BP_VAL_STREAM:
            return bp_decrypt_strings_rec(obj_key, obj_key_len, alg, arena,
                                          val->u.stream.dict, depth + 1);
        default:
            return true;
    }
}

bool bp_crypt_decrypt_strings(bp_doc *doc, bp_arena *arena, bp_val *val,
                              int obj_num, int gen_num) {
    if (!doc || !doc->encrypted || !val || doc->encrypt_str_alg == BP_CRYPT_ALG_NONE)
        return true;
    uint8_t obj_key[BP_CRYPT_KEY_MAX];
    int obj_key_len = 0;
    if (!bp_crypt_object_key(doc, doc->encrypt_str_alg, obj_num, gen_num, obj_key,
                             &obj_key_len))
        return false;
    bool ok = bp_decrypt_strings_rec(obj_key, obj_key_len, doc->encrypt_str_alg,
                                     arena, val, 0);
    OPENSSL_cleanse(obj_key, sizeof(obj_key));
    return ok;
}

bool bp_crypt_stream_exempt(const bp_doc *doc, const bp_val *dict) {
    if (!doc || !dict || dict->type != BP_VAL_DICT) return false;
    bp_val *type = bp_dict_get(dict, "Type");
    if (bp_val_is_name(type, "XRef")) return true;
    if (!doc->encrypt_metadata && bp_val_is_name(type, "Metadata")) return true;
    return false;
}

static bool bp_crypt_dict_has_crypt_filter(bp_doc *doc, bp_arena *arena,
                                           const bp_val *dict) {
    bp_val *filter = bp_dict_get_resolved(doc, arena, dict, "Filter");
    if (!filter) return false;
    if (filter->type == BP_VAL_NAME) return strcmp(filter->u.str.s, "Crypt") == 0;
    if (filter->type == BP_VAL_ARRAY) {
        for (int i = 0; i < filter->u.arr.len; i++) {
            bp_val *item = bp_resolve(doc, arena, filter->u.arr.items[i]);
            if (item && item->type == BP_VAL_NAME && strcmp(item->u.str.s, "Crypt") == 0)
                return true;
        }
    }
    return false;
}

bool bp_crypt_decrypt_stream_data(bp_doc *doc, bp_arena *arena, const bp_val *stm_val,
                                  uint8_t **data_io, size_t *len_io) {
    if (!doc || !doc->encrypted || !stm_val || stm_val->type != BP_VAL_STREAM ||
        !data_io || !len_io)
        return false;
    if (doc->encrypt_stm_alg == BP_CRYPT_ALG_NONE) return true;
    const bp_val *dict = stm_val->u.stream.dict;
    if (bp_crypt_stream_exempt(doc, dict)) return true;
    int obj_num = stm_val->u.stream.obj_num;
    int gen_num = stm_val->u.stream.gen_num;
    if (obj_num <= 0) return true; /* inline/synthetic stream, never encrypted */
    /* Explicit /Crypt filters are outside the supported V2/AESV2 default-filter
     * path. Refuse rather than return ciphertext or double-decrypt. */
    if (bp_crypt_dict_has_crypt_filter(doc, arena, dict)) return false;

    bp_crypt_alg alg = doc->encrypt_stm_alg;
    uint8_t obj_key[BP_CRYPT_KEY_MAX];
    int obj_key_len = 0;
    if (!bp_crypt_object_key(doc, alg, obj_num, gen_num, obj_key, &obj_key_len))
        return false;
    bool ok = false;
    if (alg == BP_CRYPT_ALG_RC4) {
        ok = bp_crypt_rc4_apply(obj_key, obj_key_len, *data_io, *len_io);
    } else if (alg == BP_CRYPT_ALG_AES128 || alg == BP_CRYPT_ALG_AES256) {
        int want_len = (alg == BP_CRYPT_ALG_AES256) ? 32 : BP_CRYPT_KEY_LEN;
        if (obj_key_len != want_len) {
            OPENSSL_cleanse(obj_key, sizeof(obj_key));
            return false;
        }
        if (alg == BP_CRYPT_ALG_AES256 && *len_io == 0) {
            OPENSSL_cleanse(obj_key, sizeof(obj_key));
            return true;
        }
        EVP_CIPHER *cipher = (alg == BP_CRYPT_ALG_AES256) ? bp_crypt_evp.aes256_cbc : bp_crypt_evp.aes128_cbc;
        uint8_t *plain = NULL;
        size_t plain_len = 0;
        if (bp_crypt_aes_cbc_decrypt(cipher, obj_key, *data_io, *len_io, &plain, &plain_len)) {
            OPENSSL_cleanse(*data_io, *len_io);
            free(*data_io);
            *data_io = plain;
            *len_io = plain_len;
            ok = true;
        }
    }
    OPENSSL_cleanse(obj_key, sizeof(obj_key));
    return ok;
}

/* -------------------- Password authentication -------------------- */

static void bp_crypt_pad_password(const char *password, uint8_t out[32]) {
    size_t n = password ? strlen(password) : 0;
    if (n > 32) n = 32;
    memset(out, 0, 32);
    if (n > 0) memcpy(out, password, n);
    if (n < 32) memcpy(out + n, bp_crypt_padding, 32 - n);
}

/* Algorithm 3 (owner key): MD5 of the padded password, 50 extra MD5 rounds
 * for revision 3 or greater, then the first key_len bytes. Revision 2 uses
 * no extra rounds and a 5-byte key. */
static bool bp_crypt_hash_password(const uint8_t padded[32], int rev,
                                   uint8_t out[16], int key_len) {
    if (key_len <= 0 || key_len > BP_CRYPT_KEY_LEN) return false;
    uint8_t digest[16];
    if (!bp_crypt_md5(padded, 32, digest)) return false;
    if (rev >= 3) {
        for (int round = 0; round < 50; round++) {
            uint8_t next[16];
            if (!bp_crypt_md5(digest, sizeof(digest), next)) return false;
            memcpy(digest, next, sizeof(digest));
            OPENSSL_cleanse(next, sizeof(next));
        }
    }
    memcpy(out, digest, (size_t)key_len);
    OPENSSL_cleanse(digest, sizeof(digest));
    return true;
}

static bool bp_crypt_file_key(const uint8_t user_padded[32], const uint8_t stored_o[32],
                              uint32_t permissions, const uint8_t id0[BP_CRYPT_MAX_ID_LEN],
                              size_t id0_len, int rev, int key_len, bool encrypt_metadata,
                              uint8_t key[16]);

/* Algorithms 4/5/6: derive the file key for a padded user-password candidate
 * (Algorithm 2), compute /U from that file key and compare it with /U.
 * Revision 2 encrypts the 32-byte padding string with RC4 and compares all
 * 32 bytes; revision 3 or greater hashes padding + ID[0], encrypts the
 * 16-byte digest for 20 RC4 rounds and compares the first 16 bytes. */
static bool bp_crypt_check_user(const uint8_t user_padded[32],
                                const uint8_t stored_o[32], uint32_t permissions,
                                const uint8_t id0[BP_CRYPT_MAX_ID_LEN], size_t id0_len,
                                int rev, int key_len, bool encrypt_metadata,
                                const uint8_t stored_u[32], uint8_t file_key_out[16]) {
    uint8_t key[16], ucalc[32];
    memset(key, 0, sizeof(key));
    memset(ucalc, 0, sizeof(ucalc));
    bool ok = bp_crypt_file_key(user_padded, stored_o, permissions, id0, id0_len,
                                rev, key_len, encrypt_metadata, key);
    if (ok && rev <= 2) {
        memcpy(ucalc, bp_crypt_padding, sizeof(bp_crypt_padding));
        ok = bp_crypt_rc4_apply(key, key_len, ucalc, sizeof(ucalc));
        if (ok) ok = CRYPTO_memcmp(ucalc, stored_u, sizeof(ucalc)) == 0;
    } else if (ok) {
        const uint8_t *parts[2] = {bp_crypt_padding, id0};
        size_t lens[2] = {32, id0_len};
        ok = bp_crypt_md5_parts(parts, lens, 2, ucalc);
        if (ok) ok = bp_crypt_rc4_apply(key, key_len, ucalc, 16);
        for (int round = 1; ok && round <= 19; round++) {
            uint8_t round_key[16];
            for (int i = 0; i < key_len; i++) round_key[i] = key[i] ^ (uint8_t)round;
            ok = bp_crypt_rc4_apply(round_key, key_len, ucalc, 16);
            OPENSSL_cleanse(round_key, sizeof(round_key));
        }
        if (ok) ok = CRYPTO_memcmp(ucalc, stored_u, 16) == 0;
    }
    if (ok) memcpy(file_key_out, key, (size_t)key_len);
    OPENSSL_cleanse(key, sizeof(key));
    OPENSSL_cleanse(ucalc, sizeof(ucalc));
    return ok;
}

/* Algorithm 3 reversed and Algorithm 7: recover the padded user password from
 * /O using a candidate owner password, then authenticate and key it as user.
 * Revision 2 decrypts /O once with its 5-byte key; revision 3 or greater
 * decrypts for 20 RC4 rounds in reverse. */
static bool bp_crypt_recover_user(const uint8_t owner_padded[32], const uint8_t stored_o[32],
                                  uint32_t permissions, const uint8_t id0[BP_CRYPT_MAX_ID_LEN],
                                  size_t id0_len, int rev, int key_len,
                                  bool encrypt_metadata, const uint8_t stored_u[32],
                                  uint8_t user_padded[32], uint8_t file_key_out[16]) {
    uint8_t okey[16];
    if (!bp_crypt_hash_password(owner_padded, rev, okey, key_len)) return false;
    memcpy(user_padded, stored_o, 32);
    bool ok = true;
    if (rev <= 2) {
        ok = bp_crypt_rc4_apply(okey, key_len, user_padded, 32);
    } else {
        for (int round = 19; ok && round >= 0; round--) {
            uint8_t round_key[16];
            for (int i = 0; i < key_len; i++) round_key[i] = okey[i] ^ (uint8_t)round;
            ok = bp_crypt_rc4_apply(round_key, key_len, user_padded, 32);
            OPENSSL_cleanse(round_key, sizeof(round_key));
        }
    }
    OPENSSL_cleanse(okey, sizeof(okey));
    if (ok) ok = bp_crypt_check_user(user_padded, stored_o, permissions, id0, id0_len,
                                     rev, key_len, encrypt_metadata, stored_u, file_key_out);
    if (!ok) {
        OPENSSL_cleanse(user_padded, 32);
        return false;
    }
    return true;
}

/* Algorithm 2 (file key): padded user password + /O + /P + /ID[0]. The
 * EncryptMetadata=false marker is defined for revision 4 or greater only;
 * revision 2 always uses the 5-byte key and no 50-round stretch. */
static bool bp_crypt_file_key(const uint8_t user_padded[32], const uint8_t stored_o[32],
                              uint32_t permissions, const uint8_t id0[BP_CRYPT_MAX_ID_LEN],
                              size_t id0_len, int rev, int key_len, bool encrypt_metadata,
                              uint8_t key[16]) {
    if (key_len <= 0 || key_len > BP_CRYPT_KEY_LEN) return false;
    uint8_t pbytes[4];
    uint32_t p = permissions;
    pbytes[0] = (uint8_t)(p & 0xFFu);
    pbytes[1] = (uint8_t)((p >> 8) & 0xFFu);
    pbytes[2] = (uint8_t)((p >> 16) & 0xFFu);
    pbytes[3] = (uint8_t)((p >> 24) & 0xFFu);
    static const uint8_t no_metadata[4] = {0xFF, 0xFF, 0xFF, 0xFF};

    const uint8_t *parts[5] = {user_padded, stored_o, pbytes, id0, no_metadata};
    size_t lens[5] = {32, 32, 4, id0_len,
                      (rev >= 4 && !encrypt_metadata) ? 4u : 0u};
    uint8_t digest[16];
    if (!bp_crypt_md5_parts(parts, lens, 5, digest)) return false;
    if (rev >= 3) {
        for (int round = 0; round < 50; round++) {
            uint8_t next[16];
            if (!bp_crypt_md5(digest, (size_t)key_len, next)) return false;
            memcpy(digest, next, sizeof(digest));
            OPENSSL_cleanse(next, sizeof(next));
        }
    }
    memcpy(key, digest, (size_t)key_len);
    OPENSSL_cleanse(digest, sizeof(digest));
    return true;
}

static bool bp_crypt_filter_alg(bp_doc *doc, bp_arena *arena, const bp_val *cf,
                                const char *name, int64_t v, bp_crypt_alg *alg_out) {
    if (!name) return false;
    if (strcmp(name, "Identity") == 0) {
        *alg_out = BP_CRYPT_ALG_NONE;
        return true;
    }
    if (!cf || cf->type != BP_VAL_DICT) return false;
    bp_val *filter = bp_dict_get_resolved(doc, arena, cf, name);
    if (!filter || filter->type != BP_VAL_DICT) return false;
    bp_val *cfm = bp_dict_get_resolved(doc, arena, filter, "CFM");
    bp_crypt_alg alg;
    int expected_len = BP_CRYPT_KEY_LEN;
    if (v == 5) {
        if (bp_val_is_name(cfm, "AESV3")) {
            alg = BP_CRYPT_ALG_AES256;
            expected_len = 32;
        } else {
            return false;
        }
    } else {
        if (bp_val_is_name(cfm, "V2")) alg = BP_CRYPT_ALG_RC4;
        else if (bp_val_is_name(cfm, "AESV2")) alg = BP_CRYPT_ALG_AES128;
        else return false;
    }

    bp_val *auth = bp_dict_get_resolved(doc, arena, filter, "AuthEvent");
    if (auth && !bp_val_is_name(auth, "DocOpen")) return false;

    /* Crypt-filter /Length is in bytes (16 for R4, 32 for R5/R6); tolerate
     * bit counts (128 / 256) as well. */
    bp_val *len_val = bp_dict_get_resolved(doc, arena, filter, "Length");
    int64_t key_len = len_val ? bp_val_int(len_val, -1) : expected_len;
    if (key_len > 32) key_len /= 8;
    if (key_len != expected_len) return false;
    *alg_out = alg;
    return true;
}

static bool bp_crypt_md_parts(EVP_MD *md, const uint8_t *const *parts, const size_t *lens,
                              size_t nparts, uint8_t *out, unsigned int *out_len) {
    if (!md) return false;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_DigestInit_ex2(ctx, md, NULL) == 1;
    for (size_t i = 0; ok && i < nparts; i++) {
        if (lens[i] > 0) ok = EVP_DigestUpdate(ctx, parts[i], lens[i]) == 1;
    }
    unsigned int dlen = 0;
    if (ok) ok = EVP_DigestFinal_ex(ctx, out, &dlen) == 1;
    EVP_MD_CTX_free(ctx);
    if (ok && out_len) *out_len = dlen;
    return ok;
}

static bool bp_crypt_aes_nopad(EVP_CIPHER *cipher, int encrypt, const uint8_t *key,
                               const uint8_t *iv, const uint8_t *in, size_t len, uint8_t *out) {
    if (!cipher || (len % 16u) != 0) return false;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return false;
    bool ok = EVP_CipherInit_ex2(ctx, cipher, key, iv, encrypt, NULL) == 1;
    if (ok) ok = EVP_CIPHER_CTX_set_padding(ctx, 0) == 1;
    int out_len = 0;
    if (ok && len > 0) ok = EVP_CipherUpdate(ctx, out, &out_len, in, (int)len) == 1;
    int fin_len = 0;
    uint8_t fin[EVP_MAX_BLOCK_LENGTH];
    if (ok) ok = EVP_CipherFinal_ex(ctx, fin, &fin_len) == 1 && fin_len == 0 && (size_t)out_len == len;
    OPENSSL_cleanse(fin, sizeof(fin));
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

/* ISO 32000-2 Algorithm 2.B (Revision 6 password hash). */
static bool bp_crypt_r6_hash(const uint8_t *pw, size_t pw_len,
                             const uint8_t salt[8], const uint8_t *u48,
                             uint8_t out[32]) {
    uint8_t K[64];
    unsigned int k_len = 0;
    const uint8_t *init_parts[3] = {pw, salt, u48};
    size_t init_lens[3] = {pw_len, 8u, u48 ? 48u : 0u};
    if (!bp_crypt_md_parts(bp_crypt_evp.sha256, init_parts, init_lens, 3, K, &k_len) || k_len != 32u)
        return false;

    uint8_t k1[64u * 240u];
    uint8_t E[64u * 240u];
    bool ok = true;
    for (int round = 0; round < 512; round++) {
        size_t unit_len = pw_len + (size_t)k_len + (u48 ? 48u : 0u);
        if (unit_len > 240u) { ok = false; break; }
        uint8_t unit[240];
        size_t off = 0;
        if (pw_len > 0) { memcpy(unit + off, pw, pw_len); off += pw_len; }
        memcpy(unit + off, K, k_len); off += k_len;
        if (u48) { memcpy(unit + off, u48, 48u); off += 48u; }
        for (int rep = 0; rep < 64; rep++) {
            memcpy(k1 + (size_t)rep * unit_len, unit, unit_len);
        }
        OPENSSL_cleanse(unit, sizeof(unit));
        size_t total_len = unit_len * 64u;
        if (!bp_crypt_aes_nopad(bp_crypt_evp.aes128_cbc, 1, K, K + 16, k1, total_len, E)) {
            ok = false;
            break;
        }
        unsigned int mod3 = 0;
        for (int b = 0; b < 16; b++) mod3 += E[b];
        mod3 %= 3u;
        EVP_MD *md = (mod3 == 0u) ? bp_crypt_evp.sha256
                                  : ((mod3 == 1u) ? bp_crypt_evp.sha384 : bp_crypt_evp.sha512);
        const uint8_t *ep[1] = {E};
        size_t el[1] = {total_len};
        if (!bp_crypt_md_parts(md, ep, el, 1, K, &k_len)) {
            ok = false;
            break;
        }
        if (round >= 63 && E[total_len - 1] <= (uint8_t)(round - 31)) {
            break;
        }
    }
    if (ok) memcpy(out, K, 32u);
    OPENSSL_cleanse(K, sizeof(K));
    OPENSSL_cleanse(k1, sizeof(k1));
    OPENSSL_cleanse(E, sizeof(E));
    return ok;
}

static bool bp_crypt_v5_hash(int rev, const uint8_t *pw, size_t pw_len,
                             const uint8_t salt[8], const uint8_t *u48,
                             uint8_t out[32]) {
    if (rev == 6) return bp_crypt_r6_hash(pw, pw_len, salt, u48, out);
    const uint8_t *parts[3] = {pw, salt, u48};
    size_t lens[3] = {pw_len, 8u, u48 ? 48u : 0u};
    unsigned int dlen = 0;
    return bp_crypt_md_parts(bp_crypt_evp.sha256, parts, lens, 3, out, &dlen) && dlen == 32u;
}

bool bp_crypt_load_setup(bp_doc *doc, bp_arena *arena, const char *password,
                         char *err_buf, size_t err_cap) {
    uint8_t padded[32], candidate[32], recovered[32], file_key[16];
    memset(padded, 0, sizeof(padded));
    memset(candidate, 0, sizeof(candidate));
    memset(recovered, 0, sizeof(recovered));
    memset(file_key, 0, sizeof(file_key));

    if (!doc || doc->encrypt_obj_num == 0) return true;
    bp_crypt_lib_ensure();

    if (doc->encrypt_obj_num < 0) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }

    bp_val *enc = bp_load_obj(doc, arena, doc->encrypt_obj_num);
    if (!enc || enc->type != BP_VAL_DICT) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }
    if (!bp_val_is_name(bp_dict_get(enc, "Filter"), "Standard")) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
        return false;
    }

    bp_val *v_val = bp_dict_get(enc, "V");
    bp_val *r_val = bp_dict_get(enc, "R");
    int64_t v = bp_val_int(v_val, -1);
    int64_t r = bp_val_int(r_val, -1);
    bp_crypt_alg stm_alg = BP_CRYPT_ALG_NONE;
    bp_crypt_alg str_alg = BP_CRYPT_ALG_NONE;
    int key_len = 0;

    if (v == 1 && r == 2) {
        /* Legacy 40-bit RC4. Table 20 defines /Length only for V 2 or 3, so
         * a stray /Length on a V1 dictionary is ignored just as qpdf does:
         * the revision-2 key is always five bytes and there are no filters. */
        key_len = BP_CRYPT_RC4_40_KEY_LEN;
        stm_alg = BP_CRYPT_ALG_RC4;
        str_alg = BP_CRYPT_ALG_RC4;
    } else if (v == 2 && r == 3) {
        /* Revision 3 uses direct RC4 and its /Length is in bits. */
        if (bp_val_int(bp_dict_get(enc, "Length"), 40) != 128) {
            bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
            return false;
        }
        key_len = BP_CRYPT_KEY_LEN;
        stm_alg = BP_CRYPT_ALG_RC4;
        str_alg = BP_CRYPT_ALG_RC4;
    } else if ((v == 4 && r == 4) || (v == 5 && (r == 5 || r == 6))) {
        bp_val *cf = bp_dict_get_resolved(doc, arena, enc, "CF");
        if (cf && cf->type != BP_VAL_DICT) {
            bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
            return false;
        }
        bp_val *stmf = bp_dict_get_resolved(doc, arena, enc, "StmF");
        bp_val *strf = bp_dict_get_resolved(doc, arena, enc, "StrF");
        const char *stm_name = "Identity";
        const char *str_name = "Identity";
        if (stmf) {
            if (stmf->type != BP_VAL_NAME) {
                bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
                return false;
            }
            stm_name = stmf->u.str.s;
        }
        if (strf) {
            if (strf->type != BP_VAL_NAME) {
                bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
                return false;
            }
            str_name = strf->u.str.s;
        }
        if (!bp_crypt_filter_alg(doc, arena, cf, stm_name, v, &stm_alg) ||
            !bp_crypt_filter_alg(doc, arena, cf, str_name, v, &str_alg)) {
            bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
            return false;
        }
        /* ISO 32000-1 7.6.5: when both /StmF and /StrF are /Identity (e.g. only
         * /EFF embedded files are encrypted), document content is unencrypted. */
        if (stm_alg == BP_CRYPT_ALG_NONE && str_alg == BP_CRYPT_ALG_NONE) {
            if (doc->trailer_id0) {
                OPENSSL_cleanse(doc->trailer_id0, doc->trailer_id0_len);
                free(doc->trailer_id0);
                doc->trailer_id0 = NULL;
                doc->trailer_id0_len = 0;
            }
            doc->encrypted = false;
            return true;
        }
        key_len = (v == 5) ? 32 : BP_CRYPT_KEY_LEN;
    } else {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
        return false;
    }

    if (!bp_crypt_available(stm_alg) || !bp_crypt_available(str_alg) ||
        (v < 5 && !bp_crypt_evp.md5) ||
        (v == 5 && !bp_crypt_available(BP_CRYPT_ALG_AES256))) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_UNSUPPORTED);
        return false;
    }

    bp_val *o_val = bp_dict_get(enc, "O");
    bp_val *u_val = bp_dict_get(enc, "U");
    bp_val *p_val = bp_dict_get(enc, "P");
    if (!p_val || (p_val->type != BP_VAL_INT && p_val->type != BP_VAL_REAL)) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }
    int64_t p_wide = bp_val_int(p_val, 0);
    if (p_wide < INT32_MIN || p_wide > (int64_t)UINT32_MAX) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }
    uint32_t permissions = (uint32_t)p_wide;

    bool encrypt_metadata = true;
    if (v >= 4) {
        bp_val *em = bp_dict_get(enc, "EncryptMetadata");
        if (em) {
            if (em->type != BP_VAL_BOOL) {
                bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
                return false;
            }
            encrypt_metadata = em->u.b != 0;
        }
    }

    /* ISO 32000-2 V=5 (R=5 / R=6, AES-256) authentication and key unwrapping. */
    if (v == 5) {
        bp_val *oe_val = bp_dict_get(enc, "OE");
        bp_val *ue_val = bp_dict_get(enc, "UE");
        bp_val *perms_val = bp_dict_get(enc, "Perms");
        if (!o_val || o_val->type != BP_VAL_STR || o_val->u.str.len < 48 ||
            !u_val || u_val->type != BP_VAL_STR || u_val->u.str.len < 48 ||
            !oe_val || oe_val->type != BP_VAL_STR || oe_val->u.str.len != 32 ||
            !ue_val || ue_val->type != BP_VAL_STR || ue_val->u.str.len != 32 ||
            (r == 6 && (!perms_val || perms_val->type != BP_VAL_STR || perms_val->u.str.len != 16)) ||
            (perms_val && (perms_val->type != BP_VAL_STR || perms_val->u.str.len != 16))) {
            bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
            return false;
        }
        const uint8_t *stored_o = (const uint8_t *)o_val->u.str.s;
        const uint8_t *stored_u = (const uint8_t *)u_val->u.str.s;
        const uint8_t *stored_oe = (const uint8_t *)oe_val->u.str.s;
        const uint8_t *stored_ue = (const uint8_t *)ue_val->u.str.s;
        const char *pw = password ? password : "";
        size_t pw_len = strlen(pw);
        if (pw_len > 127u) pw_len = 127u;

        uint8_t check[32], wrap_key[32], file_key32[32], zero_iv[16];
        memset(check, 0, sizeof(check));
        memset(wrap_key, 0, sizeof(wrap_key));
        memset(file_key32, 0, sizeof(file_key32));
        memset(zero_iv, 0, sizeof(zero_iv));

        bool authenticated = false;
        bool owner_authenticated = false;
        if (bp_crypt_v5_hash((int)r, (const uint8_t *)pw, pw_len, stored_u + 32, NULL, check) &&
            CRYPTO_memcmp(check, stored_u, 32) == 0) {
            if (bp_crypt_v5_hash((int)r, (const uint8_t *)pw, pw_len, stored_u + 40, NULL, wrap_key) &&
                bp_crypt_aes_nopad(bp_crypt_evp.aes256_cbc, 0, wrap_key, zero_iv, stored_ue, 32, file_key32)) {
                authenticated = true;
            }
        } else if (bp_crypt_v5_hash((int)r, (const uint8_t *)pw, pw_len, stored_o + 32, stored_u, check) &&
                   CRYPTO_memcmp(check, stored_o, 32) == 0) {
            if (bp_crypt_v5_hash((int)r, (const uint8_t *)pw, pw_len, stored_o + 40, stored_u, wrap_key) &&
                bp_crypt_aes_nopad(bp_crypt_evp.aes256_cbc, 0, wrap_key, zero_iv, stored_oe, 32, file_key32)) {
                authenticated = true;
                owner_authenticated = true;
            }
        }

        bool ok = false;
        if (!authenticated) {
            bp_crypt_set_err(err_buf, err_cap, "%s",
                             (password && password[0]) ? BP_CRYPT_ERR_WRONG
                                                       : BP_CRYPT_ERR_MISSING);
        } else {
            bool perms_ok = true;
            if (perms_val) {
                uint8_t pdec[16];
                if (!bp_crypt_aes_nopad(bp_crypt_evp.aes256_ecb, 0, file_key32, NULL,
                                        (const uint8_t *)perms_val->u.str.s, 16, pdec)) {
                    perms_ok = false;
                } else {
                    uint32_t dec_p = (uint32_t)pdec[0] | ((uint32_t)pdec[1] << 8) |
                                     ((uint32_t)pdec[2] << 16) | ((uint32_t)pdec[3] << 24);
                    uint8_t want_meta = encrypt_metadata ? (uint8_t)'T' : (uint8_t)'F';
                    if (pdec[9] != (uint8_t)'a' || pdec[10] != (uint8_t)'d' || pdec[11] != (uint8_t)'b' ||
                        dec_p != permissions || pdec[8] != want_meta) {
                        perms_ok = false;
                    }
                }
                OPENSSL_cleanse(pdec, sizeof(pdec));
            }
            if (!perms_ok) {
                bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
            } else {
                memcpy(doc->encrypt_key, file_key32, 32);
                doc->encrypt_key_len = 32;
                doc->encrypt_stm_alg = stm_alg;
                doc->encrypt_str_alg = str_alg;
                doc->encrypt_metadata = encrypt_metadata;
                doc->encrypt_permissions = permissions;
                doc->encrypt_owner = owner_authenticated;
                doc->encrypted = true;
                ok = true;
            }
        }

        OPENSSL_cleanse(check, sizeof(check));
        OPENSSL_cleanse(wrap_key, sizeof(wrap_key));
        OPENSSL_cleanse(file_key32, sizeof(file_key32));
        if (doc->trailer_id0) {
            OPENSSL_cleanse(doc->trailer_id0, doc->trailer_id0_len);
            free(doc->trailer_id0);
            doc->trailer_id0 = NULL;
            doc->trailer_id0_len = 0;
        }
        return ok;
    }

    if (!o_val || o_val->type != BP_VAL_STR || o_val->u.str.len != 32 ||
        !u_val || u_val->type != BP_VAL_STR || u_val->u.str.len != 32) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }

    if (!doc->trailer_id0 || doc->trailer_id0_len == 0 ||
        doc->trailer_id0_len > BP_CRYPT_MAX_ID_LEN) {
        bp_crypt_set_err(err_buf, err_cap, "%s", BP_CRYPT_ERR_MALFORMED);
        return false;
    }

    const uint8_t *stored_o = (const uint8_t *)o_val->u.str.s;
    const uint8_t *stored_u = (const uint8_t *)u_val->u.str.s;
    const char *pw = password ? password : "";
    bp_crypt_pad_password(pw, padded);

    bool authenticated = bp_crypt_check_user(padded, stored_o, permissions,
                                             doc->trailer_id0, doc->trailer_id0_len,
                                             (int)r, key_len, encrypt_metadata,
                                             stored_u, file_key);
    bool owner_authenticated = false;
    if (authenticated) {
        memcpy(candidate, padded, 32);
    } else {
        memset(file_key, 0, sizeof(file_key));
        authenticated = bp_crypt_recover_user(padded, stored_o, permissions,
                                              doc->trailer_id0, doc->trailer_id0_len,
                                              (int)r, key_len, encrypt_metadata,
                                              stored_u, recovered, file_key);
        if (authenticated) {
            owner_authenticated = true;
            memcpy(candidate, recovered, 32);
        }
    }

    bool ok = false;
    if (!authenticated) {
        bp_crypt_set_err(err_buf, err_cap, "%s",
                         (password && password[0]) ? BP_CRYPT_ERR_WRONG
                                                   : BP_CRYPT_ERR_MISSING);
    } else {
        memcpy(doc->encrypt_key, file_key, (size_t)key_len);
        doc->encrypt_key_len = key_len;
        doc->encrypt_stm_alg = stm_alg;
        doc->encrypt_str_alg = str_alg;
        doc->encrypt_metadata = encrypt_metadata;
        doc->encrypt_permissions = (uint32_t)permissions;
        doc->encrypt_owner = owner_authenticated;
        doc->encrypted = true;
        ok = true;
    }

    OPENSSL_cleanse(padded, sizeof(padded));
    OPENSSL_cleanse(candidate, sizeof(candidate));
    OPENSSL_cleanse(recovered, sizeof(recovered));
    OPENSSL_cleanse(file_key, sizeof(file_key));
    /* /ID[0] is only needed for authentication and file-key derivation. */
    if (doc->trailer_id0) {
        OPENSSL_cleanse(doc->trailer_id0, doc->trailer_id0_len);
        free(doc->trailer_id0);
        doc->trailer_id0 = NULL;
        doc->trailer_id0_len = 0;
    }
    return ok;
}

void bp_crypt_clear(bp_doc *doc) {
    if (!doc) return;
    OPENSSL_cleanse(doc->encrypt_key, sizeof(doc->encrypt_key));
    doc->encrypt_key_len = 0;
    doc->encrypt_stm_alg = BP_CRYPT_ALG_NONE;
    doc->encrypt_str_alg = BP_CRYPT_ALG_NONE;
    doc->encrypt_metadata = true;
    doc->encrypt_permissions = 0;
    doc->encrypt_owner = false;
    doc->encrypted = false;
    doc->encrypt_obj_num = 0;
    if (doc->trailer_id0) {
        OPENSSL_cleanse(doc->trailer_id0, doc->trailer_id0_len);
        free(doc->trailer_id0);
        doc->trailer_id0 = NULL;
        doc->trailer_id0_len = 0;
    }
}

#else

bool bp_crypt_load_setup(bp_doc *doc, bp_arena *arena, const char *password,
                         char *err_buf, size_t err_cap) {
    (void)doc;
    (void)arena;
    (void)password;
    if (err_buf && err_cap > 0)
        snprintf(err_buf, err_cap, "Encrypted PDFs require OpenSSL 3.0 support");
    return false;
}

void bp_crypt_clear(bp_doc *doc) {
    if (!doc) return;
    memset(doc->encrypt_key, 0, sizeof(doc->encrypt_key));
    doc->encrypt_key_len = 0;
    doc->encrypt_stm_alg = BP_CRYPT_ALG_NONE;
    doc->encrypt_str_alg = BP_CRYPT_ALG_NONE;
    doc->encrypt_metadata = true;
    doc->encrypt_permissions = 0;
    doc->encrypt_owner = false;
    doc->encrypted = false;
    doc->encrypt_obj_num = 0;
    if (doc->trailer_id0) {
        free(doc->trailer_id0);
        doc->trailer_id0 = NULL;
        doc->trailer_id0_len = 0;
    }
}

bool bp_crypt_decrypt_strings(bp_doc *doc, bp_arena *arena, bp_val *val,
                              int obj_num, int gen_num) {
    (void)doc;
    (void)arena;
    (void)val;
    (void)obj_num;
    (void)gen_num;
    return false;
}

bool bp_crypt_decrypt_stream_data(bp_doc *doc, bp_arena *arena, const bp_val *stm_val,
                                  uint8_t **data_io, size_t *len_io) {
    (void)doc;
    (void)arena;
    (void)stm_val;
    (void)data_io;
    (void)len_io;
    return false;
}

bool bp_crypt_stream_exempt(const bp_doc *doc, const bp_val *dict) {
    (void)doc;
    (void)dict;
    return false;
}

#endif
