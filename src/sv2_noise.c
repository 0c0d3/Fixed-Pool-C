#include "sv2_noise.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <openssl/bn.h>

#include "crypto.h"
#include "sv2.h"

#ifdef HAVE_SECP256K1
#include <secp256k1.h>
#include <secp256k1_extrakeys.h>
#include <secp256k1_schnorrsig.h>
#endif

#define SP_NOISE_PROTOCOL "Noise_NX_Secp256k1+EllSwift_ChaChaPoly_SHA256"
#define SP_NOISE_TAG "bip324_ellswift_xonly_ecdh"

/* ------------------------------------------------------------------ */
/* libsodium / time helpers                                            */
/* ------------------------------------------------------------------ */

static pthread_once_t g_sodium_once = PTHREAD_ONCE_INIT;

static void sodium_init_once(void)
{
    if (sodium_init() < 0) {
        abort();
    }
}

static void ensure_sodium(void)
{
    pthread_once(&g_sodium_once, sodium_init_once);
}

static void sha256(const void *data, size_t len, uint8_t out[32])
{
    crypto_hash_sha256(out, data, len);
}

static void hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *data,
                       size_t len, uint8_t out[32])
{
    crypto_auth_hmacsha256_state st;

    crypto_auth_hmacsha256_init(&st, key, key_len);
    crypto_auth_hmacsha256_update(&st, data, len);
    crypto_auth_hmacsha256_final(&st, out);
}

static void aead_nonce(uint64_t counter, uint8_t nonce[12])
{
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) {
        nonce[4 + i] = (uint8_t)(counter >> (8 * i));
    }
}

static int aead_encrypt(const uint8_t key[32], uint64_t counter, const uint8_t *ad,
                        size_t ad_len, const uint8_t *pt, size_t pt_len,
                        uint8_t *ct)
{
    uint8_t nonce[12];
    unsigned long long ct_len = 0;

    aead_nonce(counter, nonce);
    return crypto_aead_chacha20poly1305_ietf_encrypt(ct, &ct_len, pt, pt_len, ad,
                                                    ad_len, NULL, nonce, key) == 0
               ? 0
               : -1;
}

static int aead_decrypt(const uint8_t key[32], uint64_t counter, const uint8_t *ad,
                        size_t ad_len, const uint8_t *ct, size_t ct_len,
                        uint8_t *pt)
{
    uint8_t nonce[12];
    unsigned long long pt_len = 0;

    aead_nonce(counter, nonce);
    return crypto_aead_chacha20poly1305_ietf_decrypt(pt, &pt_len, NULL, ct, ct_len,
                                                    ad, ad_len, nonce,
                                                    key) == 0
               ? 0
               : -1;
}

/* ------------------------------------------------------------------ */
/* Raw fd I/O                                                          */
/* ------------------------------------------------------------------ */

/* A peer that stops reading (or trickles bytes) must not pin the session
 * thread forever: give up after this many seconds without progress, like the
 * V1 write path does. */
#define SP_NOISE_IO_STALL_LIMIT 30

static int read_full(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    size_t done = 0;
    time_t last_progress = time(NULL);

    while (done < len) {
        ssize_t n = recv(fd, p + done, len - done, 0);
        if (n > 0) {
            done += (size_t)n;
            last_progress = time(NULL);
            continue;
        }
        if (n == 0) {
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd = {.fd = fd, .events = POLLIN};
            if (poll(&pfd, 1, 10000) <= 0 ||
                time(NULL) - last_progress > SP_NOISE_IO_STALL_LIMIT) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    size_t done = 0;
    time_t last_progress = time(NULL);

    while (done < len) {
        ssize_t n = send(fd, p + done, len - done, MSG_NOSIGNAL);
        if (n > 0) {
            done += (size_t)n;
            last_progress = time(NULL);
            continue;
        }
        if (n == 0) {
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            if (poll(&pfd, 1, 10000) <= 0 ||
                time(NULL) - last_progress > SP_NOISE_IO_STALL_LIMIT) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Noise symmetric state                                               */
/* ------------------------------------------------------------------ */

struct sym_state {
    uint8_t h[32];
    uint8_t ck[32];
    uint8_t k[32];
    int has_k;
    uint64_t n;
};

static void sym_init(struct sym_state *s)
{
    uint8_t hash[32];

    memset(s, 0, sizeof(*s));
    sha256(SP_NOISE_PROTOCOL, strlen(SP_NOISE_PROTOCOL), hash);
    memcpy(s->h, hash, 32);
    memcpy(s->ck, hash, 32);
}

static void mix_hash(struct sym_state *s, const void *data, size_t len)
{
    crypto_hash_sha256_state st;

    crypto_hash_sha256_init(&st);
    crypto_hash_sha256_update(&st, s->h, 32);
    if (len != 0) {
        crypto_hash_sha256_update(&st, data, len);
    }
    crypto_hash_sha256_final(&st, s->h);
}

static void hkdf2(const uint8_t ck[32], const uint8_t *ikm, size_t ikm_len,
                  uint8_t new_ck[32], uint8_t key[32])
{
    uint8_t temp[32];
    uint8_t out1[32];
    uint8_t buf[33];

    {
        uint8_t empty = 0;
        hmac_sha256(ck, 32, ikm_len != 0 ? ikm : &empty, ikm_len, temp);
    }
    buf[0] = 0x01;
    hmac_sha256(temp, 32, buf, 1, out1);
    memcpy(buf, out1, 32);
    buf[32] = 0x02;
    hmac_sha256(temp, 32, buf, 33, key);
    memcpy(new_ck, out1, 32);
}

static void mix_key(struct sym_state *s, const uint8_t dh[32])
{
    uint8_t ck[32];
    uint8_t key[32];

    hkdf2(s->ck, dh, 32, ck, key);
    memcpy(s->ck, ck, 32);
    memcpy(s->k, key, 32);
    s->has_k = 1;
    s->n = 0;
    sodium_memzero(ck, sizeof(ck));
    sodium_memzero(key, sizeof(key));
}

static void encrypt_and_hash(struct sym_state *s, const uint8_t *pt, size_t len,
                             uint8_t *ct)
{
    if (!s->has_k) {
        if (len != 0) {
            memcpy(ct, pt, len);
        }
        mix_hash(s, pt, len);
        return;
    }
    (void)aead_encrypt(s->k, s->n++, s->h, 32, pt, len, ct);
    mix_hash(s, ct, len + SP_SV2_NOISE_TAG);
}

static int decrypt_and_hash(struct sym_state *s, const uint8_t *ct, size_t len,
                            uint8_t *pt)
{
    if (!s->has_k) {
        if (len != 0) {
            memcpy(pt, ct, len);
        }
        mix_hash(s, ct, len);
        return 0;
    }
    if (aead_decrypt(s->k, s->n++, s->h, 32, ct, len, pt) != 0) {
        return -1;
    }
    mix_hash(s, ct, len);
    return 0;
}

static void sym_split(struct sym_state *s, uint8_t key1[32], uint8_t key2[32])
{
    /* Noise Split: both keys come from ONE HKDF call (output1, output2). */
    hkdf2(s->ck, NULL, 0, key1, key2);
}

/* ------------------------------------------------------------------ */
/* secp256k1 / ElligatorSwift                                          */
/* ------------------------------------------------------------------ */

#ifdef HAVE_SECP256K1

static secp256k1_context *g_secp;
static pthread_once_t g_secp_once = PTHREAD_ONCE_INIT;

static void secp_init_once(void)
{
    g_secp = secp256k1_context_create(SECP256K1_CONTEXT_SIGN |
                                     SECP256K1_CONTEXT_VERIFY);
}

static secp256k1_context *secp_ctx(void)
{
    pthread_once(&g_secp_once, secp_init_once);
    return g_secp;
}

struct es {
    BN_CTX *ctx;
    BIGNUM *p;
    BIGNUM *c;
    BIGNUM *cm;
    BIGNUM *cp;
    BIGNUM *one;
    BIGNUM *two;
    BIGNUM *three;
    BIGNUM *four;
    BIGNUM *seven;
    BIGNUM *half;
};

struct bna {
    BIGNUM *v[256];
    size_t n;
};

static void es_free(struct es *es)
{
    BN_free(es->p);
    BN_free(es->c);
    BN_free(es->cm);
    BN_free(es->cp);
    BN_free(es->one);
    BN_free(es->two);
    BN_free(es->three);
    BN_free(es->four);
    BN_free(es->seven);
    BN_free(es->half);
    BN_CTX_free(es->ctx);
    memset(es, 0, sizeof(*es));
}

static int es_init(struct es *es)
{
    BIGNUM *zero = NULL;
    BIGNUM *neg3 = NULL;
    BIGNUM *tmp = NULL;
    int rc = -1;

    memset(es, 0, sizeof(*es));
    es->ctx = BN_CTX_new();
    es->p = BN_new();
    es->c = BN_new();
    es->cm = BN_new();
    es->cp = BN_new();
    es->one = BN_new();
    es->two = BN_new();
    es->three = BN_new();
    es->four = BN_new();
    es->seven = BN_new();
    es->half = BN_new();
    zero = BN_new();
    neg3 = BN_new();
    tmp = BN_new();
    if (es->ctx == NULL || es->p == NULL || es->c == NULL || es->cm == NULL ||
        es->cp == NULL || es->one == NULL || es->two == NULL || es->three == NULL ||
        es->four == NULL || es->seven == NULL || es->half == NULL || zero == NULL ||
        neg3 == NULL || tmp == NULL) {
        goto done;
    }
    if (BN_hex2bn(&es->p,
                  "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEFFFFFC2F") == 0) {
        goto done;
    }
    BN_zero(zero);
    BN_one(es->one);
    BN_set_word(es->two, 2);
    BN_set_word(es->three, 3);
    BN_set_word(es->four, 4);
    BN_set_word(es->seven, 7);
    if (!BN_mod_sub(neg3, zero, es->three, es->p, es->ctx)) {
        goto done;
    }
    if (!BN_mod_sqrt(es->c, neg3, es->p, es->ctx)) {
        goto done;
    }
    if (!BN_mod_sqrt(tmp, es->c, es->p, es->ctx)) {
        if (!BN_mod_sub(es->c, zero, es->c, es->p, es->ctx)) {
            goto done;
        }
    }
    /* cm = (1-c)/2, cp = (1+c)/2, half = 1/2 */
    if (!BN_mod_inverse(es->half, es->two, es->p, es->ctx)) {
        goto done;
    }
    if (!BN_mod_sub(tmp, es->one, es->c, es->p, es->ctx) ||
        !BN_mod_mul(es->cm, tmp, es->half, es->p, es->ctx)) {
        goto done;
    }
    if (!BN_mod_add(tmp, es->one, es->c, es->p, es->ctx) ||
        !BN_mod_mul(es->cp, tmp, es->half, es->p, es->ctx)) {
        goto done;
    }
    rc = 0;

done:
    BN_free(zero);
    BN_free(neg3);
    BN_free(tmp);
    if (rc != 0) {
        es_free(es);
    }
    return rc;
}

static BIGNUM *bna_new(struct bna *a)
{
    BIGNUM *b;

    if (a->n >= sizeof(a->v) / sizeof(a->v[0])) {
        return NULL;
    }
    b = BN_new();
    if (b != NULL) {
        a->v[a->n++] = b;
    }
    return b;
}

static void bna_clear(struct bna *a)
{
    for (size_t i = 0; i < a->n; i++) {
        BN_clear_free(a->v[i]);
    }
    a->n = 0;
}

static BIGNUM *badd(struct es *es, struct bna *a, const BIGNUM *x, const BIGNUM *y)
{
    BIGNUM *r = bna_new(a);
    if (r == NULL || !BN_mod_add(r, x, y, es->p, es->ctx)) {
        return NULL;
    }
    return r;
}

static BIGNUM *bsub(struct es *es, struct bna *a, const BIGNUM *x, const BIGNUM *y)
{
    BIGNUM *r = bna_new(a);
    if (r == NULL || !BN_mod_sub(r, x, y, es->p, es->ctx)) {
        return NULL;
    }
    return r;
}

static BIGNUM *bmul(struct es *es, struct bna *a, const BIGNUM *x, const BIGNUM *y)
{
    BIGNUM *r = bna_new(a);
    if (r == NULL || !BN_mod_mul(r, x, y, es->p, es->ctx)) {
        return NULL;
    }
    return r;
}

static BIGNUM *bsqr(struct es *es, struct bna *a, const BIGNUM *x)
{
    BIGNUM *r = bna_new(a);
    if (r == NULL || !BN_mod_sqr(r, x, es->p, es->ctx)) {
        return NULL;
    }
    return r;
}

static BIGNUM *binv(struct es *es, struct bna *a, const BIGNUM *x)
{
    BIGNUM *r;

    if (BN_is_zero(x)) {
        r = bna_new(a);
        if (r != NULL) {
            BN_zero(r);
        }
        return r;
    }
    r = bna_new(a);
    if (r == NULL || BN_mod_inverse(r, x, es->p, es->ctx) == NULL) {
        return NULL;
    }
    return r;
}

static BIGNUM *bneg(struct es *es, struct bna *a, const BIGNUM *x)
{
    BIGNUM *zero = bna_new(a);
    if (zero == NULL) {
        return NULL;
    }
    BN_zero(zero);
    return bsub(es, a, zero, x);
}

static BIGNUM *bsqrt(struct es *es, struct bna *a, const BIGNUM *x)
{
    BIGNUM *r = bna_new(a);
    if (r == NULL || BN_mod_sqrt(r, x, es->p, es->ctx) == NULL) {
        return NULL;
    }
    return r;
}

static int valid_x(struct es *es, struct bna *a, const BIGNUM *x)
{
    BIGNUM *x2 = bsqr(es, a, x);
    BIGNUM *x3 = bmul(es, a, x2, x);
    BIGNUM *v = badd(es, a, x3, es->seven);

    if (v == NULL) {
        return 0;
    }
    return bsqrt(es, a, v) != NULL;
}

static BIGNUM *xswiftec(struct es *es, struct bna *a, const BIGNUM *u_in,
                        const BIGNUM *t_in)
{
    const BIGNUM *u = u_in;
    const BIGNUM *t = t_in;
    BIGNUM *u3;
    BIGNUM *t2;
    BIGNUM *sum;
    BIGNUM *X;
    BIGNUM *Y;
    BIGNUM *x;
    BIGNUM *xoy;

    if (BN_is_zero(u)) {
        u = es->one;
    }
    if (BN_is_zero(t)) {
        t = es->one;
    }
    u3 = bmul(es, a, bsqr(es, a, u), u);
    t2 = bsqr(es, a, t);
    if (u3 == NULL || t2 == NULL) {
        return NULL;
    }
    {
        BIGNUM *inner = badd(es, a, u3, t2);
        if (inner == NULL) {
            return NULL;
        }
        sum = badd(es, a, inner, es->seven);
        if (sum == NULL) {
            return NULL;
        }
    }
    if (BN_is_zero(sum)) {
        t = badd(es, a, t, t);
        if (t == NULL) {
            return NULL;
        }
    }
    X = bmul(es, a, bsub(es, a, badd(es, a, u3, es->seven), bsqr(es, a, t)),
             binv(es, a, badd(es, a, t, t)));
    if (X == NULL) {
        return NULL;
    }
    Y = bmul(es, a, badd(es, a, X, t), binv(es, a, bmul(es, a, es->c, u)));
    if (Y == NULL) {
        return NULL;
    }
    x = badd(es, a, u, bmul(es, a, es->four, bsqr(es, a, Y)));
    if (x == NULL) {
        return NULL;
    }
    if (valid_x(es, a, x)) {
        return x;
    }
    xoy = bmul(es, a, X, binv(es, a, Y));
    if (xoy == NULL) {
        return NULL;
    }
    x = bmul(es, a, bsub(es, a, bneg(es, a, xoy), u), es->half);
    if (x == NULL) {
        return NULL;
    }
    if (valid_x(es, a, x)) {
        return x;
    }
    return bmul(es, a, bsub(es, a, xoy, u), es->half);
}

static BIGNUM *xswiftec_inv(struct es *es, struct bna *a, const BIGNUM *x,
                            const BIGNUM *u, int branch)
{
    BIGNUM *u2 = bsqr(es, a, u);
    BIGNUM *u3p7 = badd(es, a, bmul(es, a, u2, u), es->seven);
    BIGNUM *s;
    const BIGNUM *v;

    if (u2 == NULL || u3p7 == NULL) {
        return NULL;
    }
    if ((branch & 2) == 0) {
        if (valid_x(es, a, bsub(es, a, bneg(es, a, x), u))) {
            return NULL;
        }
        v = x;
        s = bneg(es, a,
                 bmul(es, a, u3p7,
                      binv(es, a, badd(es, a, badd(es, a, u2, bmul(es, a, u, v)),
                                       bsqr(es, a, v)))));
    } else {
        BIGNUM *t;
        s = bsub(es, a, x, u);
        if (s == NULL) {
            return NULL;
        }
        if (BN_is_zero(s)) {
            return NULL;
        }
        t = bsqrt(es, a,
                  bneg(es, a, bmul(es, a, s,
                                  badd(es, a, bmul(es, a, es->four, u3p7),
                                       bmul(es, a, bmul(es, a, es->three, u2),
                                            s)))));
        if (t == NULL) {
            return NULL;
        }
        if ((branch & 1) != 0 && BN_is_zero(t)) {
            return NULL;
        }
        v = bmul(es, a, bsub(es, a, bmul(es, a, t, binv(es, a, s)), u), es->half);
    }
    if (s == NULL || v == NULL) {
        return NULL;
    }
    {
        BIGNUM *w = bsqrt(es, a, s);
        if (w == NULL) {
            return NULL;
        }
        switch (branch & 5) {
        case 0:
            return bneg(es, a, bmul(es, a, w, badd(es, a, bmul(es, a, u, es->cm), v)));
        case 1:
            return bmul(es, a, w, badd(es, a, bmul(es, a, u, es->cp), v));
        case 4:
            return bmul(es, a, w, badd(es, a, bmul(es, a, u, es->cm), v));
        default:
            return bneg(es, a, bmul(es, a, w, badd(es, a, bmul(es, a, u, es->cp), v)));
        }
    }
}

int sp_sv2_ellswift_available(void)
{
    return 1;
}

static int seckey_pub_x(const uint8_t seckey[32], uint8_t pub_x[32]);

int sp_sv2_xonly_pubkey(const uint8_t seckey[32], uint8_t pub_x[32])
{
    if (secp_ctx() == NULL || secp256k1_ec_seckey_verify(secp_ctx(), seckey) != 1) {
        return -1;
    }
    return seckey_pub_x(seckey, pub_x);
}

int sp_sv2_ellswift_test_decode(const uint8_t enc[64], uint8_t x_out[32])
{
    struct es es;
    struct bna a;
    BIGNUM *u;
    BIGNUM *t;
    BIGNUM *x;
    int rc = -1;

    ensure_sodium();
    memset(&a, 0, sizeof(a));
    if (es_init(&es) != 0) {
        return -1;
    }
    u = bna_new(&a);
    t = bna_new(&a);
    if (u == NULL || t == NULL ||
        BN_bin2bn(enc, 32, u) == NULL || BN_bin2bn(enc + 32, 32, t) == NULL) {
        goto done;
    }
    if (!BN_nnmod(u, u, es.p, es.ctx) || !BN_nnmod(t, t, es.p, es.ctx)) {
        goto done;
    }
    x = xswiftec(&es, &a, u, t);
    if (x == NULL || BN_bn2binpad(x, x_out, 32) != 32) {
        goto done;
    }
    rc = 0;

done:
    bna_clear(&a);
    es_free(&es);
    return rc;
}

int sp_sv2_ellswift_test_encode(const uint8_t x[32], uint8_t enc[64])
{
    struct es es;
    int rc = -1;

    ensure_sodium();
    if (es_init(&es) != 0) {
        return -1;
    }
    for (int attempt = 0; attempt < 1000; attempt++) {
        struct bna a;
        uint8_t rnd[33];
        BIGNUM *u;
        BIGNUM *xb;
        BIGNUM *t;

        memset(&a, 0, sizeof(a));
        randombytes_buf(rnd, sizeof(rnd));
        u = bna_new(&a);
        xb = bna_new(&a);
        if (u == NULL || xb == NULL ||
            BN_bin2bn(rnd, 32, u) == NULL ||
            BN_bin2bn(x, 32, xb) == NULL) {
            bna_clear(&a);
            break;
        }
        if (BN_cmp(u, es.p) >= 0 || BN_is_zero(u)) {
            bna_clear(&a);
            continue;
        }
        if (!BN_nnmod(xb, xb, es.p, es.ctx)) {
            bna_clear(&a);
            break;
        }
        t = xswiftec_inv(&es, &a, xb, u, rnd[32] & 7);
        if (t != NULL) {
            if (BN_bn2binpad(u, enc, 32) == 32 &&
                BN_bn2binpad(t, enc + 32, 32) == 32) {
                rc = 0;
            }
            bna_clear(&a);
            break;
        }
        bna_clear(&a);
    }
    es_free(&es);
    return rc;
}

static int ecdh_xonly(const uint8_t priv[32], const uint8_t peer_x[32],
                      uint8_t out[32])
{
    secp256k1_context *ctx = secp_ctx();
    secp256k1_pubkey pub;
    uint8_t ser[33];
    size_t len = sizeof(ser);

    ser[0] = 0x02;
    memcpy(ser + 1, peer_x, 32);
    if (ctx == NULL || !secp256k1_ec_pubkey_parse(ctx, &pub, ser, sizeof(ser))) {
        return -1;
    }
    if (!secp256k1_ec_pubkey_tweak_mul(ctx, &pub, priv)) {
        return -1;
    }
    if (!secp256k1_ec_pubkey_serialize(ctx, ser, &len, &pub,
                                      SECP256K1_EC_COMPRESSED) ||
        len != 33) {
        return -1;
    }
    memcpy(out, ser + 1, 32);
    return 0;
}

static void tagged_hash(const char *tag, const uint8_t *a, size_t alen,
                        const uint8_t *b, size_t blen, const uint8_t *c,
                        size_t clen, uint8_t out[32])
{
    uint8_t tag_hash[32];
    crypto_hash_sha256_state st;

    sha256(tag, strlen(tag), tag_hash);
    crypto_hash_sha256_init(&st);
    crypto_hash_sha256_update(&st, tag_hash, 32);
    crypto_hash_sha256_update(&st, tag_hash, 32);
    if (alen) {
        crypto_hash_sha256_update(&st, a, alen);
    }
    if (blen) {
        crypto_hash_sha256_update(&st, b, blen);
    }
    if (clen) {
        crypto_hash_sha256_update(&st, c, clen);
    }
    crypto_hash_sha256_final(&st, out);
}

int sp_sv2_ellswift_test_ecdh(const uint8_t priv[32], const uint8_t ours[64],
                             const uint8_t theirs[64], int initiating,
                             uint8_t out[32])
{
    uint8_t x[32];
    uint8_t shared[32];

    if (sp_sv2_ellswift_test_decode(theirs, x) != 0 ||
        ecdh_xonly(priv, x, shared) != 0) {
        return -1;
    }
    if (initiating) {
        tagged_hash(SP_NOISE_TAG, ours, 64, theirs, 64, shared, 32, out);
    } else {
        tagged_hash(SP_NOISE_TAG, theirs, 64, ours, 64, shared, 32, out);
    }
    sodium_memzero(shared, sizeof(shared));
    return 0;
}

static int seckey_pub_x(const uint8_t seckey[32], uint8_t pub_x[32])
{
    secp256k1_context *ctx = secp_ctx();
    secp256k1_pubkey pub;
    uint8_t ser[33];
    size_t len = sizeof(ser);

    if (ctx == NULL || !secp256k1_ec_pubkey_create(ctx, &pub, seckey)) {
        return -1;
    }
    if (!secp256k1_ec_pubkey_serialize(ctx, ser, &len, &pub,
                                      SECP256K1_EC_COMPRESSED) ||
        len != 33) {
        return -1;
    }
    memcpy(pub_x, ser + 1, 32);
    return 0;
}

static int schnorr_sign(const uint8_t seckey[32], const uint8_t msg[32],
                        const uint8_t aux[32], uint8_t sig[64])
{
    secp256k1_context *ctx = secp_ctx();
    secp256k1_keypair kp;

    if (ctx == NULL || !secp256k1_keypair_create(ctx, &kp, seckey)) {
        return -1;
    }
    return secp256k1_schnorrsig_sign32(ctx, sig, msg, &kp, aux) == 1 ? 0 : -1;
}

static int schnorr_verify(const uint8_t pub_x[32], const uint8_t msg[32],
                          const uint8_t sig[64])
{
    secp256k1_context *ctx = secp_ctx();
    secp256k1_xonly_pubkey pub;

    if (ctx == NULL || !secp256k1_xonly_pubkey_parse(ctx, &pub, pub_x)) {
        return -1;
    }
    return secp256k1_schnorrsig_verify(ctx, sig, msg, 32, &pub) == 1 ? 0 : -1;
}

#else /* !HAVE_SECP256K1 */

int sp_sv2_ellswift_available(void)
{
    return 0;
}

int sp_sv2_ellswift_test_decode(const uint8_t enc[64], uint8_t x_out[32])
{
    (void)enc;
    (void)x_out;
    return -1;
}

int sp_sv2_xonly_pubkey(const uint8_t seckey[32], uint8_t pub_x[32])
{
    (void)seckey;
    (void)pub_x;
    return -1;
}

int sp_sv2_ellswift_test_encode(const uint8_t x[32], uint8_t enc[64])
{
    (void)x;
    (void)enc;
    return -1;
}

int sp_sv2_ellswift_test_ecdh(const uint8_t priv[32], const uint8_t ours[64],
                             const uint8_t theirs[64], int initiating,
                             uint8_t out[32])
{
    (void)priv;
    (void)ours;
    (void)theirs;
    (void)initiating;
    (void)out;
    return -1;
}

#endif /* HAVE_SECP256K1 */

/* ------------------------------------------------------------------ */
/* Authority token (base58check of 0x0100 || x-only pubkey)             */
/* ------------------------------------------------------------------ */

static const char g_b58[] = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

int sp_sv2_authority_token(const uint8_t pub_x[32], char *out, size_t cap)
{
    uint8_t payload[38];
    uint8_t check[32];
    uint8_t digits[64];
    size_t nd = 0;
    size_t zeros = 0;
    size_t need;

    if (out == NULL || pub_x == NULL) {
        return -1;
    }
    payload[0] = 0x01;
    payload[1] = 0x00;
    memcpy(payload + 2, pub_x, 32);
    if (sp_sha256d(payload, 34, check) != 0) {
        return -1;
    }
    memcpy(payload + 34, check, 4);

    for (size_t i = 0; i < sizeof(payload); i++) {
        unsigned carry = payload[i];
        for (size_t k = 0; k < nd; k++) {
            carry += (unsigned)digits[k] * 256u;
            digits[k] = (uint8_t)(carry % 58u);
            carry /= 58u;
        }
        while (carry != 0) {
            if (nd >= sizeof(digits)) {
                return -1;
            }
            digits[nd++] = (uint8_t)(carry % 58u);
            carry /= 58u;
        }
    }
    while (zeros < sizeof(payload) && payload[zeros] == 0) {
        zeros++;
    }
    need = zeros + nd;
    if (need + 1 > cap) {
        return -1;
    }
    {
        size_t o = 0;
        for (size_t i = 0; i < zeros; i++) {
            out[o++] = '1';
        }
        for (size_t i = 0; i < nd; i++) {
            out[o++] = g_b58[digits[nd - 1 - i]];
        }
        out[o] = '\0';
    }
    return 0;
}

int sp_sv2_authority_from_token(const char *token, uint8_t pub_x[32])
{
    uint8_t bytes[64];
    size_t nb = 0;
    size_t zeros = 0;
    uint8_t check[32];

    if (token == NULL || pub_x == NULL) {
        return -1;
    }
    while (token[zeros] == '1') {
        zeros++;
    }
    for (const char *p = token + zeros; *p != '\0'; p++) {
        const char *pos = strchr(g_b58, *p);
        unsigned carry;
        if (pos == NULL) {
            return -1;
        }
        carry = (unsigned)(pos - g_b58);
        for (size_t k = 0; k < nb; k++) {
            carry += (unsigned)bytes[k] * 58u;
            bytes[k] = (uint8_t)(carry & 0xffu);
            carry >>= 8;
        }
        while (carry != 0) {
            if (nb >= sizeof(bytes)) {
                return -1;
            }
            bytes[nb++] = (uint8_t)(carry & 0xffu);
            carry >>= 8;
        }
    }
    {
        size_t total = zeros + nb;
        uint8_t full[64];
        if (total != 38) {
            return -1;
        }
        memset(full, 0, zeros);
        for (size_t i = 0; i < nb; i++) {
            full[zeros + i] = bytes[nb - 1 - i];
        }
        if (full[0] != 0x01 || full[1] != 0x00) {
            return -1;
        }
        if (sp_sha256d(full, 34, check) != 0 ||
            memcmp(check, full + 34, 4) != 0) {
            return -1;
        }
        memcpy(pub_x, full + 2, 32);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Server keys                                                         */
/* ------------------------------------------------------------------ */

static int read_key_file(const char *path, uint8_t out[32])
{
    char buf[128];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    size_t len = 0;

    if (fd < 0) {
        return -1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    len = (size_t)n;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                      buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
        len--;
    }
    if (len != 64 || sp_hex_decode(buf, 64, out, 32, NULL) != 0) {
        return -1;
    }
    return 0;
}

static int create_key_file(const char *path, uint8_t priv[32])
{
    char hex[65];
    int fd;
    int rc = -1;

    ensure_sodium();
    for (;;) {
        randombytes_buf(priv, 32);
#ifdef HAVE_SECP256K1
        if (!secp256k1_ec_seckey_verify(secp_ctx(), priv)) {
            continue;
        }
#endif
        break;
    }
    sp_hex_encode(priv, 32, hex);
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return errno == EEXIST ? 1 : -1;
    }
    {
        ssize_t wn = write(fd, hex, 64);
        ssize_t nl = write(fd, "\n", 1);
        if (wn != 64 || nl != 1) {
            close(fd);
            unlink(path);
            return -1;
        }
    }
    if (close(fd) != 0) {
        unlink(path);
        return -1;
    }
    rc = 0;
    return rc;
}

static int load_or_create_key(const char *dir, const char *name, uint8_t priv[32],
                              struct sp_logger *log, char *err, size_t errcap)
{
    char path[SP_MAX_PATH];
    int tries = 0;

    if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) {
        snprintf(err, errcap, "key path too long");
        return -1;
    }
    for (;;) {
        if (read_key_file(path, priv) == 0) {
            return 0;
        }
        {
            int r = create_key_file(path, priv);
            if (r == 0) {
                SP_LOGI(log, "sv2: created key %s", path);
                return 0;
            }
            if (r < 0) {
                snprintf(err, errcap, "cannot create key '%s': %s", path,
                         strerror(errno));
                return -1;
            }
        }
        if (++tries > 3) {
            snprintf(err, errcap, "cannot load key '%s'", path);
            return -1;
        }
    }
}

int sp_sv2_keys_load(const char *dir, struct sp_sv2_keys *keys,
                     struct sp_logger *log, char *err, size_t errcap)
{
    memset(keys, 0, sizeof(*keys));
    ensure_sodium();
    if (dir == NULL || dir[0] == '\0') {
        snprintf(err, errcap, "stratum_v2_key_dir is not configured");
        return -1;
    }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) {
        snprintf(err, errcap, "cannot create key dir '%s': %s", dir, strerror(errno));
        return -1;
    }
    if (load_or_create_key(dir, "authority.key", keys->authority_priv, log, err,
                           errcap) != 0 ||
        load_or_create_key(dir, "static.key", keys->static_priv, log, err,
                           errcap) != 0) {
        sp_sv2_keys_wipe(keys);
        return -1;
    }
#ifdef HAVE_SECP256K1
    if (seckey_pub_x(keys->authority_priv, keys->authority_pub_x) != 0 ||
        seckey_pub_x(keys->static_priv, keys->static_pub_x) != 0) {
        snprintf(err, errcap, "invalid secp256k1 key");
        sp_sv2_keys_wipe(keys);
        return -1;
    }
#else
    snprintf(err, errcap, "Stratum V2 Noise requires libsecp256k1");
    sp_sv2_keys_wipe(keys);
    return -1;
#endif
    return 0;
}

void sp_sv2_keys_wipe(struct sp_sv2_keys *keys)
{
    if (keys != NULL) {
        sodium_memzero(keys, sizeof(*keys));
    }
}

/* ------------------------------------------------------------------ */
/* Certificate                                                         */
/* ------------------------------------------------------------------ */

static void cert_digest(uint16_t version, uint32_t valid_from,
                        uint32_t not_valid_after, const uint8_t static_x[32],
                        uint8_t out[32])
{
    uint8_t msg[42];

    msg[0] = (uint8_t)version;
    msg[1] = (uint8_t)(version >> 8);
    for (int i = 0; i < 4; i++) {
        msg[2 + i] = (uint8_t)(valid_from >> (8 * i));
        msg[6 + i] = (uint8_t)(not_valid_after >> (8 * i));
    }
    memcpy(msg + 10, static_x, 32);
    sha256(msg, sizeof(msg), out);
}

/* ------------------------------------------------------------------ */
/* Handshake                                                           */
/* ------------------------------------------------------------------ */

#ifdef HAVE_SECP256K1

static int random_seckey(uint8_t priv[32])
{
    ensure_sodium();
    for (;;) {
        randombytes_buf(priv, 32);
        if (secp256k1_ec_seckey_verify(secp_ctx(), priv)) {
            return 0;
        }
    }
}

static int ellswift_encode_x(const uint8_t x[32], uint8_t enc[64])
{
    return sp_sv2_ellswift_test_encode(x, enc);
}

static int ellswift_ecdh(const uint8_t priv[32], const uint8_t ours[64],
                         const uint8_t theirs[64], int initiating, uint8_t out[32])
{
    return sp_sv2_ellswift_test_ecdh(priv, ours, theirs, initiating, out);
}

int sp_sv2_noise_server(int fd, const struct sp_sv2_keys *keys,
                        struct sp_sv2_noise *out, char *err, size_t errcap)
{
    struct sym_state ss;
    uint8_t re[64];
    uint8_t e_priv[32];
    uint8_t e_pub_x[32];
    uint8_t e_enc[64];
    uint8_t dh[32];
    uint8_t s_enc[64];
    uint8_t enc_static[64 + SP_SV2_NOISE_TAG];
    uint8_t cert[SP_SV2_NOISE_CERT_SIZE];
    uint8_t enc_cert[SP_SV2_NOISE_CERT_SIZE + SP_SV2_NOISE_TAG];
    uint8_t act2[64 + (64 + SP_SV2_NOISE_TAG) + (SP_SV2_NOISE_CERT_SIZE + SP_SV2_NOISE_TAG)];
    uint8_t key1[32];
    uint8_t key2[32];
    uint32_t now = (uint32_t)time(NULL);
    uint32_t valid_from = now > 3600 ? now - 3600 : 0;
    uint32_t valid_after = now + 3600;
    uint8_t digest[32];
    uint8_t aux[32];
    size_t off = 0;

    ensure_sodium();
    sym_init(&ss);
    mix_hash(&ss, NULL, 0); /* empty prologue, as the Noise spec/Go do */
    if (read_full(fd, re, sizeof(re)) != 0) {
        snprintf(err, errcap, "noise: failed to read act1");
        return -1;
    }
    mix_hash(&ss, re, sizeof(re));
    encrypt_and_hash(&ss, NULL, 0, NULL);

    if (random_seckey(e_priv) != 0 || seckey_pub_x(e_priv, e_pub_x) != 0 ||
        ellswift_encode_x(e_pub_x, e_enc) != 0) {
        snprintf(err, errcap, "noise: ephemeral key failed");
        return -1;
    }
    mix_hash(&ss, e_enc, sizeof(e_enc));
    if (ellswift_ecdh(e_priv, e_enc, re, 0, dh) != 0) {
        snprintf(err, errcap, "noise: ee failed");
        return -1;
    }
    mix_key(&ss, dh);

    if (ellswift_encode_x(keys->static_pub_x, s_enc) != 0) {
        snprintf(err, errcap, "noise: static encode failed");
        return -1;
    }
    encrypt_and_hash(&ss, s_enc, sizeof(s_enc), enc_static);
    if (ellswift_ecdh(keys->static_priv, s_enc, re, 0, dh) != 0) {
        snprintf(err, errcap, "noise: es failed");
        return -1;
    }
    mix_key(&ss, dh);

    /* certificate: version 0, +-1h validity, BIP340 signature by authority */
    cert[0] = 0;
    cert[1] = 0;
    for (int i = 0; i < 4; i++) {
        cert[2 + i] = (uint8_t)(valid_from >> (8 * i));
        cert[6 + i] = (uint8_t)(valid_after >> (8 * i));
    }
    cert_digest(0, valid_from, valid_after, keys->static_pub_x, digest);
    randombytes_buf(aux, sizeof(aux));
    if (schnorr_sign(keys->authority_priv, digest, aux, cert + 10) != 0) {
        snprintf(err, errcap, "noise: certificate signing failed");
        return -1;
    }
    encrypt_and_hash(&ss, cert, sizeof(cert), enc_cert);

    memcpy(act2 + off, e_enc, sizeof(e_enc));
    off += sizeof(e_enc);
    memcpy(act2 + off, enc_static, sizeof(enc_static));
    off += sizeof(enc_static);
    memcpy(act2 + off, enc_cert, sizeof(enc_cert));
    off += sizeof(enc_cert);
    if (write_full(fd, act2, off) != 0) {
        snprintf(err, errcap, "noise: failed to write act2");
        return -1;
    }

    /* Standard NX has a third act (initiator static + se); the Spiral Go pool
     * stops after act2. Probe without consuming bytes: peek, then trial-decrypt
     * both plausible act3 sizes (80 = ellswift static, 48 = x-only static). */
    memset(out, 0, sizeof(*out));
    out->act3_trial80 = -1;
    out->act3_trial48 = -1;
    {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int pr = poll(&pfd, 1, 2000);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            uint8_t peek[96];
            ssize_t avail = 0;
            int waited = 0;
            /* Accumulate up to a full 80-byte act3 (64-byte ElligatorSwift
             * static + tag) before deciding. Stopping at 48 bytes made a
             * fragmented 80-byte act3 look like "no act3": the leftover bytes
             * were then fed to the frame reader and the connection died.
             * Bounded to 1 s so a 2-message peer with a short first frame is
             * not delayed more than that. */
            for (;;) {
                avail = recv(fd, peek, sizeof(peek), MSG_PEEK | MSG_DONTWAIT);
                if (avail <= 0 || avail >= 80 || waited >= 1000) {
                    break;
                }
                usleep(20000);
                waited += 20;
            }
            out->act3_avail = avail > 0 ? (size_t)avail : 0;
            static const size_t lens[2] = {80, 48};
            for (int i = 0; i < 2 && !out->act3; i++) {
                size_t tl = lens[i];
                uint8_t ct[80];
                uint8_t pt[64];
                int *trial = tl == 80 ? &out->act3_trial80 : &out->act3_trial48;
                if (avail < (ssize_t)tl) {
                    *trial = -1;
                    continue;
                }
                memcpy(ct, peek, tl);
                if (aead_decrypt(ss.k, ss.n, ss.h, 32, ct, tl, pt) != 0) {
                    *trial = 0;
                    continue;
                }
                {
                    uint8_t discard[80];
                    if (read_full(fd, discard, tl) != 0) {
                        snprintf(err, errcap, "noise: failed to consume act3");
                        return -1;
                    }
                }
                *trial = 1;
                ss.n++;
                mix_hash(&ss, ct, tl);
                if (tl == 80) {
                    if (ellswift_ecdh(e_priv, e_enc, pt, 0, dh) != 0) {
                        snprintf(err, errcap, "noise: act3 se failed");
                        return -1;
                    }
                } else {
                    uint8_t shared[32];
                    if (ecdh_xonly(e_priv, pt, shared) != 0) {
                        snprintf(err, errcap, "noise: act3 se (x-only) failed");
                        return -1;
                    }
                    tagged_hash(SP_NOISE_TAG, pt, 32, e_enc, 64, shared, 32, dh);
                    sodium_memzero(shared, sizeof(shared));
                }
                mix_key(&ss, dh);
                out->act3 = 1;
                out->act3_len = (int)tl;
            }
        }
    }

    sym_split(&ss, key1, key2);
    out->fd = fd;
    memcpy(out->recv_key, key1, 32); /* initiator -> responder */
    memcpy(out->send_key, key2, 32); /* responder -> initiator */
    return 0;
}

int sp_sv2_noise_client(int fd, const uint8_t *authority_pub_x,
                        struct sp_sv2_noise *out,
                        uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                        size_t errcap)
{
    return sp_sv2_noise_client_ex(fd, authority_pub_x, 0, out, cert_out, err,
                                  errcap);
}

int sp_sv2_noise_client_ex(int fd, const uint8_t *authority_pub_x,
                           int act3_mode, struct sp_sv2_noise *out,
                           uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                           size_t errcap)
{
    struct sym_state ss;
    uint8_t e_priv[32];
    uint8_t e_pub_x[32];
    uint8_t e_enc[64];
    uint8_t dh[32];
    uint8_t act2[64 + (64 + SP_SV2_NOISE_TAG) + (SP_SV2_NOISE_CERT_SIZE + SP_SV2_NOISE_TAG)];
    uint8_t rs_enc[64];
    uint8_t cert[SP_SV2_NOISE_CERT_SIZE];
    uint8_t key1[32];
    uint8_t key2[32];
    uint16_t version;
    uint32_t valid_from;
    uint32_t valid_after;
    uint8_t digest[32];
    uint8_t static_x[32];
    size_t static_end = 64 + 64 + SP_SV2_NOISE_TAG;

    ensure_sodium();
    sym_init(&ss);
    mix_hash(&ss, NULL, 0); /* empty prologue, as the Noise spec/Go do */
    if (random_seckey(e_priv) != 0 || seckey_pub_x(e_priv, e_pub_x) != 0 ||
        ellswift_encode_x(e_pub_x, e_enc) != 0) {
        snprintf(err, errcap, "noise: ephemeral key failed");
        return -1;
    }
    mix_hash(&ss, e_enc, sizeof(e_enc));
    encrypt_and_hash(&ss, NULL, 0, NULL);
    if (write_full(fd, e_enc, sizeof(e_enc)) != 0) {
        snprintf(err, errcap, "noise: failed to write act1");
        return -1;
    }
    if (read_full(fd, act2, sizeof(act2)) != 0) {
        snprintf(err, errcap, "noise: failed to read act2");
        return -1;
    }
    mix_hash(&ss, act2, 64);
    if (ellswift_ecdh(e_priv, e_enc, act2, 1, dh) != 0) {
        snprintf(err, errcap, "noise: ee failed");
        return -1;
    }
    mix_key(&ss, dh);
    if (decrypt_and_hash(&ss, act2 + 64, 64 + SP_SV2_NOISE_TAG, rs_enc) != 0) {
        snprintf(err, errcap, "noise: failed to decrypt static key");
        return -1;
    }
    if (ellswift_ecdh(e_priv, e_enc, rs_enc, 1, dh) != 0) {
        snprintf(err, errcap, "noise: es failed");
        return -1;
    }
    mix_key(&ss, dh);
    if (decrypt_and_hash(&ss, act2 + static_end,
                         SP_SV2_NOISE_CERT_SIZE + SP_SV2_NOISE_TAG, cert) != 0) {
        snprintf(err, errcap, "noise: failed to decrypt certificate");
        return -1;
    }
    version = (uint16_t)(cert[0] | ((uint16_t)cert[1] << 8));
    valid_from = (uint32_t)cert[2] | ((uint32_t)cert[3] << 8) |
                 ((uint32_t)cert[4] << 16) | ((uint32_t)cert[5] << 24);
    valid_after = (uint32_t)cert[6] | ((uint32_t)cert[7] << 8) |
                  ((uint32_t)cert[8] << 16) | ((uint32_t)cert[9] << 24);
    if (version != 0) {
        snprintf(err, errcap, "noise: unsupported certificate version %u", version);
        return -1;
    }
    {
        uint32_t now = (uint32_t)time(NULL);
        if (now < valid_from || now > valid_after) {
            snprintf(err, errcap, "noise: certificate expired");
            return -1;
        }
    }
    if (sp_sv2_ellswift_test_decode(rs_enc, static_x) != 0) {
        snprintf(err, errcap, "noise: bad static key encoding");
        return -1;
    }
    cert_digest(version, valid_from, valid_after, static_x, digest);
    if (authority_pub_x != NULL && schnorr_verify(authority_pub_x, digest,
                                                  cert + 10) != 0) {
        snprintf(err, errcap, "noise: certificate is not signed by the authority key");
        return -1;
    }
    if (cert_out != NULL) {
        memcpy(cert_out, cert, sizeof(cert));
    }

    if (act3_mode != 0) {
        /* Standard NX act 3: -> s, se */
        uint8_t s_priv[32];
        uint8_t s_pub_x[32];
        uint8_t s_enc[64];
        uint8_t ct[64 + SP_SV2_NOISE_TAG];
        size_t s_len = act3_mode == 1 ? sizeof(s_enc) : 32;
        uint8_t dh3[32];

        if (random_seckey(s_priv) != 0 || seckey_pub_x(s_priv, s_pub_x) != 0) {
            snprintf(err, errcap, "noise: act3 key failed");
            return -1;
        }
        if (act3_mode == 1) {
            if (ellswift_encode_x(s_pub_x, s_enc) != 0) {
                snprintf(err, errcap, "noise: act3 encode failed");
                return -1;
            }
        } else {
            memcpy(s_enc, s_pub_x, 32);
        }
        encrypt_and_hash(&ss, s_enc, s_len, ct);
        if (act3_mode == 1) {
            if (ellswift_ecdh(s_priv, s_enc, act2, 1, dh3) != 0) {
                snprintf(err, errcap, "noise: act3 se failed");
                return -1;
            }
        } else {
            uint8_t shared[32];
            uint8_t peer_x[32];
            if (sp_sv2_ellswift_test_decode(act2, peer_x) != 0 ||
                ecdh_xonly(s_priv, peer_x, shared) != 0) {
                snprintf(err, errcap, "noise: act3 se (x-only) failed");
                return -1;
            }
            tagged_hash(SP_NOISE_TAG, s_enc, 32, act2, 64, shared, 32, dh3);
            sodium_memzero(shared, sizeof(shared));
        }
        mix_key(&ss, dh3);
        if (write_full(fd, ct, s_len + SP_SV2_NOISE_TAG) != 0) {
            snprintf(err, errcap, "noise: failed to write act3");
            return -1;
        }
        sodium_memzero(s_priv, sizeof(s_priv));
    }

    sym_split(&ss, key1, key2);
    memset(out, 0, sizeof(*out));
    out->fd = fd;
    memcpy(out->send_key, key1, 32); /* initiator -> responder */
    memcpy(out->recv_key, key2, 32);
    return 0;
}

#else /* !HAVE_SECP256K1 */

int sp_sv2_noise_server(int fd, const struct sp_sv2_keys *keys,
                        struct sp_sv2_noise *out, char *err, size_t errcap)
{
    (void)fd;
    (void)keys;
    (void)out;
    snprintf(err, errcap, "Stratum V2 Noise handshake requires libsecp256k1");
    return -1;
}

int sp_sv2_noise_client(int fd, const uint8_t *authority_pub_x,
                        struct sp_sv2_noise *out,
                        uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                        size_t errcap)
{
    return sp_sv2_noise_client_ex(fd, authority_pub_x, 0, out, cert_out, err,
                                  errcap);
}

int sp_sv2_noise_client_ex(int fd, const uint8_t *authority_pub_x,
                           int act3_mode, struct sp_sv2_noise *out,
                           uint8_t cert_out[SP_SV2_NOISE_CERT_SIZE], char *err,
                           size_t errcap)
{
    (void)fd;
    (void)authority_pub_x;
    (void)out;
    (void)cert_out;
    snprintf(err, errcap, "Stratum V2 Noise handshake requires libsecp256k1");
    return -1;
}

#endif /* HAVE_SECP256K1 */

/* ------------------------------------------------------------------ */
/* Encrypted framing                                                   */
/* ------------------------------------------------------------------ */

int sp_sv2_noise_read_frame(struct sp_sv2_noise *n, uint8_t *out, size_t cap,
                           size_t *out_len, char *err, size_t errcap)
{
    uint8_t enc_header[SP_SV2_HEADER_SIZE + SP_SV2_NOISE_TAG];
    uint8_t header[SP_SV2_HEADER_SIZE];
    uint32_t length;
    size_t off;
    uint32_t remaining;

    if (read_full(n->fd, enc_header, sizeof(enc_header)) != 0) {
        snprintf(err, errcap, "encrypted header read failed (peer closed/timeout)");
        return -1;
    }
    if (aead_decrypt(n->recv_key, n->recv_nonce, NULL, 0, enc_header,
                     sizeof(enc_header), header) != 0) {
        snprintf(err, errcap, "header decrypt failed (key/nonce mismatch)");
        return -1;
    }
    n->recv_nonce++;
    length = (uint32_t)header[3] | ((uint32_t)header[4] << 8) |
             ((uint32_t)header[5] << 16);
    if (length > SP_SV2_MAX_MESSAGE || cap < SP_SV2_HEADER_SIZE + (size_t)length) {
        snprintf(err, errcap, "invalid frame length %u", length);
        return -1;
    }
    memcpy(out, header, sizeof(header));
    off = SP_SV2_HEADER_SIZE;
    remaining = length;
    while (remaining > 0) {
        size_t block = remaining > SP_SV2_NOISE_MAX_PLAINTEXT
                           ? SP_SV2_NOISE_MAX_PLAINTEXT
                           : remaining;
        uint8_t ct[SP_SV2_NOISE_MAX_PLAINTEXT + SP_SV2_NOISE_TAG];

        if (read_full(n->fd, ct, block + SP_SV2_NOISE_TAG) != 0) {
            snprintf(err, errcap, "encrypted payload read failed");
            return -1;
        }
        if (aead_decrypt(n->recv_key, n->recv_nonce, NULL, 0, ct,
                         block + SP_SV2_NOISE_TAG, out + off) != 0) {
            snprintf(err, errcap, "payload decrypt failed (key/nonce mismatch)");
            return -1;
        }
        n->recv_nonce++;
        off += block;
        remaining -= (uint32_t)block;
    }
    *out_len = off;
    return 0;
}

int sp_sv2_noise_write_frame(struct sp_sv2_noise *n, const uint8_t *frame,
                            size_t len)
{
    uint32_t length;
    size_t blocks;
    size_t total;
    uint8_t *out;
    size_t off = 0;
    size_t remaining;

    if (len < SP_SV2_HEADER_SIZE) {
        return -1;
    }
    length = (uint32_t)frame[3] | ((uint32_t)frame[4] << 8) |
             ((uint32_t)frame[5] << 16);
    if (length > SP_SV2_MAX_MESSAGE || len != SP_SV2_HEADER_SIZE + (size_t)length) {
        return -1;
    }
    blocks = (length + SP_SV2_NOISE_MAX_PLAINTEXT - 1) / SP_SV2_NOISE_MAX_PLAINTEXT;
    total = SP_SV2_HEADER_SIZE + SP_SV2_NOISE_TAG + length + blocks * SP_SV2_NOISE_TAG;
    out = malloc(total);
    if (out == NULL) {
        return -1;
    }
    if (aead_encrypt(n->send_key, n->send_nonce++, NULL, 0, frame,
                     SP_SV2_HEADER_SIZE, out) != 0) {
        free(out);
        return -1;
    }
    off = SP_SV2_HEADER_SIZE + SP_SV2_NOISE_TAG;
    remaining = length;
    {
        size_t pos = SP_SV2_HEADER_SIZE;
        while (remaining > 0) {
            size_t block = remaining > SP_SV2_NOISE_MAX_PLAINTEXT
                               ? SP_SV2_NOISE_MAX_PLAINTEXT
                               : remaining;
            if (aead_encrypt(n->send_key, n->send_nonce++, NULL, 0, frame + pos,
                             block, out + off) != 0) {
                free(out);
                return -1;
            }
            off += block + SP_SV2_NOISE_TAG;
            pos += block;
            remaining -= block;
        }
    }
    {
        int rc = write_full(n->fd, out, total);
        free(out);
        return rc;
    }
}
