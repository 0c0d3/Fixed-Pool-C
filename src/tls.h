#ifndef SP_TLS_H
#define SP_TLS_H

#include <stddef.h>
#include <sys/types.h>

#include "config.h"
#include "log.h"

struct sp_tls_ctx;

int sp_tls_init(struct sp_tls_ctx **out, const struct sp_tls_config *cfg,
                struct sp_logger *log, char *err, size_t errcap);
void sp_tls_destroy(struct sp_tls_ctx *ctx);

/* Wrap an accepted socket. Returns 0 and a session handle on success. */
int sp_tls_accept(struct sp_tls_ctx *ctx, int fd, void **session_out, char *err,
                  size_t errcap);
ssize_t sp_tls_read(void *session, void *buf, size_t len, char *err, size_t errcap);
ssize_t sp_tls_write(void *session, const void *buf, size_t len);
/* Decrypted bytes already buffered inside the SSL object (SSL_pending). */
int sp_tls_pending(void *session);
void sp_tls_session_close(void *session);

#endif /* SP_TLS_H */
