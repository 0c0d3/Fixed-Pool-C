#include "tls.h"

#include <errno.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct sp_tls_ctx {
    SSL_CTX *ctx;
    struct sp_logger *log;
};

static void tls_error(char *err, size_t errcap, const char *what)
{
    unsigned long e = ERR_get_error();
    char detail[256];

    detail[0] = '\0';
    if (e != 0) {
        ERR_error_string_n(e, detail, sizeof(detail));
    }
    snprintf(err, errcap, "%s%s%s", what, detail[0] != '\0' ? ": " : "", detail);
    ERR_clear_error();
}

int sp_tls_init(struct sp_tls_ctx **out, const struct sp_tls_config *cfg,
                struct sp_logger *log, char *err, size_t errcap)
{
    struct sp_tls_ctx *t;
    int minver = TLS1_2_VERSION;

    if (out == NULL || cfg == NULL) {
        return -1;
    }
    *out = NULL;
    t = calloc(1, sizeof(*t));
    if (t == NULL) {
        snprintf(err, errcap, "out of memory");
        return -1;
    }
    t->log = log;
    OPENSSL_init_ssl(0, NULL);
    t->ctx = SSL_CTX_new(TLS_server_method());
    if (t->ctx == NULL) {
        tls_error(err, errcap, "SSL_CTX_new");
        free(t);
        return -1;
    }
    SSL_CTX_set_options(t->ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 |
                                     SSL_OP_NO_TLSv1_1 | SSL_OP_NO_RENEGOTIATION);
    if (strcmp(cfg->min_version, "1.3") == 0) {
        minver = TLS1_3_VERSION;
    }
    SSL_CTX_set_min_proto_version(t->ctx, minver);
    if (SSL_CTX_use_certificate_chain_file(t->ctx, cfg->cert_file) != 1) {
        tls_error(err, errcap, "load certificate");
        SSL_CTX_free(t->ctx);
        free(t);
        return -1;
    }
    if (SSL_CTX_use_PrivateKey_file(t->ctx, cfg->key_file, SSL_FILETYPE_PEM) != 1) {
        tls_error(err, errcap, "load private key");
        SSL_CTX_free(t->ctx);
        free(t);
        return -1;
    }
    if (SSL_CTX_check_private_key(t->ctx) != 1) {
        tls_error(err, errcap, "certificate/key mismatch");
        SSL_CTX_free(t->ctx);
        free(t);
        return -1;
    }
    *out = t;
    return 0;
}

void sp_tls_destroy(struct sp_tls_ctx *ctx)
{
    if (ctx == NULL) {
        return;
    }
    SSL_CTX_free(ctx->ctx);
    free(ctx);
}

int sp_tls_accept(struct sp_tls_ctx *ctx, int fd, void **session_out, char *err,
                  size_t errcap)
{
    SSL *ssl;
    struct timespec start;
    int deadline_s = 10;

    if (ctx == NULL || session_out == NULL) {
        return -1;
    }
    ssl = SSL_new(ctx->ctx);
    if (ssl == NULL) {
        tls_error(err, errcap, "SSL_new");
        return -1;
    }
    SSL_set_fd(ssl, fd);
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int rc = SSL_accept(ssl);
        struct timespec now;
        if (rc == 1) {
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec > deadline_s) {
            snprintf(err, errcap, "TLS handshake deadline (%ds) exceeded", deadline_s);
            SSL_free(ssl);
            return -1;
        }
        {
            int e = SSL_get_error(ssl, rc);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                continue;
            }
            if (e == SSL_ERROR_SYSCALL && errno == EINTR) {
                continue;
            }
        }
        tls_error(err, errcap, "TLS handshake");
        SSL_free(ssl);
        return -1;
    }
    *session_out = ssl;
    return 0;
}

/* Returns >0 bytes, 0 on clean close, SP_TLS_WOULD_BLOCK (-2) when the
 * operation must be retried after poll, or -1 on a fatal error. */
ssize_t sp_tls_read(void *session, void *buf, size_t len, char *err, size_t errcap)
{
    SSL *ssl = session;
    int n;

    if (ssl == NULL || len == 0) {
        return 0;
    }
    if (len > 0x7fffffff) {
        len = 0x7fffffff;
    }
    n = SSL_read(ssl, buf, (int)len);
    if (n > 0) {
        return n;
    }
    {
        int e = SSL_get_error(ssl, n);
        if (e == SSL_ERROR_ZERO_RETURN) {
            return 0;
        }
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            return -2;
        }
        if (e == SSL_ERROR_SYSCALL && errno == EINTR) {
            return -2;
        }
        tls_error(err, errcap, "TLS read");
    }
    return -1;
}

ssize_t sp_tls_write(void *session, const void *buf, size_t len)
{
    SSL *ssl = session;
    int n;

    if (ssl == NULL) {
        return -1;
    }
    if (len > 0x7fffffff) {
        len = 0x7fffffff;
    }
    n = SSL_write(ssl, buf, (int)len);
    if (n > 0) {
        return n;
    }
    {
        int e = SSL_get_error(ssl, n);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            return -2;
        }
        if (e == SSL_ERROR_SYSCALL && errno == EINTR) {
            return -2;
        }
    }
    return -1;
}

void sp_tls_session_close(void *session)
{
    SSL *ssl = session;

    if (ssl == NULL) {
        return;
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
}

int sp_tls_pending(void *session)
{
    SSL *ssl = session;

    return ssl != NULL ? SSL_pending(ssl) : 0;
}
