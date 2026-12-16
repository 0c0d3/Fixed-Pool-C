#ifndef SP_LOG_H
#define SP_LOG_H

#include <pthread.h>
#include <stdio.h>

enum sp_log_level {
    SP_LOG_DEBUG = 0,
    SP_LOG_INFO = 1,
    SP_LOG_WARN = 2,
    SP_LOG_ERROR = 3
};

struct sp_logger {
    enum sp_log_level level;
    int json;
    pthread_mutex_t lock;
    FILE *out;
};

int sp_logger_init(struct sp_logger *lg, enum sp_log_level level, int json);
void sp_logger_destroy(struct sp_logger *lg);
void sp_log(struct sp_logger *lg, enum sp_log_level level, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
int sp_log_level_parse(const char *s, enum sp_log_level *out);
const char *sp_log_level_name(enum sp_log_level level);

/* Replace control bytes so untrusted strings cannot inject log lines. */
void sp_log_sanitize(char *s);

/* Replace every byte that is not part of a valid UTF-8 sequence with '?'.
 * json-c (unlike Go's encoding/json) accepts invalid UTF-8 inside strings and
 * re-emits it verbatim; PostgreSQL rejects such bytes in a UTF8 database. */
size_t sp_utf8_sanitize(char *s);

#define SP_LOGD(lg, ...) sp_log((lg), SP_LOG_DEBUG, __VA_ARGS__)
#define SP_LOGI(lg, ...) sp_log((lg), SP_LOG_INFO, __VA_ARGS__)
#define SP_LOGW(lg, ...) sp_log((lg), SP_LOG_WARN, __VA_ARGS__)
#define SP_LOGE(lg, ...) sp_log((lg), SP_LOG_ERROR, __VA_ARGS__)

#endif /* SP_LOG_H */
