/* bcrypt.dll: Windows CNG hashing (SHA-1/SHA-2 family and HMAC) for programs.
 *
 * Mbed TLS's PSA hash implementation does the actual compression; this file
 * implements the CNG provider/hash handle, properties, HMAC framing and the
 * NTSTATUS error contract. Algorithms that are not really provided fail with
 * STATUS_NOT_SUPPORTED rather than returning a made-up digest. */
#include "w32.h"

#define NT_OK                 ((LONG)0)
#define NT_NOT_SUPPORTED      ((LONG)(int32_t)0xC00000BBu)
#define NT_INVALID_PARAMETER  ((LONG)(int32_t)0xC000000Du)
#define NT_INVALID_HANDLE     ((LONG)(int32_t)0xC0000008u)
#define NT_BUFFER_TOO_SMALL   ((LONG)(int32_t)0xC0000023u)
#define NT_NO_MEMORY          ((LONG)(int32_t)0xC0000017u)

/* streaming hash API from src/tls/tls.c (Mbed TLS PSA, contexts below 4 GiB) */
void *wrld_hash_new(int alg);
int wrld_hash_update(void *ctx, const void *data, size_t n);
int wrld_hash_finish(void *ctx, void *out, size_t cap, size_t *got);
void wrld_hash_free(void *ctx);

/* algorithm ids; an algorithm handle is a small non-pointer value so a 32-bit
 * program can carry it without pointer truncation */
enum { A_SHA1 = 1, A_SHA224, A_SHA256, A_SHA384, A_SHA512 };
#define ALG_HANDLE_TAG 0x42430000u
#define ALG_HMAC_BIT   0x100u
#define BH_MAGIC       0x42435248u

typedef struct bhash {
    uint32_t magic;
    int alg, hmac, state;              /* state: 0 new, 1 active, 2 finished */
    void *ctx;                         /* inner hash (or the only hash) */
    uint8_t key[128];
    uint32_t keylen, blocklen, digestlen;
} bhash_t;

static void alg_get(int alg, uint32_t *hlen, uint32_t *blen, const char **name) {
    switch (alg) {
    case A_SHA1:   *hlen = 20; *blen = 64;  *name = "SHA1"; break;
    case A_SHA224: *hlen = 28; *blen = 64;  *name = "SHA224"; break;
    case A_SHA256: *hlen = 32; *blen = 64;  *name = "SHA256"; break;
    case A_SHA384: *hlen = 48; *blen = 128; *name = "SHA384"; break;
    case A_SHA512: *hlen = 64; *blen = 128; *name = "SHA512"; break;
    default: *hlen = 0; *blen = 0; *name = ""; break;
    }
}
static int weq(const WCHAR *w, const char *s) {
    if (!w || !s) return 0;
    for (; *s; s++, w++) {
        WCHAR c = *w; char d = *s;
        if (c >= 'a' && c <= 'z') c -= 32;
        if (d >= 'a' && d <= 'z') d -= 32;
        if (c != (WCHAR)(uint8_t)d) return 0;
    }
    return *w == 0;
}
static int alg_lookup(const WCHAR *id) {
    if (weq(id, "SHA1") || weq(id, "SHA-1")) return A_SHA1;
    if (weq(id, "SHA224") || weq(id, "SHA-224")) return A_SHA224;
    if (weq(id, "SHA256") || weq(id, "SHA-256")) return A_SHA256;
    if (weq(id, "SHA384") || weq(id, "SHA-384")) return A_SHA384;
    if (weq(id, "SHA512") || weq(id, "SHA-512")) return A_SHA512;
    return 0;
}
static int alg_decode(HANDLE h, int *alg, int *hmac) {
    uintptr_t v = (uintptr_t)h;
    if ((v & ~(uintptr_t)0x1FFu) != ALG_HANDLE_TAG) return 0;
    int a = (int)(v & 0xFFu);
    if (a < A_SHA1 || a > A_SHA512) return 0;
    *alg = a; *hmac = (v & ALG_HMAC_BIT) != 0;
    return 1;
}
static bhash_t *hash_get(HANDLE h) {
    bhash_t *b = (bhash_t *)(uintptr_t)h;
    return b && b->magic == BH_MAGIC ? b : NULL;
}
static void key_block(bhash_t *b, uint8_t *out, uint8_t pad) {
    for (uint32_t i = 0; i < b->blocklen; i++) out[i] = (i < b->keylen ? b->key[i] : 0) ^ pad;
}

static LONG WINAPI BCryptOpenAlgorithmProvider(HANDLE *ph, const WCHAR *id, const WCHAR *impl, DWORD flags) {
    (void)impl;
    if (!ph) return NT_INVALID_PARAMETER;
    *ph = 0;
    if (flags & ~0x8u) return NT_NOT_SUPPORTED;               /* only the HMAC flag is meaningful here */
    int a = alg_lookup(id);
    if (!a) return NT_NOT_SUPPORTED;
    uintptr_t h = ALG_HANDLE_TAG | (uintptr_t)a | ((flags & 0x8u) ? ALG_HMAC_BIT : 0);
    *ph = (HANDLE)h;
    return NT_OK;
}
static LONG WINAPI BCryptCloseAlgorithmProvider(HANDLE h, DWORD flags) {
    (void)flags;
    return h ? NT_OK : NT_INVALID_PARAMETER;
}

static LONG WINAPI BCryptGetProperty(HANDLE h, const WCHAR *prop, BYTE *out, DWORD cap, DWORD *result, DWORD flags) {
    (void)flags;
    if (!result) return NT_INVALID_PARAMETER;
    int alg = 0, hmac = 0; bhash_t *bh = hash_get(h);
    if (bh) { alg = bh->alg; hmac = bh->hmac; }
    else if (!alg_decode(h, &alg, &hmac)) return NT_INVALID_HANDLE;
    uint32_t hlen, blen; const char *name;
    alg_get(alg, &hlen, &blen, &name);
    if (weq(prop, "ObjectLength") || weq(prop, "HashLength") || weq(prop, "BlockLength") || weq(prop, "HashBlockLength")) {
        DWORD v = weq(prop, "ObjectLength") ? (DWORD)sizeof(bhash_t) : weq(prop, "HashLength") ? (DWORD)hlen : (DWORD)blen;
        *result = 4;
        if (!out || cap < 4) return NT_BUFFER_TOO_SMALL;
        memcpy(out, &v, 4);
        return NT_OK;
    }
    if (weq(prop, "AlgorithmName")) {
        uint32_t n = (uint32_t)strlen(name), bytes = (n + 1) * 2;
        *result = bytes;
        if (!out || cap < bytes) return NT_BUFFER_TOO_SMALL;
        for (uint32_t i = 0; i <= n; i++) { WCHAR c = (WCHAR)(uint8_t)name[i]; memcpy(out + i * 2, &c, 2); }
        return NT_OK;
    }
    return NT_NOT_SUPPORTED;
}
static LONG WINAPI BCryptSetProperty(HANDLE h, const WCHAR *prop, const BYTE *in, DWORD n, DWORD flags) {
    (void)h; (void)prop; (void)in; (void)n; (void)flags;
    return NT_NOT_SUPPORTED;
}

static LONG WINAPI BCryptCreateHash(HANDLE halg, HANDLE *ph, BYTE *obj, DWORD objlen, BYTE *secret, DWORD secretlen, DWORD flags) {
    (void)obj; (void)objlen;
    if (!ph) return NT_INVALID_PARAMETER;
    *ph = 0;
    int alg = 0, hmac = 0;
    if (!alg_decode(halg, &alg, &hmac)) return NT_INVALID_HANDLE;
    if (flags) return NT_NOT_SUPPORTED;
    if (secretlen && !secret) return NT_INVALID_PARAMETER;
    if (secretlen && !hmac) return NT_INVALID_PARAMETER;
    bhash_t *b = kzalloc_low(sizeof *b);
    if (!b) return NT_NO_MEMORY;
    b->magic = BH_MAGIC; b->alg = alg; b->hmac = hmac; b->state = 0;
    const char *aname = NULL;
    alg_get(alg, &b->digestlen, &b->blocklen, &aname);
    (void)aname;
    if (hmac) {
        uint8_t digest[64];
        if (secretlen > b->blocklen) {
            void *th = wrld_hash_new(alg);
            if (!th) { kfree(b); return NT_NO_MEMORY; }
            size_t got = 0;
            int bad = wrld_hash_update(th, secret, secretlen) || wrld_hash_finish(th, digest, sizeof digest, &got) || got != b->digestlen;
            wrld_hash_free(th);
            if (bad) { kfree(b); return NT_INVALID_PARAMETER; }
            memcpy(b->key, digest, b->digestlen);
            b->keylen = b->digestlen;
        } else if (secretlen) {
            memcpy(b->key, secret, secretlen);
            b->keylen = secretlen;
        }
    }
    b->ctx = wrld_hash_new(alg);
    if (!b->ctx) { b->magic = 0; kfree(b); return NT_NO_MEMORY; }
    if (hmac) {
        uint8_t ip[128];
        key_block(b, ip, 0x36);
        if (wrld_hash_update(b->ctx, ip, b->blocklen)) {
            wrld_hash_free(b->ctx); b->magic = 0; kfree(b); return NT_INVALID_PARAMETER;
        }
    }
    b->state = 1;
    *ph = (HANDLE)b;
    return NT_OK;
}
static LONG WINAPI BCryptDuplicateHash(HANDLE hh, HANDLE *ph, BYTE *obj, DWORD objlen, DWORD flags) {
    (void)obj; (void)objlen; (void)flags;
    if (ph) *ph = 0;
    if (!ph) return NT_INVALID_PARAMETER;
    return hash_get(hh) ? NT_NOT_SUPPORTED : NT_INVALID_HANDLE;
}
static LONG WINAPI BCryptHashData(HANDLE hh, BYTE *in, DWORD n, DWORD flags) {
    bhash_t *b = hash_get(hh);
    if (!b) return NT_INVALID_HANDLE;
    if (flags) return NT_INVALID_PARAMETER;
    if (b->state != 1) return NT_INVALID_PARAMETER;
    if (n && !in) return NT_INVALID_PARAMETER;
    if (wrld_hash_update(b->ctx, in, n)) return NT_INVALID_PARAMETER;
    return NT_OK;
}
static LONG WINAPI BCryptFinishHash(HANDLE hh, BYTE *out, DWORD cap, DWORD flags) {
    bhash_t *b = hash_get(hh);
    if (!b) return NT_INVALID_HANDLE;
    if (flags) return NT_INVALID_PARAMETER;
    if (b->state != 1) return NT_INVALID_PARAMETER;
    if (!out || cap < b->digestlen) return NT_BUFFER_TOO_SMALL;
    if (!b->hmac) {
        size_t got = 0;
        if (wrld_hash_finish(b->ctx, out, b->digestlen, &got) || got != b->digestlen) return NT_INVALID_PARAMETER;
    } else {
        uint8_t inner[64], op[128];
        size_t got = 0;
        if (wrld_hash_finish(b->ctx, inner, sizeof inner, &got) || got != b->digestlen) return NT_INVALID_PARAMETER;
        void *outer = wrld_hash_new(b->alg);
        if (!outer) return NT_NO_MEMORY;
        key_block(b, op, 0x5c);
        int bad = wrld_hash_update(outer, op, b->blocklen) || wrld_hash_update(outer, inner, b->digestlen) ||
                  wrld_hash_finish(outer, out, cap, &got) || got != b->digestlen;
        wrld_hash_free(outer);
        if (bad) return NT_INVALID_PARAMETER;
    }
    b->state = 2;
    return NT_OK;
}
static LONG WINAPI BCryptDestroyHash(HANDLE hh) {
    bhash_t *b = hash_get(hh);
    if (!b) return NT_INVALID_HANDLE;
    if (b->ctx) wrld_hash_free(b->ctx);
    b->magic = 0;
    kfree(b);
    return NT_OK;
}
static LONG WINAPI BCryptHash(HANDLE halg, BYTE *secret, DWORD secretlen, BYTE *in, DWORD n, BYTE *out, DWORD cap) {
    HANDLE h = 0;
    LONG st = BCryptCreateHash(halg, &h, NULL, 0, secret, secretlen, 0);
    if (st) return st;
    st = BCryptHashData(h, in, n, 0);
    if (!st) st = BCryptFinishHash(h, out, cap, 0);
    BCryptDestroyHash(h);
    return st;
}

#define BE(name) { "bcrypt", #name, (void *)name }
const w32_api_t bcrypt_api[] = {
    BE(BCryptOpenAlgorithmProvider), BE(BCryptCloseAlgorithmProvider),
    BE(BCryptGetProperty), BE(BCryptSetProperty),
    BE(BCryptCreateHash), BE(BCryptDuplicateHash), BE(BCryptHashData),
    BE(BCryptFinishHash), BE(BCryptDestroyHash), BE(BCryptHash),
    { NULL, NULL, NULL }
};

/* WoW64: the signatures of this file's API functions (tools/gen_wow_sigs.py) */
#if defined(__x86_64__) && !defined(WOW_SCAN) && __has_include("bcrypt.sig.inc")
#include "bcrypt.sig.inc"
#endif
