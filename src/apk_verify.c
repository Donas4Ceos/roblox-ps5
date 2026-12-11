// apk_verify.c — checks an APK's v2 / v3 signature (APK Signature Scheme v2 / v3) the way Android
// does at install: the signer's signature over its signed data, with its public key; the digest
// of the APK's contents in that signed data against the contents' own (1 MB chunks, SHA-256 /
// SHA-512); and the signer's certificate holding that same public key. Only then is the
// certificate's SHA-256 handed back, for the caller to compare with the one it trusts.
//
// (apk_sign.c only reads the certificate: a modified APK with the original signing block copied
// in passes that one. Not this.)
#include "apk_verify.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"

#define CHUNK (1u << 20)
#define ID_V2 0x7109871au
#define ID_V3 0xf05368c0u
#define ID_V31 0x1b93ad61u // v3.1: a rotated key, for newer Android (same layout as v3)

static uint32_t u32(const uint8_t *p) { return p[0] | p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static void fail(char *why, size_t n, const char *text) {
    if (why && n) snprintf(why, n, "%s", text);
}

// a length-prefixed (u32) piece of [*p, end): its bytes and length; 0 when it doesn't fit
typedef struct { const uint8_t *p; uint32_t n; } piece;
static int take(const uint8_t **p, const uint8_t *end, piece *out) {
    if (end - *p < 4) return 0;
    uint32_t n = u32(*p);
    if ((uint64_t)(end - *p - 4) < n) return 0;
    out->p = *p + 4;
    out->n = n;
    *p += 4 + n;
    return 1;
}

// the signature algorithms Android's own APKs use (verity ones left out: never alone)
typedef struct { uint32_t id; mbedtls_md_type_t md; int pss, ecdsa, rank; } algo;
static const algo algos[] = {
    { 0x0101, MBEDTLS_MD_SHA256, 1, 0, 2 }, { 0x0102, MBEDTLS_MD_SHA512, 1, 0, 4 },
    { 0x0103, MBEDTLS_MD_SHA256, 0, 0, 1 }, { 0x0104, MBEDTLS_MD_SHA512, 0, 0, 3 },
    { 0x0201, MBEDTLS_MD_SHA256, 0, 1, 1 }, { 0x0202, MBEDTLS_MD_SHA512, 0, 1, 3 },
};
static const algo *algo_of(uint32_t id) {
    for (size_t i = 0; i < sizeof(algos) / sizeof(algos[0]); i++)
        if (algos[i].id == id) return &algos[i];
    return NULL;
}

// The contents' digest: sections 1 (the entries, up to the signing block), 3 (the central
// directory) and 4 (its end record, the central directory's offset in it as the signing
// block's), each in 1 MB chunks: H(0xa5 | len | chunk), then H(0x5a | count | the chunks' digests)
typedef struct { long from, len; const uint8_t *mem; } section;
static int contents_digest(FILE *f, const section *s, int ns, mbedtls_md_type_t md, uint8_t *out) {
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md);
    if (!info) return -1;
    const size_t dl = mbedtls_md_get_size(info);
    uint64_t count = 0;
    for (int i = 0; i < ns; i++) count += ((uint64_t)s[i].len + CHUNK - 1) / CHUNK;
    if (count > (1u << 21)) return -1;
    uint8_t *digests = malloc(5 + count * dl), *buf = malloc(CHUNK);
    if (!digests || !buf) {
        free(digests);
        free(buf);
        return -1;
    }
    digests[0] = 0x5a;
    for (int k = 0; k < 4; k++) digests[1 + k] = (uint8_t)(count >> (8 * k));
    size_t at = 5;
    int rc = 0;
    mbedtls_md_context_t c;
    mbedtls_md_init(&c);
    if (mbedtls_md_setup(&c, info, 0) != 0) rc = -1;
    for (int i = 0; i < ns && rc == 0; i++)
        for (long off = 0; off < s[i].len && rc == 0; off += CHUNK) {
            const uint32_t n = (uint32_t)(s[i].len - off < (long)CHUNK ? s[i].len - off : CHUNK);
            const uint8_t *data = buf;
            if (s[i].mem) data = s[i].mem + off;
            else if (fseek(f, s[i].from + off, SEEK_SET) != 0 || fread(buf, 1, n, f) != n) {
                rc = -1;
                break;
            }
            uint8_t head[5] = { 0xa5, (uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24) };
            if (mbedtls_md_starts(&c) || mbedtls_md_update(&c, head, 5) || mbedtls_md_update(&c, data, n) ||
                mbedtls_md_finish(&c, digests + at))
                rc = -1;
            at += dl;
        }
    if (rc == 0 && mbedtls_md(info, digests, at, out) != 0) rc = -1;
    mbedtls_md_free(&c);
    free(digests);
    free(buf);
    return rc;
}

int apk_verify(const char *apk, uint8_t cert_sha256[32], char *why, size_t why_n) {
    fail(why, why_n, "");
    FILE *f = fopen(apk, "rb");
    if (!f) {
        fail(why, why_n, "can't open the file");
        return -1;
    }
    int rc = -1;
    uint8_t *block = NULL;
    mbedtls_pk_context pk;
    mbedtls_x509_crt crt;
    mbedtls_pk_init(&pk);
    mbedtls_x509_crt_init(&crt);

    // the end of central directory record, the central directory, the signing block before it
    static uint8_t tail[65536 + 22];
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    const long tn = size < (long)sizeof(tail) ? size : (long)sizeof(tail);
    long eocd = -1;
    if (tn < 22 || fseek(f, size - tn, SEEK_SET) || fread(tail, 1, (size_t)tn, f) != (size_t)tn) goto out;
    for (long i = tn - 22; i >= 0; i--)
        if (u32(tail + i) == 0x06054b50 && i + 22 + (tail[i + 20] | tail[i + 21] << 8) == tn) {
            eocd = i;
            break;
        }
    if (eocd < 0) {
        fail(why, why_n, "not a zip");
        goto out;
    }
    const long eocd_at = size - tn + eocd, eocd_len = tn - eocd;
    const long cd = (long)u32(tail + eocd + 16), cd_len = (long)u32(tail + eocd + 12);
    uint8_t foot[24];
    if (cd < 32 || cd + cd_len != eocd_at || fseek(f, cd - 24, SEEK_SET) || fread(foot, 1, 24, f) != 24 ||
        memcmp(foot + 8, "APK Sig Block 42", 16)) {
        fail(why, why_n, "no v2/v3 signature");
        goto out;
    }
    const uint64_t bn = u64(foot); // the pairs and the footer (its first size field not counted)
    if (bn < 24 || bn + 8 > (uint64_t)cd || bn > (16u << 20)) goto out;
    const long block_at = cd - (long)bn - 8; // section 1 ends here
    block = malloc(bn + 8);
    if (!block || fseek(f, block_at, SEEK_SET) || fread(block, 1, bn + 8, f) != bn + 8 || u64(block) != bn) {
        fail(why, why_n, "damaged signing block");
        goto out;
    }
    // v3 first (the signer older Android sees too), else v3.1, else v2
    static const uint32_t ids[3] = { ID_V3, ID_V31, ID_V2 };
    piece scheme = { NULL, 0 };
    int v3 = 0;
    for (int want = 0; want < 3 && !scheme.p; want++)
        for (uint64_t p = 8; p + 12 <= bn + 8 - 24;) {
            const uint64_t len = u64(block + p);
            if (len < 4 || p + 8 + len > bn + 8 - 24) break;
            if (u32(block + p + 8) == ids[want]) {
                scheme.p = block + p + 12;
                scheme.n = (uint32_t)(len - 4);
                v3 = ids[want] != ID_V2;
                break;
            }
            p += 8 + len;
        }
    if (!scheme.p) {
        fail(why, why_n, "no v2/v3 signer");
        goto out;
    }
    // the signers: one (Android's own APKs; a second one isn't looked at)
    const uint8_t *q = scheme.p, *qe = scheme.p + scheme.n;
    piece signers, signer, sdata, sigs, pubkey;
    if (!take(&q, qe, &signers)) goto bad;
    q = signers.p;
    if (!take(&q, signers.p + signers.n, &signer)) goto bad;
    q = signer.p;
    const uint8_t *se = signer.p + signer.n;
    if (!take(&q, se, &sdata)) goto bad;
    if (v3) q += 8; // minSdk, maxSdk
    if (q > se || !take(&q, se, &sigs) || !take(&q, se, &pubkey)) goto bad;

    // the strongest signature we know, checked with the signer's key over its signed data
    const algo *best = NULL;
    piece best_sig = { NULL, 0 };
    for (const uint8_t *s = sigs.p; s < sigs.p + sigs.n;) {
        piece one, sig;
        if (!take(&s, sigs.p + sigs.n, &one) || one.n < 4) goto bad;
        const uint8_t *o = one.p + 4;
        if (!take(&o, one.p + one.n, &sig)) goto bad;
        const algo *a = algo_of(u32(one.p));
        if (a && (!best || a->rank > best->rank)) best = a, best_sig = sig;
    }
    if (!best) {
        fail(why, why_n, "no signature algorithm we know");
        goto out;
    }
    if (mbedtls_pk_parse_public_key(&pk, pubkey.p, pubkey.n) != 0) {
        fail(why, why_n, "the signer's public key can't be read");
        goto out;
    }
    uint8_t h[64];
    const mbedtls_md_info_t *mi = mbedtls_md_info_from_type(best->md);
    const size_t hl = mbedtls_md_get_size(mi);
    if (mbedtls_md(mi, sdata.p, sdata.n, h) != 0) goto out;
    int vr;
    if (best->pss) {
        if (!mbedtls_pk_can_do(&pk, MBEDTLS_PK_RSA)) goto badsig;
        mbedtls_pk_rsassa_pss_options o = { best->md, (int)hl };
        vr = mbedtls_pk_verify_ext(MBEDTLS_PK_RSASSA_PSS, &o, &pk, best->md, h, hl, best_sig.p, best_sig.n);
    } else {
        if (best->ecdsa ? !mbedtls_pk_can_do(&pk, MBEDTLS_PK_ECDSA) : !mbedtls_pk_can_do(&pk, MBEDTLS_PK_RSA))
            goto badsig;
        if (!best->ecdsa) mbedtls_rsa_set_padding(mbedtls_pk_rsa(pk), MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
        vr = mbedtls_pk_verify(&pk, best->md, h, hl, best_sig.p, best_sig.n);
    }
    if (vr != 0) goto badsig;

    // the signed data: the contents' digest for that algorithm, and the certificates
    q = sdata.p;
    const uint8_t *de = sdata.p + sdata.n;
    piece digests, certs, want = { NULL, 0 };
    if (!take(&q, de, &digests) || !take(&q, de, &certs)) goto bad;
    for (const uint8_t *d = digests.p; d < digests.p + digests.n;) {
        piece one, dg;
        if (!take(&d, digests.p + digests.n, &one) || one.n < 4) goto bad;
        const uint8_t *o = one.p + 4;
        if (!take(&o, one.p + one.n, &dg)) goto bad;
        if (u32(one.p) == best->id) want = dg;
    }
    if (!want.p || want.n != hl) {
        fail(why, why_n, "the signed data has no digest for its signature");
        goto out;
    }
    uint8_t eocd4[65558];
    memcpy(eocd4, tail + eocd, (size_t)eocd_len);
    for (int k = 0; k < 4; k++) eocd4[16 + k] = (uint8_t)((uint32_t)block_at >> (8 * k));
    const section secs[3] = { { 0, block_at, NULL }, { cd, cd_len, NULL }, { 0, eocd_len, eocd4 } };
    uint8_t got[64];
    if (contents_digest(f, secs, 3, best->md, got) != 0) {
        fail(why, why_n, "the contents can't be read");
        goto out;
    }
    if (memcmp(got, want.p, hl) != 0) {
        fail(why, why_n, "the contents were changed after signing");
        goto out;
    }

    // the first certificate: the signer's key in it, its SHA-256 for the caller
    q = certs.p;
    piece cert;
    if (!take(&q, certs.p + certs.n, &cert)) goto bad;
    if (mbedtls_x509_crt_parse_der(&crt, cert.p, cert.n) != 0) {
        fail(why, why_n, "the certificate can't be read");
        goto out;
    }
    static uint8_t key_der[4096];
    const int kn = mbedtls_pk_write_pubkey_der(&crt.pk, key_der, sizeof(key_der));
    if (kn <= 0 || (uint32_t)kn != pubkey.n || memcmp(key_der + sizeof(key_der) - kn, pubkey.p, pubkey.n) != 0) {
        fail(why, why_n, "the certificate isn't the signer's");
        goto out;
    }
    if (mbedtls_sha256(cert.p, cert.n, cert_sha256, 0) != 0) goto out;
    rc = 0;
    goto out;
bad:
    fail(why, why_n, "damaged signature");
    goto out;
badsig:
    fail(why, why_n, "the signature doesn't match");
out:
    mbedtls_x509_crt_free(&crt);
    mbedtls_pk_free(&pk);
    free(block);
    fclose(f);
    return rc;
}

void apk_cert_hex(const uint8_t sha256[32], char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", sha256[i]);
}
