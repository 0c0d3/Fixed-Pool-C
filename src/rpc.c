#include "rpc.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define RPC_MAX_HEADER 16384

static int tcp_connect(const char *host, uint16_t port, int timeout_ms, char *err,
                       size_t errcap)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char portstr[8];
    int fd = -1;
    int rc;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);

    rc = getaddrinfo(host, portstr, &hints, &res);
    if (rc != 0) {
        snprintf(err, errcap, "resolve %.180s: %.60s", host, gai_strerror(rc));
        return -1;
    }

    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        {
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags >= 0) {
                (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            }
        }
        rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) {
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr == 1) {
                int soerr = 0;
                socklen_t slen = sizeof(soerr);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 &&
                    soerr == 0) {
                    break;
                }
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(err, errcap, "connect %.180s:%u failed", host, (unsigned)port);
        return -1;
    }
    return fd;
}

static int wait_fd(int fd, short events, int timeout_ms)
{
    struct pollfd pfd = {.fd = fd, .events = events};
    int rc;

    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    if (rc <= 0) {
        return -1;
    }
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 &&
        (pfd.revents & events) == 0) {
        return -1;
    }
    return 0;
}

static int plain_write_all(int fd, const char *buf, size_t len, int timeout_ms)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n;
        if (wait_fd(fd, POLLOUT, timeout_ms) != 0) {
            return -1;
        }
        n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n == 0) {
            return -1;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static ssize_t plain_read(int fd, char *buf, size_t len, int timeout_ms)
{
    for (;;) {
        ssize_t n;
        if (wait_fd(fd, POLLIN, timeout_ms) != 0) {
            return -1;
        }
        n = recv(fd, buf, len, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        }
        return n;
    }
}

struct rpc_io {
    int fd;
    SSL *ssl;
    SSL_CTX *ctx;
};

static int io_write_all(struct rpc_io *io, const char *buf, size_t len, int timeout_ms)
{
    size_t off = 0;

    if (io->ssl == NULL) {
        return plain_write_all(io->fd, buf, len, timeout_ms);
    }
    while (off < len) {
        int n = SSL_write(io->ssl, buf + off, (int)(len - off));
        if (n <= 0) {
            int e = SSL_get_error(io->ssl, n);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                if (wait_fd(io->fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT,
                            timeout_ms) != 0) {
                    return -1;
                }
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static ssize_t io_read(struct rpc_io *io, char *buf, size_t len, int timeout_ms)
{
    if (io->ssl == NULL) {
        return plain_read(io->fd, buf, len, timeout_ms);
    }
    for (;;) {
        int n = SSL_read(io->ssl, buf, (int)len);
        if (n > 0) {
            return n;
        }
        {
            int e = SSL_get_error(io->ssl, n);
            if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
                if (wait_fd(io->fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT,
                            timeout_ms) != 0) {
                    return -1;
                }
                continue;
            }
            if (e == SSL_ERROR_ZERO_RETURN) {
                return 0;
            }
        }
        return -1;
    }
}

static int io_connect(struct rpc_io *io, const struct sp_rpc_client *c, char *err,
                      size_t errcap)
{
    io->fd = tcp_connect(c->host, c->port, c->timeout_ms, err, errcap);
    if (io->fd < 0) {
        return -1;
    }
    if (!c->use_tls) {
        return 0;
    }

    io->ctx = SSL_CTX_new(TLS_client_method());
    if (io->ctx == NULL) {
        snprintf(err, errcap, "TLS context init failed");
        return -1;
    }
    SSL_CTX_set_min_proto_version(io->ctx, TLS1_2_VERSION);
    if (c->verify_tls) {
        SSL_CTX_set_verify(io->ctx, SSL_VERIFY_PEER, NULL);
        if (SSL_CTX_set_default_verify_paths(io->ctx) != 1) {
            snprintf(err, errcap, "TLS CA load failed");
            return -1;
        }
    } else {
        if (c->log != NULL) {
            SP_LOGW(c->log, "RPC TLS verification DISABLED for %s:%u (tls_verify: false)",
                    c->host, (unsigned)c->port);
        }
        SSL_CTX_set_verify(io->ctx, SSL_VERIFY_NONE, NULL);
    }
    io->ssl = SSL_new(io->ctx);
    if (io->ssl == NULL) {
        snprintf(err, errcap, "TLS session init failed");
        return -1;
    }
    if (c->verify_tls) {
        (void)SSL_set1_host(io->ssl, c->host);
    }
    (void)SSL_set_tlsext_host_name(io->ssl, c->host);
    SSL_set_fd(io->ssl, io->fd);
    for (;;) {
        int rc = SSL_connect(io->ssl);
        if (rc == 1) {
            break;
        }
        int e = SSL_get_error(io->ssl, rc);
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
            if (wait_fd(io->fd, e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT,
                        c->timeout_ms) != 0) {
                snprintf(err, errcap, "TLS handshake timeout");
                return -1;
            }
            continue;
        }
        snprintf(err, errcap, "TLS handshake failed");
        return -1;
    }
    return 0;
}

static void io_close(struct rpc_io *io)
{
    if (io->ssl != NULL) {
        SSL_shutdown(io->ssl);
        SSL_free(io->ssl);
    }
    if (io->ctx != NULL) {
        SSL_CTX_free(io->ctx);
    }
    if (io->fd >= 0) {
        close(io->fd);
    }
    memset(io, 0, sizeof(*io));
    io->fd = -1;
}

int sp_rpc_init(struct sp_rpc_client *c, const struct sp_node *node,
                struct sp_logger *log, char *err, size_t errcap)
{
    const char *host;

    if (c == NULL || node == NULL) {
        return -1;
    }
    memset(c, 0, sizeof(*c));
    c->log = log;
    c->port = node->port;
    c->timeout_ms = 20000;
    host = node->host;
    if (strncmp(host, "https://", 8) == 0) {
        c->use_tls = 1;
        host += 8;
    } else if (strncmp(host, "http://", 7) == 0) {
        host += 7;
    }
    snprintf(c->host, sizeof(c->host), "%s", host);
    snprintf(c->user, sizeof(c->user), "%s", node->user);
    snprintf(c->password, sizeof(c->password), "%s", node->password);
    c->verify_tls = node->tls_verify;
    if (c->host[0] == '\0') {
        snprintf(err, errcap, "node host is empty");
        return -1;
    }
    return 0;
}

static char *http_request(const struct sp_rpc_client *c, const char *body,
                          size_t *out_len, char *err, size_t errcap)
{
    char auth[512];
    char auth_b64[516];
    char *req = NULL;
    size_t req_cap = strlen(body) + 1024;
    int n;
    int auth_len;

    auth_len = snprintf(auth, sizeof(auth), "%s:%s", c->user, c->password);
    if (auth_len < 0 || (size_t)auth_len >= sizeof(auth)) {
        snprintf(err, errcap, "credentials too long");
        return NULL;
    }
    n = EVP_EncodeBlock((unsigned char *)auth_b64, (const unsigned char *)auth,
                        auth_len);
    if (n < 0 || (size_t)n >= sizeof(auth_b64)) {
        snprintf(err, errcap, "credential encoding failed");
        return NULL;
    }
    auth_b64[n] = '\0';

    req = malloc(req_cap);
    if (req == NULL) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    n = snprintf(req, req_cap,
                 "POST / HTTP/1.1\r\n"
                 "Host: %s:%u\r\n"
                 "Authorization: Basic %s\r\n"
                 "User-Agent: spiral-pool-c/0.1\r\n"
                 "Content-Type: application/json\r\n"
                 "Content-Length: %zu\r\n"
                 "Connection: close\r\n"
                 "\r\n"
                 "%s",
                 c->host, (unsigned)c->port, auth_b64, strlen(body), body);
    if (n < 0 || (size_t)n >= req_cap) {
        free(req);
        snprintf(err, errcap, "request too large");
        return NULL;
    }
    *out_len = (size_t)n;
    return req;
}

static int parse_http_response(char *raw, size_t raw_len, char **body_out,
                               size_t *body_len_out, long *status_out, char *err,
                               size_t errcap)
{
    char *hdr_end;
    size_t header_len;
    long status = 0;
    char *cl;
    size_t body_len;

    raw[raw_len < SP_RPC_MAX_RESPONSE ? raw_len : SP_RPC_MAX_RESPONSE - 1] = '\0';
    if (sscanf(raw, "HTTP/%*d.%*d %ld", &status) != 1) {
        snprintf(err, errcap, "invalid HTTP response");
        return -1;
    }
    hdr_end = strstr(raw, "\r\n\r\n");
    if (hdr_end == NULL) {
        snprintf(err, errcap, "incomplete HTTP response");
        return -1;
    }
    header_len = (size_t)(hdr_end - raw) + 4;
    body_len = raw_len - header_len;

    cl = strcasestr(raw, "\r\nContent-Length:");
    if (cl != NULL && cl < hdr_end) {
        long want = strtol(cl + strlen("\r\nContent-Length:"), NULL, 10);
        if (want >= 0 && (size_t)want <= body_len) {
            body_len = (size_t)want;
        }
    }
    *body_out = hdr_end + 4;
    *body_len_out = body_len;
    *status_out = status;
    return 0;
}

/* Never echo RPC credentials, even if a daemon error message contains them. */
static void redact_into(const struct sp_rpc_client *c, char *msg)
{
    const char *tokens[2] = {c->password, c->user};

    for (int k = 0; k < 2; k++) {
        const char *tok = tokens[k];
        size_t tlen = tok != NULL ? strlen(tok) : 0;
        char *p = msg;

        if (tlen == 0) {
            continue;
        }
        while ((p = strstr(p, tok)) != NULL) {
            memset(p, '*', tlen);
            p += tlen;
        }
    }
}

static void format_daemon_error(const struct sp_rpc_client *c, long status,
                                struct json_object *parsed, const char *body,
                                size_t body_len, char *err, size_t errcap)
{
    if (parsed != NULL) {
        struct json_object *jerr = json_object_object_get(parsed, "error");
        if (jerr != NULL && !json_object_is_type(jerr, json_type_null)) {
            struct json_object *code = json_object_object_get(jerr, "code");
            struct json_object *msg = json_object_object_get(jerr, "message");
            snprintf(err, errcap, "HTTP %ld: RPC error %s: %s", status,
                     code != NULL ? json_object_to_json_string(code) : "?",
                     msg != NULL ? json_object_get_string(msg) : "?");
            redact_into(c, err);
            return;
        }
    }
    {
        char snippet[201];
        size_t n = body_len < 200 ? body_len : 200;
        for (size_t i = 0; i < n; i++) {
            unsigned char ch = (unsigned char)body[i];
            snippet[i] = (ch >= 32 && ch < 127) ? (char)ch : '.';
        }
        snippet[n] = '\0';
        snprintf(err, errcap, "HTTP %ld: %.160s", status, snippet);
        redact_into(c, err);
    }
}

static struct json_object *rpc_call_once(struct sp_rpc_client *c, const char *method,
                                         const char *params_json, char *err,
                                         size_t errcap)
{
    char *body = NULL;
    size_t body_cap;
    char *req = NULL;
    size_t req_len = 0;
    char *resp = NULL;
    size_t resp_len = 0;
    size_t resp_cap = 65536;
    struct rpc_io io;
    int n;
    struct json_object *parsed = NULL;
    struct json_object *result = NULL;

    memset(&io, 0, sizeof(io));
    io.fd = -1;

    /* Heap-sized: submitblock params carry a whole block in hex (several MB),
     * which a fixed 64 KiB buffer truncated, making large blocks unsubmitable. */
    n = snprintf(NULL, 0,
                 "{\"jsonrpc\":\"1.0\",\"id\":\"spiral-c\",\"method\":\"%s\",\"params\":%s}",
                 method, params_json != NULL ? params_json : "[]");
    if (n < 0) {
        snprintf(err, errcap, "RPC request too large");
        return NULL;
    }
    body_cap = (size_t)n + 1;
    body = malloc(body_cap);
    if (body == NULL) {
        snprintf(err, errcap, "out of memory");
        return NULL;
    }
    snprintf(body, body_cap,
             "{\"jsonrpc\":\"1.0\",\"id\":\"spiral-c\",\"method\":\"%s\",\"params\":%s}",
             method, params_json != NULL ? params_json : "[]");

    req = http_request(c, body, &req_len, err, errcap);
    free(body);
    if (req == NULL) {
        return NULL;
    }
    resp = malloc(resp_cap);
    if (resp == NULL) {
        free(req);
        snprintf(err, errcap, "out of memory");
        return NULL;
    }

    if (io_connect(&io, c, err, errcap) != 0) {
        goto done;
    }
    if (io_write_all(&io, req, req_len, c->timeout_ms) != 0) {
        snprintf(err, errcap, "RPC send failed");
        goto done;
    }
    for (;;) {
        ssize_t r;
        if (resp_len + 1 >= resp_cap) {
            char *nr;
            if (resp_cap >= SP_RPC_MAX_RESPONSE) {
                snprintf(err, errcap, "RPC response exceeds %u bytes",
                         SP_RPC_MAX_RESPONSE);
                goto done;
            }
            resp_cap *= 2;
            nr = realloc(resp, resp_cap);
            if (nr == NULL) {
                snprintf(err, errcap, "out of memory");
                goto done;
            }
            resp = nr;
        }
        r = io_read(&io, resp + resp_len, resp_cap - resp_len - 1, c->timeout_ms);
        if (r < 0) {
            snprintf(err, errcap, "RPC read failed");
            goto done;
        }
        if (r == 0) {
            break;
        }
        resp_len += (size_t)r;
    }

    {
        char *body_ptr = NULL;
        size_t body_len = 0;
        long status = 0;
        if (parse_http_response(resp, resp_len, &body_ptr, &body_len, &status, err,
                                errcap) != 0) {
            goto done;
        }
        if (body_len > 0) {
            parsed = json_tokener_parse(body_ptr);
        }
        if (status != 200) {
            format_daemon_error(c, status, parsed, body_ptr, body_len, err, errcap);
            goto done;
        }
        if (parsed == NULL) {
            snprintf(err, errcap, "invalid JSON in RPC response");
            goto done;
        }
    }
    {
        struct json_object *jerr = json_object_object_get(parsed, "error");
        if (jerr != NULL && !json_object_is_type(jerr, json_type_null)) {
            format_daemon_error(c, 200, parsed, "", 0, err, errcap);
            goto done;
        }
        {
            struct json_object *res = json_object_object_get(parsed, "result");
            if (res != NULL) {
                result = json_object_get(res);
            }
        }
    }

done:
    if (parsed != NULL) {
        json_object_put(parsed);
    }
    io_close(&io);
    free(resp);
    free(req);
    return result;
}

struct json_object *sp_rpc_call(struct sp_rpc_client *c, const char *method,
                                const char *params_json, char *err, size_t errcap)
{
    struct json_object *res = NULL;
    char last_err[256];

    if (err == NULL || errcap == 0) {
        return NULL;
    }
    err[0] = '\0';
    last_err[0] = '\0';
    for (int attempt = 0; attempt < 3; attempt++) {
        res = rpc_call_once(c, method, params_json, last_err, sizeof(last_err));
        if (res != NULL) {
            return res;
        }
        if (last_err[0] == '\0') {
            return NULL; /* result:null */
        }
        /* Don't retry JSON-RPC level errors, only transport errors. The
         * message is formatted as "HTTP <code>: RPC error ...", so search
         * anywhere in the string, not just at the start. */
        if (strstr(last_err, "RPC error") != NULL ||
            strcmp(last_err, "invalid JSON in RPC response") == 0) {
            snprintf(err, errcap, "%s", last_err);
            return NULL;
        }
        if (attempt < 2) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 200000000};
            nanosleep(&ts, NULL);
        }
    }
    snprintf(err, errcap, "%s", last_err);
    return NULL;
}
