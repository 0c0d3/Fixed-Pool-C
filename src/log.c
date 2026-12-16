#include "log.h"

#include <stdarg.h>
#include <string.h>
#include <time.h>

int sp_log_level_parse(const char *s, enum sp_log_level *out)
{
    if (s == NULL || out == NULL) {
        return -1;
    }
    if (strcmp(s, "debug") == 0) {
        *out = SP_LOG_DEBUG;
    } else if (strcmp(s, "info") == 0) {
        *out = SP_LOG_INFO;
    } else if (strcmp(s, "warn") == 0 || strcmp(s, "warning") == 0) {
        *out = SP_LOG_WARN;
    } else if (strcmp(s, "error") == 0) {
        *out = SP_LOG_ERROR;
    } else {
        return -1;
    }
    return 0;
}

const char *sp_log_level_name(enum sp_log_level level)
{
    switch (level) {
    case SP_LOG_DEBUG:
        return "debug";
    case SP_LOG_INFO:
        return "info";
    case SP_LOG_WARN:
        return "warn";
    case SP_LOG_ERROR:
        return "error";
    default:
        return "?";
    }
}

void sp_log_sanitize(char *s)
{
    if (s == NULL) {
        return;
    }
    for (; *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        if (c < 0x20 || c == 0x7f) {
            *s = '.';
        }
    }
}

size_t sp_utf8_sanitize(char *s)
{
    size_t r = 0;
    size_t w = 0;

    if (s == NULL) {
        return 0;
    }
    while (s[r] != '\0') {
        unsigned char c = (unsigned char)s[r];
        size_t len = 0;

        if (c < 0x80) {
            len = 1;
        } else if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            len = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            len = 4;
        }
        if (len > 1) {
            size_t k;
            int ok = 1;

            for (k = 1; k < len; k++) {
                if (((unsigned char)s[r + k] & 0xC0) != 0x80) {
                    ok = 0;
                    break;
                }
            }
            if (ok && len == 3) {
                unsigned char c1 = (unsigned char)s[r + 1];
                /* Reject overlongs, surrogates and > U+10FFFF. */
                if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 > 0x9F)) {
                    ok = 0;
                }
            } else if (ok && len == 4) {
                unsigned char c1 = (unsigned char)s[r + 1];
                if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 > 0x8F)) {
                    ok = 0;
                }
            }
            if (ok) {
                for (k = 0; k < len; k++) {
                    s[w++] = s[r++];
                }
                continue;
            }
        } else if (len == 1) {
            s[w++] = s[r++];
            continue;
        }
        s[w++] = '?';
        r++;
    }
    s[w] = '\0';
    return w;
}

int sp_logger_init(struct sp_logger *lg, enum sp_log_level level, int json)
{
    if (lg == NULL) {
        return -1;
    }
    memset(lg, 0, sizeof(*lg));
    lg->level = level;
    lg->json = json != 0;
    lg->out = stderr;
    if (pthread_mutex_init(&lg->lock, NULL) != 0) {
        return -1;
    }
    return 0;
}

void sp_logger_destroy(struct sp_logger *lg)
{
    if (lg == NULL) {
        return;
    }
    pthread_mutex_destroy(&lg->lock);
}

static void json_escape_into(const char *in, char *out, size_t out_cap)
{
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0' && o + 7 < out_cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c == '\n') {
            out[o++] = '\\';
            out[o++] = 'n';
        } else if (c == '\r') {
            out[o++] = '\\';
            out[o++] = 'r';
        } else if (c == '\t') {
            out[o++] = '\\';
            out[o++] = 't';
        } else if (c < 0x20) {
            int n = snprintf(out + o, out_cap - o, "\\u%04x", c);
            if (n < 0) {
                break;
            }
            o += (size_t)n;
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

void sp_log(struct sp_logger *lg, enum sp_log_level level, const char *fmt, ...)
{
    char msg[2048];
    char stamp[32];
    char esc[4096];
    time_t now;
    struct tm tm;
    va_list ap;

    if (lg == NULL || fmt == NULL || level < lg->level) {
        return;
    }

    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(msg)) {
        msg[sizeof(msg) - 1] = '\0';
    }

    now = time(NULL);
    if (gmtime_r(&now, &tm) == NULL) {
        stamp[0] = '\0';
    } else if (strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        stamp[0] = '\0';
    }

    pthread_mutex_lock(&lg->lock);
    if (lg->json) {
        json_escape_into(msg, esc, sizeof(esc));
        fprintf(lg->out, "{\"time\":\"%s\",\"level\":\"%s\",\"msg\":\"%s\"}\n",
                stamp, sp_log_level_name(level), esc);
    } else {
        sp_log_sanitize(msg);
        fprintf(lg->out, "%s %-5s %s\n", stamp, sp_log_level_name(level), msg);
    }
    fflush(lg->out);
    pthread_mutex_unlock(&lg->lock);
}
