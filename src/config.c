#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <yaml.h>

#include "explorer.h"
#include "job.h"

#define CFG_MAX_FILE (4u * 1024u * 1024u)
#define CFG_MAX_DEPTH 32
#define CFG_MAX_NODES 200000

enum yaml_kind { Y_MAP, Y_SEQ, Y_SCALAR };

struct yaml_node {
    enum yaml_kind kind;
    char *scalar;
    char *key;
    int line;
    struct yaml_node *children;
    struct yaml_node *next;
};

struct cfg_ctx {
    char *err;
    size_t errcap;
};

static void set_err(struct cfg_ctx *c, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void set_err(struct cfg_ctx *c, const char *fmt, ...)
{
    va_list ap;

    if (c == NULL || c->err == NULL || c->errcap == 0) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(c->err, c->errcap, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ */
/* YAML DOM                                                            */
/* ------------------------------------------------------------------ */

static void node_free(struct yaml_node *n)
{
    while (n != NULL) {
        struct yaml_node *next = n->next;
        node_free(n->children);
        free(n->scalar);
        free(n->key);
        free(n);
        n = next;
    }
}

static struct yaml_node *node_new(enum yaml_kind kind, int line)
{
    struct yaml_node *n = calloc(1, sizeof(*n));

    if (n != NULL) {
        n->kind = kind;
        n->line = line;
    }
    return n;
}

static int node_has_key(const struct yaml_node *map, const char *key)
{
    for (const struct yaml_node *ch = map->children; ch != NULL; ch = ch->next) {
        if (ch->key != NULL && strcmp(ch->key, key) == 0) {
            return 1;
        }
    }
    return 0;
}

static char *dup_scalar(const yaml_event_t *ev)
{
    size_t len = ev->data.scalar.length;
    char *s;

    if (len > CFG_MAX_FILE) {
        return NULL;
    }
    s = malloc(len + 1);
    if (s == NULL) {
        return NULL;
    }
    if (len != 0) {
        memcpy(s, ev->data.scalar.value, len);
    }
    s[len] = '\0';
    return s;
}

static int next_event(yaml_parser_t *p, yaml_event_t *ev, struct cfg_ctx *c)
{
    if (!yaml_parser_parse(p, ev)) {
        set_err(c, "YAML: %s (line %zu)", p->problem != NULL ? p->problem : "parse error",
                p->problem_mark.line + 1);
        return -1;
    }
    return 0;
}

static struct yaml_node *build_node(yaml_parser_t *p, yaml_event_t *ev, int depth,
                                    size_t *count, struct cfg_ctx *c);

static struct yaml_node *build_children(yaml_parser_t *p, yaml_event_t *ev, int depth,
                                        size_t *count, struct cfg_ctx *c, int map_mode)
{
    struct yaml_node *head = NULL;
    struct yaml_node **tail = &head;

    for (;;) {
        struct yaml_node *child;
        char *key = NULL;
        int key_line = 0;

        if (next_event(p, ev, c) != 0) {
            node_free(head);
            return NULL;
        }
        if (map_mode) {
            if (ev->type == YAML_MAPPING_END_EVENT) {
                yaml_event_delete(ev);
                return head;
            }
            if (ev->type != YAML_SCALAR_EVENT) {
                set_err(c, "YAML: mapping key must be a scalar (line %zu)",
                        ev->start_mark.line + 1);
                yaml_event_delete(ev);
                node_free(head);
                return NULL;
            }
            key = dup_scalar(ev);
            key_line = (int)ev->start_mark.line + 1;
            yaml_event_delete(ev);
            if (key == NULL) {
                set_err(c, "YAML: out of memory");
                node_free(head);
                return NULL;
            }
            struct yaml_node fake_map = {.kind = Y_MAP, .children = head};
            if (node_has_key(&fake_map, key)) {
                set_err(c, "YAML: duplicate key '%s' (line %d)", key, key_line);
                free(key);
                node_free(head);
                return NULL;
            }
            if (next_event(p, ev, c) != 0) {
                free(key);
                node_free(head);
                return NULL;
            }
        } else if (ev->type == YAML_SEQUENCE_END_EVENT) {
            yaml_event_delete(ev);
            return head;
        }

        child = build_node(p, ev, depth + 1, count, c);
        if (child == NULL) {
            free(key);
            node_free(head);
            return NULL;
        }
        child->key = key;
        *tail = child;
        tail = &child->next;
        if (map_mode) {
            /* key line is stored on the child for error messages */
            child->line = key_line;
        }
    }
}

static struct yaml_node *build_node(yaml_parser_t *p, yaml_event_t *ev, int depth,
                                    size_t *count, struct cfg_ctx *c)
{
    struct yaml_node *n;

    if (depth > CFG_MAX_DEPTH) {
        set_err(c, "YAML: nesting too deep (max %d)", CFG_MAX_DEPTH);
        yaml_event_delete(ev);
        return NULL;
    }
    if (++(*count) > CFG_MAX_NODES) {
        set_err(c, "YAML: too many nodes (max %d)", CFG_MAX_NODES);
        yaml_event_delete(ev);
        return NULL;
    }

    switch (ev->type) {
    case YAML_SCALAR_EVENT: {
        char *s = dup_scalar(ev);
        yaml_event_delete(ev);
        if (s == NULL) {
            set_err(c, "YAML: out of memory");
            return NULL;
        }
        n = node_new(Y_SCALAR, 0);
        if (n == NULL) {
            free(s);
            set_err(c, "YAML: out of memory");
            return NULL;
        }
        n->scalar = s;
        return n;
    }
    case YAML_MAPPING_START_EVENT: {
        int line = (int)ev->start_mark.line + 1;
        yaml_event_delete(ev);
        n = node_new(Y_MAP, line);
        if (n == NULL) {
            set_err(c, "YAML: out of memory");
            return NULL;
        }
        n->children = build_children(p, ev, depth, count, c, 1);
        if (n->children == NULL && c->err != NULL && c->err[0] != '\0') {
            node_free(n);
            return NULL;
        }
        return n;
    }
    case YAML_SEQUENCE_START_EVENT: {
        int line = (int)ev->start_mark.line + 1;
        yaml_event_delete(ev);
        n = node_new(Y_SEQ, line);
        if (n == NULL) {
            set_err(c, "YAML: out of memory");
            return NULL;
        }
        n->children = build_children(p, ev, depth, count, c, 0);
        if (n->children == NULL && c->err != NULL && c->err[0] != '\0') {
            node_free(n);
            return NULL;
        }
        return n;
    }
    case YAML_ALIAS_EVENT:
        set_err(c, "YAML: anchors/aliases are not supported (line %zu)",
                ev->start_mark.line + 1);
        yaml_event_delete(ev);
        return NULL;
    default:
        set_err(c, "YAML: unexpected event type %d (line %zu)", (int)ev->type,
                ev->start_mark.line + 1);
        yaml_event_delete(ev);
        return NULL;
    }
}

static struct yaml_node *yaml_load_file(const char *path, struct cfg_ctx *c)
{
    FILE *f;
    char *buf;
    size_t len = 0;
    size_t cap = 65536;
    struct yaml_node *root = NULL;
    yaml_parser_t parser;
    yaml_event_t ev;
    size_t count = 0;
    int parser_ok = 0;
    int have_ev = 0;

    f = fopen(path, "rb");
    if (f == NULL) {
        set_err(c, "cannot open config '%s': %s", path, strerror(errno));
        return NULL;
    }
    buf = malloc(cap);
    if (buf == NULL) {
        fclose(f);
        set_err(c, "out of memory reading config");
        return NULL;
    }
    for (;;) {
        size_t n;
        if (len == cap) {
            char *nb;
            if (cap > CFG_MAX_FILE) {
                set_err(c, "config file exceeds %u bytes", CFG_MAX_FILE);
                free(buf);
                fclose(f);
                return NULL;
            }
            cap *= 2;
            nb = realloc(buf, cap);
            if (nb == NULL) {
                set_err(c, "out of memory reading config");
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
        }
        n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (len > CFG_MAX_FILE) {
            set_err(c, "config file exceeds %u bytes", CFG_MAX_FILE);
            free(buf);
            fclose(f);
            return NULL;
        }
        if (n == 0) {
            if (ferror(f)) {
                set_err(c, "error reading config '%s'", path);
                free(buf);
                fclose(f);
                return NULL;
            }
            break;
        }
    }
    fclose(f);

    if (!yaml_parser_initialize(&parser)) {
        set_err(c, "cannot initialize YAML parser");
        free(buf);
        return NULL;
    }
    parser_ok = 1;
    yaml_parser_set_input_string(&parser, (const unsigned char *)buf, len);

    if (next_event(&parser, &ev, c) != 0) {
        goto done;
    }
    have_ev = 1;
    if (ev.type != YAML_STREAM_START_EVENT) {
        set_err(c, "YAML: expected stream start");
        goto done;
    }
    yaml_event_delete(&ev);
    have_ev = 0;
    if (next_event(&parser, &ev, c) != 0) {
        goto done;
    }
    have_ev = 1;
    if (ev.type != YAML_DOCUMENT_START_EVENT) {
        set_err(c, "YAML: expected document start");
        goto done;
    }
    yaml_event_delete(&ev);
    have_ev = 0;
    if (next_event(&parser, &ev, c) != 0) {
        goto done;
    }
    have_ev = 1;
    root = build_node(&parser, &ev, 0, &count, c);
    have_ev = 0;

done:
    if (have_ev) {
        yaml_event_delete(&ev);
    }
    yaml_parser_delete(&parser);
    (void)parser_ok;
    free(buf);
    return root;
}

/* ------------------------------------------------------------------ */
/* DOM helpers                                                         */
/* ------------------------------------------------------------------ */

static struct yaml_node *map_get(const struct yaml_node *map, const char *key)
{
    if (map == NULL || map->kind != Y_MAP) {
        return NULL;
    }
    for (struct yaml_node *ch = map->children; ch != NULL; ch = ch->next) {
        if (ch->key != NULL && strcmp(ch->key, key) == 0) {
            return ch;
        }
    }
    return NULL;
}

static struct yaml_node *seq_at(const struct yaml_node *seq, size_t idx)
{
    struct yaml_node *ch;

    if (seq == NULL || seq->kind != Y_SEQ) {
        return NULL;
    }
    ch = seq->children;
    while (ch != NULL && idx > 0) {
        ch = ch->next;
        idx--;
    }
    return ch;
}

static size_t seq_len(const struct yaml_node *seq)
{
    size_t n = 0;

    if (seq == NULL || seq->kind != Y_SEQ) {
        return 0;
    }
    for (struct yaml_node *ch = seq->children; ch != NULL; ch = ch->next) {
        n++;
    }
    return n;
}

static int get_str_opt(const struct yaml_node *map, const char *key, char *out,
                       size_t cap, struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);

    if (n == NULL) {
        return 0;
    }
    if (n->kind != Y_SCALAR) {
        set_err(c, "'%s' must be a scalar (line %d)", key, n->line);
        return -1;
    }
    if (strlen(n->scalar) >= cap) {
        set_err(c, "'%s' too long (max %zu chars, line %d)", key, cap - 1, n->line);
        return -1;
    }
    snprintf(out, cap, "%s", n->scalar);
    return 1;
}

static int get_str_req(const struct yaml_node *map, const char *key, char *out,
                       size_t cap, struct cfg_ctx *c)
{
    int r = get_str_opt(map, key, out, cap, c);

    if (r == 0) {
        set_err(c, "missing required key '%s'", key);
        return -1;
    }
    return r < 0 ? -1 : 0;
}

/* Read the first present key among aliases (earlier names win). Used for keys
 * that Spiral spells in camelCase and this port historically spelled in
 * lowercase (sslMode/sslmode, sslRootCert/sslrootcert). */
static int get_str_alias(const struct yaml_node *map, const char *const *keys,
                         size_t nkeys, char *out, size_t cap, struct cfg_ctx *c)
{
    for (size_t i = 0; i < nkeys; i++) {
        if (map_get(map, keys[i]) != NULL) {
            return get_str_opt(map, keys[i], out, cap, c);
        }
    }
    return 0;
}

static int parse_ll(const char *s, long long *out)
{
    char *end = NULL;
    long long v;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    errno = 0;
    v = strtoll(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return -1;
    }
    *out = v;
    return 0;
}

static int get_int_opt(const struct yaml_node *map, const char *key, long long min,
                       long long max, long long def, long long *out, struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);
    long long v;

    if (n == NULL) {
        *out = def;
        return 0;
    }
    if (n->kind != Y_SCALAR || parse_ll(n->scalar, &v) != 0) {
        set_err(c, "'%s' must be an integer (line %d)", key, n->line);
        return -1;
    }
    if (v < min || v > max) {
        set_err(c, "'%s' out of range [%lld, %lld] (line %d)", key, min, max, n->line);
        return -1;
    }
    *out = v;
    return 0;
}

static int get_bool_opt(const struct yaml_node *map, const char *key, int def, int *out,
                        struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);

    if (n == NULL) {
        *out = def;
        return 0;
    }
    if (n->kind != Y_SCALAR) {
        set_err(c, "'%s' must be a boolean (line %d)", key, n->line);
        return -1;
    }
    if (strcasecmp(n->scalar, "true") == 0 || strcasecmp(n->scalar, "yes") == 0 ||
        strcasecmp(n->scalar, "on") == 0 || strcmp(n->scalar, "1") == 0) {
        *out = 1;
    } else if (strcasecmp(n->scalar, "false") == 0 || strcasecmp(n->scalar, "no") == 0 ||
               strcasecmp(n->scalar, "off") == 0 || strcmp(n->scalar, "0") == 0) {
        *out = 0;
    } else {
        set_err(c, "'%s' must be true/false (line %d)", key, n->line);
        return -1;
    }
    return 0;
}

static int get_double_opt(const struct yaml_node *map, const char *key, double min,
                          double max, double def, double *out, struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);
    char *end = NULL;
    double v;

    if (n == NULL) {
        *out = def;
        return 0;
    }
    if (n->kind != Y_SCALAR || n->scalar[0] == '\0') {
        set_err(c, "'%s' must be a number (line %d)", key, n->line);
        return -1;
    }
    errno = 0;
    v = strtod(n->scalar, &end);
    if (errno != 0 || end == n->scalar || *end != '\0' || !isfinite(v)) {
        set_err(c, "'%s' must be a finite number (line %d)", key, n->line);
        return -1;
    }
    if (v < min || v > max) {
        set_err(c, "'%s' out of range [%g, %g] (line %d)", key, min, max, n->line);
        return -1;
    }
    *out = v;
    return 0;
}

static int get_duration_opt(const struct yaml_node *map, const char *key, int min,
                            int max, int def, int *out, struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);
    int v;

    if (n == NULL) {
        *out = def;
        return 0;
    }
    if (n->kind != Y_SCALAR || sp_parse_duration(n->scalar, &v) != 0) {
        set_err(c, "'%s' must be a duration like 60s/5m/1h (line %d)", key, n->line);
        return -1;
    }
    if (v < min || v > max) {
        set_err(c, "'%s' out of range [%d, %d] seconds (line %d)", key, min, max, n->line);
        return -1;
    }
    *out = v;
    return 0;
}

static int get_u32_hex(const struct yaml_node *map, const char *key, uint32_t *out,
                       struct cfg_ctx *c)
{
    struct yaml_node *n = map_get(map, key);
    const char *s;
    char *end = NULL;
    unsigned long v;

    if (n == NULL) {
        set_err(c, "missing required key '%s'", key);
        return -1;
    }
    if (n->kind != Y_SCALAR) {
        set_err(c, "'%s' must be a hex scalar (line %d)", key, n->line);
        return -1;
    }
    s = n->scalar;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    if (*s == '\0' || strlen(s) > 8) {
        set_err(c, "'%s' must be 1..8 hex digits (line %d)", key, n->line);
        return -1;
    }
    errno = 0;
    v = strtoul(s, &end, 16);
    if (errno != 0 || end == s || *end != '\0' || v > 0xffffffffUL) {
        set_err(c, "'%s' is not a valid 32-bit hex value (line %d)", key, n->line);
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

int sp_parse_duration(const char *s, int *out_seconds)
{
    char *end = NULL;
    double v;
    double mult = 1.0;

    if (s == NULL || out_seconds == NULL || *s == '\0') {
        return -1;
    }
    errno = 0;
    v = strtod(s, &end);
    if (errno != 0 || end == s || !isfinite(v) || v < 0) {
        return -1;
    }
    if (*end == '\0') {
        mult = 1.0;
    } else if (strcmp(end, "ms") == 0) {
        mult = 0.001;
    } else if (strcmp(end, "s") == 0) {
        mult = 1.0;
    } else if (strcmp(end, "m") == 0) {
        mult = 60.0;
    } else if (strcmp(end, "h") == 0) {
        mult = 3600.0;
    } else if (strcmp(end, "d") == 0) {
        mult = 86400.0;
    } else {
        return -1;
    }
    v *= mult;
    if (v > 2147483647.0) {
        return -1;
    }
    *out_seconds = (int)v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Config parsing                                                      */
/* ------------------------------------------------------------------ */

void sp_config_init(struct sp_config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->version = 1;
    cfg->global.log_level = SP_LOG_INFO;
    cfg->global.log_format_json = 0;
    cfg->global.api_enabled = 0;
    cfg->global.api_port = 8090;
    snprintf(cfg->global.api_bind, sizeof(cfg->global.api_bind), "127.0.0.1");
    cfg->db.enabled = 0;
    cfg->db.port = 5432;
    cfg->db.max_connections = 4;
    cfg->db.async = 1;
    cfg->db.queue_size = 1024;
    cfg->db.batch_size = 128;
    cfg->db.batch_ms = 20;
    /* Spiral's Go default (ConnectionString): "require", not "verify-full". */
    snprintf(cfg->db.sslmode, sizeof(cfg->db.sslmode), "require");
    cfg->db.statement_timeout_ms = 5000;
}

void sp_config_test_defaults(struct sp_config *cfg)
{
    struct sp_coin *c;
    struct sp_test_template *t;

    sp_config_init(cfg);
    cfg->coin_count = 1;
    c = &cfg->coins[0];
    snprintf(c->symbol, sizeof(c->symbol), "XEC");
    snprintf(c->pool_id, sizeof(c->pool_id), "xec_test");
    c->enabled = 1;
    c->stratum_port = 0;
    c->initial_difficulty = 1e-9;
    c->allow_miner_override = 1;
    c->vardiff_min = 1e-12;
    c->vardiff_max = 1e18;
    c->extranonce2_size = 8;
    c->max_connections = 64;
    c->conn_timeout_s = 600;
    c->rate_limit = 100;
    c->io_threads = 1;
    c->job_rebroadcast_s = 30;
    c->version_mask = 0x1fffe000u;
    t = &c->test_template;
    t->enabled = 1;
    snprintf(t->job_id, sizeof(t->job_id), "job-0001");
    snprintf(t->prevhash, sizeof(t->prevhash),
             "0000000000000000000000000000000000000000000000000000000000000001");
    snprintf(t->coinb1, sizeof(t->coinb1),
             "01000000010000000000000000000000000000000000000000000000000000000000000000"
             "ffffffff1c03ccbbaa0a53706972616c506f6f6c0c");
    snprintf(t->coinb2, sizeof(t->coinb2),
             "ffffffff01e8030000000000001976a9140000000000000000000000000000000000000000"
             "88ac00000000");
    snprintf(t->merkle[0], sizeof(t->merkle[0]),
             "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20");
    t->merkle_count = 1;
    t->version = 0x20000000u;
    t->nbits = 0x207fffffu;
    t->ntime = 0x65b00000u;
}

static int parse_global(const struct yaml_node *root, struct sp_config *cfg,
                        struct cfg_ctx *c){
    struct yaml_node *g = map_get(root, "global");
    char tmp[SP_MAX_HOST];

    if (g == NULL) {
        return 0;
    }
    if (g->kind != Y_MAP) {
        set_err(c, "'global' must be a mapping (line %d)", g->line);
        return -1;
    }
    if (get_str_opt(g, "log_level", tmp, sizeof(tmp), c) > 0) {
        if (sp_log_level_parse(tmp, &cfg->global.log_level) != 0) {
            set_err(c, "invalid global.log_level '%s'", tmp);
            return -1;
        }
    }
    if (get_str_opt(g, "log_format", tmp, sizeof(tmp), c) > 0) {
        if (strcmp(tmp, "json") == 0) {
            cfg->global.log_format_json = 1;
        } else if (strcmp(tmp, "text") == 0) {
            cfg->global.log_format_json = 0;
        } else {
            set_err(c, "invalid global.log_format '%s' (json|text)", tmp);
            return -1;
        }
    }
    {
        long long v;
        if (get_int_opt(g, "api_port", 0, 65535, cfg->global.api_port, &v, c) != 0) {
            return -1;
        }
        cfg->global.api_port = (uint16_t)v;
    }
    if (get_bool_opt(g, "api_enabled", cfg->global.api_enabled, &cfg->global.api_enabled, c) != 0) {
        return -1;
    }
    if (get_str_opt(g, "api_bind_address", cfg->global.api_bind,
                    sizeof(cfg->global.api_bind), c) < 0) {
        return -1;
    }
    if (get_str_opt(g, "api_token", cfg->global.api_token,
                    sizeof(cfg->global.api_token), c) < 0) {
        return -1;
    }
    if (get_str_opt(g, "api_cors_origin", cfg->global.api_cors_origin,
                    sizeof(cfg->global.api_cors_origin), c) < 0) {
        return -1;
    }
    if (get_str_opt(g, "dashboard_dir", cfg->global.dashboard_dir,
                    sizeof(cfg->global.dashboard_dir), c) < 0) {
        return -1;
    }
    if (get_str_opt(g, "stratum_v2_key_dir", cfg->global.stratum_v2_key_dir,
                    sizeof(cfg->global.stratum_v2_key_dir), c) < 0) {
        return -1;
    }
    if (get_str_opt(g, "blockSpoolDir", cfg->global.block_spool_dir,
                    sizeof(cfg->global.block_spool_dir), c) < 0) {
        return -1;
    }
    return 0;
}

static int parse_database(const struct yaml_node *root, struct sp_config *cfg,
                          struct cfg_ctx *c)
{
    static const char *const sslmode_keys[] = {"sslMode", "sslmode"};
    static const char *const sslrootcert_keys[] = {"sslRootCert", "sslrootcert"};
    struct yaml_node *d = map_get(root, "database");
    long long v;

    if (d == NULL) {
        return 0;
    }
    if (d->kind != Y_MAP) {
        set_err(c, "'database' must be a mapping (line %d)", d->line);
        return -1;
    }
    if (get_str_opt(d, "host", cfg->db.host, sizeof(cfg->db.host), c) < 0 ||
        get_str_opt(d, "user", cfg->db.user, sizeof(cfg->db.user), c) < 0 ||
        get_str_opt(d, "password", cfg->db.password, sizeof(cfg->db.password), c) < 0 ||
        get_str_opt(d, "database", cfg->db.database, sizeof(cfg->db.database), c) < 0) {
        return -1;
    }

    /* `enabled` is a C extension: Spiral's config has no such key. When it is
     * absent the database is enabled as soon as a host and user are set;
     * an explicit `enabled: false/true` always wins. */
    if (map_get(d, "enabled") != NULL) {
        if (get_bool_opt(d, "enabled", 0, &cfg->db.enabled, c) != 0) {
            return -1;
        }
    } else {
        cfg->db.enabled = cfg->db.host[0] != '\0' && cfg->db.user[0] != '\0';
    }

    if (get_int_opt(d, "port", 1, 65535, cfg->db.port, &v, c) != 0) {
        return -1;
    }
    cfg->db.port = (uint16_t)v;
    if (get_int_opt(d, "maxConnections", 1, SP_MAX_DB_CONNECTIONS,
                    cfg->db.max_connections, &v, c) != 0) {
        return -1;
    }
    cfg->db.max_connections = (int)v;
    /* C extensions for the async writer; absent keys keep the defaults.
     * `async` defaults to on (sp_config_init), so pass the current value as
     * the default instead of 0 or an absent key silently disables the writer. */
    if (get_bool_opt(d, "async", cfg->db.async, &cfg->db.async, c) != 0) {
        return -1;
    }
    if (get_int_opt(d, "queueSize", 16, 1048576, cfg->db.queue_size, &v, c) != 0) {
        return -1;
    }
    cfg->db.queue_size = (int)v;
    if (get_int_opt(d, "batchSize", 1, 1000, cfg->db.batch_size, &v, c) != 0) {
        return -1;
    }
    cfg->db.batch_size = (int)v;
    if (get_int_opt(d, "batchMs", 1, 1000, cfg->db.batch_ms, &v, c) != 0) {
        return -1;
    }
    cfg->db.batch_ms = (int)v;
    /* Spiral's config uses `sslMode`; `sslmode` is the legacy C spelling and
     * `sslMode` wins when both are present. */
    if (get_str_alias(d, sslmode_keys, sizeof(sslmode_keys) / sizeof(sslmode_keys[0]),
                      cfg->db.sslmode, sizeof(cfg->db.sslmode), c) < 0 ||
        get_str_alias(d, sslrootcert_keys,
                      sizeof(sslrootcert_keys) / sizeof(sslrootcert_keys[0]),
                      cfg->db.sslrootcert, sizeof(cfg->db.sslrootcert), c) < 0) {
        return -1;
    }
    {
        int sec;
        if (get_duration_opt(d, "statementTimeout", 1, 3600,
                             cfg->db.statement_timeout_ms / 1000, &sec, c) != 0) {
            return -1;
        }
        cfg->db.statement_timeout_ms = sec * 1000;
    }
    return 0;
}

static int parse_node(const struct yaml_node *n, struct sp_node *node, struct cfg_ctx *c)
{
    struct yaml_node *z;
    long long v;

    if (n->kind != Y_MAP) {
        set_err(c, "'nodes' entries must be mappings (line %d)", n->line);
        return -1;
    }
    if (get_str_req(n, "host", node->host, sizeof(node->host), c) != 0) {
        return -1;
    }
    if (get_int_opt(n, "port", 1, 65535, 0, &v, c) != 0) {
        return -1;
    }
    if (v == 0) {
        set_err(c, "node '%s' missing port", node->host);
        return -1;
    }
    node->port = (uint16_t)v;
    if (get_str_opt(n, "id", node->id, sizeof(node->id), c) < 0 ||
        get_str_opt(n, "user", node->user, sizeof(node->user), c) < 0 ||
        get_str_opt(n, "password", node->password, sizeof(node->password), c) < 0) {
        return -1;
    }
    if (node->id[0] == '\0') {
        snprintf(node->id, sizeof(node->id), "node%d", (int)node->port);
    }
    if (get_int_opt(n, "priority", 0, 1000, 0, &v, c) != 0) {
        return -1;
    }
    node->priority = (int)v;
    if (get_int_opt(n, "weight", 0, 1000, 1, &v, c) != 0) {
        return -1;
    }
    node->weight = (int)v;
    if (get_bool_opt(n, "tls_verify", 1, &node->tls_verify, c) != 0) {
        return -1;
    }
    z = map_get(n, "zmq");
    if (z != NULL) {
        if (z->kind != Y_MAP) {
            set_err(c, "'zmq' must be a mapping (line %d)", z->line);
            return -1;
        }
        if (get_bool_opt(z, "enabled", 0, &node->zmq_enabled, c) != 0 ||
            get_str_opt(z, "endpoint", node->zmq_endpoint, sizeof(node->zmq_endpoint), c) < 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_test_template(const struct yaml_node *tt, struct sp_test_template *t,
                               struct cfg_ctx *c)
{
    size_t merkle_bytes = 0;

    if (tt->kind != Y_MAP) {
        set_err(c, "'test_template' must be a mapping (line %d)", tt->line);
        return -1;
    }
    t->enabled = 1;
    if (get_str_req(tt, "job_id", t->job_id, sizeof(t->job_id), c) != 0 ||
        get_str_req(tt, "prevhash", t->prevhash, sizeof(t->prevhash), c) != 0 ||
        get_str_req(tt, "coinb1", t->coinb1, sizeof(t->coinb1), c) != 0 ||
        get_str_req(tt, "coinb2", t->coinb2, sizeof(t->coinb2), c) != 0) {
        return -1;
    }
    if (get_u32_hex(tt, "version", &t->version, c) != 0 ||
        get_u32_hex(tt, "nbits", &t->nbits, c) != 0 ||
        get_u32_hex(tt, "ntime", &t->ntime, c) != 0) {
        return -1;
    }
    {
        long long h = 0;
        if (get_int_opt(tt, "height", 0, 0x7fffffffffffffffLL, 0, &h, c) != 0) {
            return -1;
        }
        t->height = (uint64_t)h;
    }
    if (strlen(t->prevhash) != 64) {
        set_err(c, "test_template.prevhash must be 64 hex chars");
        return -1;
    }
    {
        uint8_t tmp[SP_MAX_COINBASE];
        size_t n1 = 0;
        size_t n2 = 0;
        if (sp_hex_decode(t->coinb1, strlen(t->coinb1), tmp, sizeof(tmp), &n1) != 0 ||
            n1 > SP_MAX_CB1) {
            set_err(c, "test_template.coinb1 invalid or too long");
            return -1;
        }
        if (sp_hex_decode(t->coinb2, strlen(t->coinb2), tmp, sizeof(tmp), &n2) != 0 ||
            n2 > SP_MAX_CB2) {
            set_err(c, "test_template.coinb2 invalid or too long");
            return -1;
        }
        merkle_bytes = n1 + n2;
        if (merkle_bytes > SP_MAX_COINBASE - 64) {
            set_err(c, "test_template coinb1+coinb2 too long");
            return -1;
        }
    }

    {
        struct yaml_node *m = map_get(tt, "merkle");
        if (m != NULL) {
            if (m->kind == Y_SEQ) {
                if (seq_len(m) > SP_MAX_MERKLE) {
                    set_err(c, "test_template.merkle has too many entries (max %d)",
                            SP_MAX_MERKLE);
                    return -1;
                }
                for (size_t i = 0; i < seq_len(m); i++) {
                    struct yaml_node *e = seq_at(m, i);
                    if (e->kind != Y_SCALAR || strlen(e->scalar) != 64) {
                        set_err(c, "test_template.merkle[%zu] must be 64 hex chars", i);
                        return -1;
                    }
                    snprintf(t->merkle[t->merkle_count], 65, "%s", e->scalar);
                    t->merkle_count++;
                }
            } else if (m->kind == Y_SCALAR) {
                /* comma-separated list */
                const char *p = m->scalar;
                while (*p != '\0') {
                    const char *comma = strchr(p, ',');
                    size_t len = comma != NULL ? (size_t)(comma - p) : strlen(p);
                    if (len != 64 || t->merkle_count >= SP_MAX_MERKLE) {
                        set_err(c, "test_template.merkle entry must be 64 hex chars");
                        return -1;
                    }
                    memcpy(t->merkle[t->merkle_count], p, 64);
                    t->merkle[t->merkle_count][64] = '\0';
                    t->merkle_count++;
                    if (comma == NULL) {
                        break;
                    }
                    p = comma + 1;
                }
            } else {
                set_err(c, "test_template.merkle must be a sequence or string");
                return -1;
            }
            for (size_t i = 0; i < t->merkle_count; i++) {
                uint8_t h[32];
                size_t hn = 0;
                if (sp_hex_decode(t->merkle[i], 64, h, sizeof(h), &hn) != 0 || hn != 32) {
                    set_err(c, "test_template.merkle[%zu] is not valid hex", i);
                    return -1;
                }
            }
        }
    }
    return 0;
}

static int parse_coin(const struct yaml_node *cn, struct sp_coin *coin, struct cfg_ctx *c)
{
    struct yaml_node *st;
    struct yaml_node *z;
    long long v;

    memset(coin, 0, sizeof(*coin));
    coin->initial_difficulty = 1.0;
    coin->allow_miner_override = 1;
    coin->extranonce2_size = 8;
    coin->vardiff_enabled = 1;
    coin->vardiff_min = 0.0001;
    coin->vardiff_max = 1e12;
    coin->vardiff_target_time = 10;
    coin->vardiff_retarget_time = 60;
    coin->max_connections = 1024;
    coin->max_connections_per_ip = 32;
    coin->conn_timeout_s = 600;
    coin->rate_limit = 100;
    coin->io_threads = 1;
    coin->job_rebroadcast_s = 30;
    coin->version_mask = 0x1fffe000u;
    coin->ban_duration_s = 600;
    coin->invalid_shares_threshold = 10;
    snprintf(coin->tls.min_version, sizeof(coin->tls.min_version), "1.2");

    if (cn->kind != Y_MAP) {
        set_err(c, "'coins' entries must be mappings (line %d)", cn->line);
        return -1;
    }
    if (get_str_req(cn, "symbol", coin->symbol, sizeof(coin->symbol), c) != 0 ||
        get_str_req(cn, "pool_id", coin->pool_id, sizeof(coin->pool_id), c) != 0) {
        return -1;
    }
    if (get_bool_opt(cn, "enabled", 0, &coin->enabled, c) != 0 ||
        get_str_opt(cn, "address", coin->address, sizeof(coin->address), c) < 0 ||
        get_str_opt(cn, "coinbase_text", coin->coinbase_text, sizeof(coin->coinbase_text), c) < 0 ||
        get_str_opt(cn, "coinbase_script_hex", coin->coinbase_script_hex,
                    sizeof(coin->coinbase_script_hex), c) < 0 ||
        get_str_opt(cn, "fee_address", coin->fee_address,
                    sizeof(coin->fee_address), c) < 0 ||
        get_double_opt(cn, "fee_percent", 0.0, 100.0, 0.0, &coin->fee_percent, c) != 0) {
        return -1;
    }

    {
        struct yaml_node *web = map_get(cn, "web");
        if (web != NULL) {
            if (web->kind != Y_MAP) {
                set_err(c, "'web' must be a mapping (line %d)", web->line);
                return -1;
            }
            if (get_str_opt(web, "explorer_url", coin->explorer_url,
                            sizeof(coin->explorer_url), c) < 0) {
                return -1;
            }
        }
    }
    st = map_get(cn, "stratum");
    if (st != NULL) {
        struct yaml_node *d;
        struct yaml_node *conn;
        struct yaml_node *tls;
        struct yaml_node *vr;
        struct yaml_node *ban;

        if (st->kind != Y_MAP) {
            set_err(c, "'stratum' must be a mapping (line %d)", st->line);
            return -1;
        }
        if (get_int_opt(st, "port", 0, 65535, 0, &v, c) != 0) {
            return -1;
        }
        coin->stratum_port = (uint16_t)v;
        if (get_int_opt(st, "port_tls", 0, 65535, 0, &v, c) != 0) {
            return -1;
        }
        coin->stratum_tls_port = (uint16_t)v;
        if (get_int_opt(st, "port_v2", 0, 65535, 0, &v, c) != 0) {
            return -1;
        }
        coin->stratum_v2_port = (uint16_t)v;
        if (get_int_opt(st, "extranonce2_size", 1, 32, coin->extranonce2_size, &v, c) != 0) {
            return -1;
        }
        coin->extranonce2_size = (int)v;

        tls = map_get(st, "tls");
        if (tls != NULL) {
            if (tls->kind != Y_MAP) {
                set_err(c, "'stratum.tls' must be a mapping (line %d)", tls->line);
                return -1;
            }
            if (get_str_opt(tls, "cert_file", coin->tls.cert_file,
                            sizeof(coin->tls.cert_file), c) < 0 ||
                get_str_opt(tls, "key_file", coin->tls.key_file,
                            sizeof(coin->tls.key_file), c) < 0 ||
                get_str_opt(tls, "min_version", coin->tls.min_version,
                            sizeof(coin->tls.min_version), c) < 0) {
                return -1;
            }
        }

        d = map_get(st, "difficulty");
        if (d != NULL) {
            struct yaml_node *vd;
            if (d->kind != Y_MAP) {
                set_err(c, "'stratum.difficulty' must be a mapping (line %d)", d->line);
                return -1;
            }
            if (get_double_opt(d, "initial", 1e-12, 1e18, coin->initial_difficulty,
                               &coin->initial_difficulty, c) != 0 ||
                get_bool_opt(d, "allowMinerOverride", coin->allow_miner_override,
                             &coin->allow_miner_override, c) != 0) {
                return -1;
            }
            vd = map_get(d, "varDiff");
            if (vd != NULL) {
                if (vd->kind != Y_MAP) {
                    set_err(c, "'stratum.difficulty.varDiff' must be a mapping (line %d)",
                            vd->line);
                    return -1;
                }
                if (get_bool_opt(vd, "enabled", coin->vardiff_enabled,
                                 &coin->vardiff_enabled, c) != 0 ||
                    get_double_opt(vd, "minDiff", 1e-12, 1e18, coin->vardiff_min,
                                   &coin->vardiff_min, c) != 0 ||
                    get_double_opt(vd, "maxDiff", 1e-12, 1e18, coin->vardiff_max,
                                   &coin->vardiff_max, c) != 0) {
                    return -1;
                }
                if (get_int_opt(vd, "targetTime", 1, 3600, coin->vardiff_target_time, &v, c) != 0) {
                    return -1;
                }
                coin->vardiff_target_time = (int)v;
                if (get_int_opt(vd, "retargetTime", 1, 86400, coin->vardiff_retarget_time, &v,
                                c) != 0) {
                    return -1;
                }
                coin->vardiff_retarget_time = (int)v;
            }
        }

        conn = map_get(st, "connection");
        if (conn != NULL) {
            if (conn->kind != Y_MAP) {
                set_err(c, "'stratum.connection' must be a mapping (line %d)", conn->line);
                return -1;
            }
            if (get_int_opt(conn, "maxConnections", 1, 65535, coin->max_connections, &v, c) != 0) {
                return -1;
            }
            coin->max_connections = (int)v;
            if (get_int_opt(conn, "maxConnectionsPerIP", 1, 65535,
                            coin->max_connections_per_ip, &v, c) != 0) {
                return -1;
            }
            coin->max_connections_per_ip = (int)v;
            if (get_duration_opt(conn, "timeout", 1, 86400, coin->conn_timeout_s, &coin->conn_timeout_s,
                                 c) != 0) {
                return -1;
            }
            if (get_int_opt(conn, "rateLimit", 1, 1000000, coin->rate_limit, &v, c) != 0) {
                return -1;
            }
            coin->rate_limit = (int)v;
        }
        if (get_int_opt(st, "ioThreads", 1, 64, coin->io_threads, &v, c) != 0) {
            return -1;
        }
        coin->io_threads = (int)v;

        if (get_duration_opt(st, "job_rebroadcast", 1, 3600, coin->job_rebroadcast_s,
                             &coin->job_rebroadcast_s, c) != 0) {
            return -1;
        }

        vr = map_get(st, "version_rolling");
        if (vr != NULL) {
            if (vr->kind != Y_MAP) {
                set_err(c, "'stratum.version_rolling' must be a mapping (line %d)", vr->line);
                return -1;
            }
            if (get_bool_opt(vr, "enabled", 0, &coin->version_rolling, c) != 0 ||
                get_int_opt(vr, "mask", 0, 0xffffffffLL, coin->version_mask, &v, c) != 0) {
                return -1;
            }
            coin->version_mask = (uint32_t)v;
        }

        ban = map_get(st, "banning");
        if (ban != NULL) {
            if (ban->kind != Y_MAP) {
                set_err(c, "'stratum.banning' must be a mapping (line %d)", ban->line);
                return -1;
            }
            if (get_bool_opt(ban, "enabled", 0, &coin->banning_enabled, c) != 0 ||
                get_duration_opt(ban, "banDuration", 1, 86400 * 30, coin->ban_duration_s,
                                 &coin->ban_duration_s, c) != 0 ||
                get_int_opt(ban, "invalidSharesThreshold", 1, 100000,
                            coin->invalid_shares_threshold, &v, c) != 0) {
                return -1;
            }
            coin->invalid_shares_threshold = (int)v;
        }
    }

    z = map_get(cn, "nodes");
    if (z != NULL) {
        if (z->kind != Y_SEQ) {
            set_err(c, "'nodes' must be a sequence (line %d)", z->line);
            return -1;
        }
        if (seq_len(z) > SP_MAX_NODES) {
            set_err(c, "too many nodes (max %d)", SP_MAX_NODES);
            return -1;
        }
        for (size_t i = 0; i < seq_len(z); i++) {
            if (parse_node(seq_at(z, i), &coin->nodes[coin->node_count], c) != 0) {
                return -1;
            }
            coin->node_count++;
        }
    }

    z = map_get(cn, "test_template");
    if (z != NULL) {
        if (parse_test_template(z, &coin->test_template, c) != 0) {
            return -1;
        }
    }
    return 0;
}

static int parse_coins(const struct yaml_node *root, struct sp_config *cfg,
                       struct cfg_ctx *c)
{
    struct yaml_node *coins = map_get(root, "coins");

    if (coins == NULL) {
        return 0;
    }
    if (coins->kind != Y_SEQ) {
        set_err(c, "'coins' must be a sequence (line %d)", coins->line);
        return -1;
    }
    if (seq_len(coins) > SP_MAX_COINS) {
        set_err(c, "too many coins (max %d)", SP_MAX_COINS);
        return -1;
    }
    for (size_t i = 0; i < seq_len(coins); i++) {
        if (parse_coin(seq_at(coins, i), &cfg->coins[cfg->coin_count], c) != 0) {
            return -1;
        }
        cfg->coin_count++;
    }
    return 0;
}

int sp_config_load(struct sp_config *cfg, const char *path, char *err, size_t errcap)
{
    struct cfg_ctx c = {err, errcap};
    struct yaml_node *root;

    if (cfg == NULL || path == NULL) {
        return -1;
    }
    if (err != NULL && errcap > 0) {
        err[0] = '\0';
    }
    sp_config_init(cfg);
    root = yaml_load_file(path, &c);
    if (root == NULL) {
        return -1;
    }
    if (root->kind != Y_MAP) {
        set_err(&c, "config root must be a mapping");
        node_free(root);
        return -1;
    }

    {
        struct yaml_node *v = map_get(root, "version");
        long long ver;
        if (v != NULL) {
            if (v->kind != Y_SCALAR || parse_ll(v->scalar, &ver) != 0 || ver < 1 || ver > 2) {
                set_err(&c, "'version' must be 1 or 2");
                node_free(root);
                return -1;
            }
            cfg->version = (int)ver;
        }
    }

    if (parse_global(root, cfg, &c) != 0 || parse_database(root, cfg, &c) != 0 ||
        parse_coins(root, cfg, &c) != 0) {
        node_free(root);
        return -1;
    }
    node_free(root);
    return sp_config_validate(cfg, err, errcap);
}

static int is_identifier(const char *s, size_t maxlen)
{
    size_t n = strlen(s);

    if (n == 0 || n > maxlen) {
        return 0;
    }
    if (!isalpha((unsigned char)s[0]) && s[0] != '_') {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isalnum((unsigned char)s[i]) && s[i] != '_') {
            return 0;
        }
    }
    return 1;
}

static int validate_hex_field(const char *s, size_t max_bytes, const char *what,
                              char *err, size_t errcap)
{
    uint8_t tmp[SP_MAX_COINBASE];
    size_t n = 0;

    if (strlen(s) > max_bytes * 2) {
        snprintf(err, errcap, "%s too long (max %zu bytes)", what, max_bytes);
        return -1;
    }
    if (sp_hex_decode(s, strlen(s), tmp, sizeof(tmp), &n) != 0) {
        snprintf(err, errcap, "%s is not valid hex", what);
        return -1;
    }
    return 0;
}

int sp_config_validate(struct sp_config *cfg, char *err, size_t errcap)
{
    int enabled = 0;
    uint16_t used_ports[SP_MAX_COINS * 3];
    size_t nports = 0;

    if (err != NULL && errcap > 0) {
        err[0] = '\0';
    }
    if (cfg == NULL) {
        return -1;
    }
    if (cfg->version < 1 || cfg->version > 2) {
        snprintf(err, errcap, "unsupported config version %d", cfg->version);
        return -1;
    }
    if (cfg->db.enabled) {
        static const char *sslmodes[] = {"disable", "allow", "prefer", "require",
                                         "verify-ca", "verify-full"};
        int ssl_ok = 0;
        if (cfg->db.host[0] == '\0' || cfg->db.user[0] == '\0' ||
            cfg->db.database[0] == '\0') {
            snprintf(err, errcap,
                     "database requires host, user and database when enabled "
                     "(set database.enabled: false to disable it)");
            return -1;
        }
        for (size_t i = 0; i < sizeof(sslmodes) / sizeof(sslmodes[0]); i++) {
            if (strcmp(cfg->db.sslmode, sslmodes[i]) == 0) {
                ssl_ok = 1;
            }
        }
        if (!ssl_ok) {
            snprintf(err, errcap, "database.sslmode '%s' is invalid", cfg->db.sslmode);
            return -1;
        }
        if (cfg->db.statement_timeout_ms < 100 || cfg->db.statement_timeout_ms > 3600000) {
            snprintf(err, errcap, "database statement timeout out of range");
            return -1;
        }
        if (cfg->db.queue_size < 16 || cfg->db.queue_size > 1048576 ||
            cfg->db.batch_size < 1 || cfg->db.batch_size > 1000 ||
            cfg->db.batch_ms < 1 || cfg->db.batch_ms > 1000) {
            snprintf(err, errcap, "database async queue/batch settings out of range");
            return -1;
        }
    }

    for (size_t i = 0; i < cfg->coin_count; i++) {
        struct sp_coin *coin = &cfg->coins[i];

        if (coin->symbol[0] == '\0' || strlen(coin->symbol) > 15) {
            snprintf(err, errcap, "coin[%zu]: invalid symbol", i);
            return -1;
        }
        if (!is_identifier(coin->pool_id, 63)) {
            snprintf(err, errcap, "coin '%s': pool_id must match [A-Za-z_][A-Za-z0-9_]{0,62}",
                     coin->symbol);
            return -1;
        }
        for (size_t j = 0; j < i; j++) {
            if (strcmp(cfg->coins[j].pool_id, coin->pool_id) == 0) {
                snprintf(err, errcap, "duplicate pool_id '%s'", coin->pool_id);
                return -1;
            }
        }
        /* Dashboard explorer link: a per-coin default when unset, and only
         * http(s) accepted so a javascript:/data: URL can never reach an
         * href. */
        if (coin->explorer_url[0] == '\0') {
            const char *def = sp_explorer_default_url(coin->symbol);

            if (def != NULL) {
                snprintf(coin->explorer_url, sizeof(coin->explorer_url), "%s", def);
            }
        }
        if (coin->explorer_url[0] != '\0' &&
            !sp_explorer_url_valid(coin->explorer_url)) {
            snprintf(err, errcap,
                     "coin '%s': web.explorer_url '%s' must be an absolute "
                     "http:// or https:// URL",
                     coin->symbol, coin->explorer_url);
            return -1;
        }
        if (!coin->enabled) {
            continue;
        }
        enabled++;
        if (coin->stratum_port == 0 && coin->stratum_tls_port == 0 &&
            coin->stratum_v2_port == 0) {
            snprintf(err, errcap,
                     "coin '%s': stratum.port, stratum.port_tls or stratum.port_v2 required",
                     coin->symbol);
            return -1;
        }
        /* The SV2 paths insert exactly 8 extranonce2 bytes (standard channel:
         * en1 4 + en2 8; extended channel: en2 size 8), while the template's
         * scriptSig push length is 4 + extranonce2_size. Any other size builds
         * an invalid coinbase (shares accepted, block unsubmittable). */
        if (coin->stratum_v2_port != 0 && coin->extranonce2_size != 8) {
            snprintf(err, errcap,
                     "coin '%s': stratum.port_v2 requires extranonce2_size 8 "
                     "(the SV2 extranonce2 is fixed at 8 bytes)",
                     coin->symbol);
            return -1;
        }
        if (coin->stratum_tls_port != 0 &&
            (coin->tls.cert_file[0] == '\0' || coin->tls.key_file[0] == '\0')) {
            snprintf(err, errcap, "coin '%s': port_tls requires tls.cert_file and tls.key_file",
                     coin->symbol);
            return -1;
        }
        if (coin->initial_difficulty <= 0) {
            snprintf(err, errcap, "coin '%s': difficulty.initial must be > 0", coin->symbol);
            return -1;
        }
        /* Same contract as the Go pool's job manager: a fee needs an address
         * and a percentage below 100. Silently ignoring these keys (as this
         * port did before) drops the pool fee from every coinbase. */
        if (coin->fee_percent < 0 || coin->fee_percent >= 100) {
            snprintf(err, errcap,
                     "coin '%s': fee_percent must be >= 0 and < 100 (got %g)",
                     coin->symbol, coin->fee_percent);
            return -1;
        }
        if (coin->fee_percent > 0 && coin->fee_address[0] == '\0') {
            snprintf(err, errcap,
                     "coin '%s': fee_percent %g set but fee_address is empty",
                     coin->symbol, coin->fee_percent);
            return -1;
        }
        /* --check-config used to accept any string here; the failure only
         * surfaced when a job was built, after the pool was already live. */
        if (coin->fee_address[0] != '\0') {
            uint8_t script[SP_MAX_COINBASE];
            size_t script_len = 0;

            if (sp_address_to_script(coin->fee_address, coin->symbol, script,
                                     sizeof(script), &script_len) != 0) {
                snprintf(err, errcap,
                         "coin '%s': fee_address '%s' is not a valid %s address",
                         coin->symbol, coin->fee_address, coin->symbol);
                return -1;
            }
        }
        if (coin->stratum_v2_port != 0 && coin->extranonce2_size != 8) {
            /* sv2_session.c sizes every SV2 extranonce as 4 (prefix) + 8
             * (miner) while the coinbase script length comes from
             * extranonce2_size; any other value builds a malformed coinbase
             * and loses found blocks. */
            snprintf(err, errcap,
                     "coin '%s': stratum.port_v2 requires extranonce2_size 8 (got %d)",
                     coin->symbol, coin->extranonce2_size);
            return -1;
        }
        if (coin->vardiff_enabled && coin->vardiff_min > coin->vardiff_max) {
            snprintf(err, errcap, "coin '%s': varDiff minDiff > maxDiff", coin->symbol);
            return -1;
        }
        if (coin->vardiff_enabled && coin->initial_difficulty > coin->vardiff_max) {
            /* The session starts at initial, so it must not exceed maxDiff. */
            coin->initial_difficulty = coin->vardiff_max;
        }
        if (!coin->test_template.enabled) {
            if (coin->node_count == 0) {
                snprintf(err, errcap, "coin '%s': no nodes configured", coin->symbol);
                return -1;
            }
            if (coin->address[0] == '\0' && coin->coinbase_script_hex[0] == '\0') {
                snprintf(err, errcap,
                         "coin '%s': address or coinbase_script_hex required without test_template",
                         coin->symbol);
                return -1;
            }
            if (coin->coinbase_script_hex[0] != '\0' &&
                validate_hex_field(coin->coinbase_script_hex, 256,
                                   "coinbase_script_hex", err, errcap) != 0) {
                return -1;
            }
        } else {
            struct sp_test_template *t = &coin->test_template;
            if (t->job_id[0] == '\0') {
                snprintf(err, errcap, "coin '%s': test_template.job_id required", coin->symbol);
                return -1;
            }
            if (validate_hex_field(t->prevhash, 32, "test_template.prevhash", err, errcap) != 0 ||
                validate_hex_field(t->coinb1, SP_MAX_CB1, "test_template.coinb1", err, errcap) != 0 ||
                validate_hex_field(t->coinb2, SP_MAX_CB2, "test_template.coinb2", err, errcap) != 0) {
                return -1;
            }
            {
                struct sp_target tgt;
                if (sp_target_from_bits(t->nbits, &tgt) != 0) {
                    snprintf(err, errcap, "coin '%s': test_template.nbits is invalid", coin->symbol);
                    return -1;
                }
            }
        }
        {
            uint16_t ports[3];
            ports[0] = coin->stratum_port;
            ports[1] = coin->stratum_tls_port;
            ports[2] = coin->stratum_v2_port;
            for (int k = 0; k < 3; k++) {
                if (ports[k] == 0) {
                    continue;
                }
                for (size_t u = 0; u < nports; u++) {
                    if (used_ports[u] == ports[k]) {
                        snprintf(err, errcap, "duplicate listen port %u", ports[k]);
                        return -1;
                    }
                }
                if (nports < sizeof(used_ports) / sizeof(used_ports[0])) {
                    used_ports[nports++] = ports[k];
                }
            }
        }
        for (size_t n = 0; n < coin->node_count; n++) {
            struct sp_node *node = &coin->nodes[n];

            if (node->host[0] == '\0' || node->port == 0) {
                snprintf(err, errcap, "coin '%s': node[%zu] invalid host/port", coin->symbol, n);
                return -1;
            }
            if (node->zmq_enabled) {
                /* A node with ZMQ enabled but no endpoint used to be skipped
                 * silently at startup, leaving the pool on the 30 s poll. */
                if (node->zmq_endpoint[0] == '\0') {
                    snprintf(err, errcap,
                             "coin '%s': node '%s' has zmq.enabled but no zmq.endpoint",
                             coin->symbol, node->id);
                    return -1;
                }
                {
                    const char *ep = node->zmq_endpoint;
                    int scheme_ok = strncmp(ep, "tcp://", 6) == 0 ||
                                    strncmp(ep, "ipc://", 6) == 0;

                    /* Prefix-only used to accept "tcp://", which then made the
                     * ZMQ thread retry forever while the pool stayed on the
                     * slow poll. Require a non-empty remainder without
                     * whitespace. */
                    if (!scheme_ok || ep[6] == '\0' ||
                        strpbrk(ep, " \t\r\n") != NULL) {
                        snprintf(err, errcap,
                                 "coin '%s': node '%s' zmq.endpoint '%s' must be "
                                 "tcp://ADDRESS or ipc://PATH",
                                 coin->symbol, node->id, ep);
                        return -1;
                    }
                }
            }
        }
    }
    if (cfg->global.api_enabled && cfg->global.api_port != 0) {
        for (size_t u = 0; u < nports; u++) {
            if (used_ports[u] == cfg->global.api_port) {
                snprintf(err, errcap,
                         "api_port %u collides with a stratum listen port",
                         (unsigned)cfg->global.api_port);
                return -1;
            }
        }
    }
    (void)enabled; /* zero enabled coins is valid config; server refuses later */
    return 0;
}

void sp_config_wipe_secrets(struct sp_config *cfg)
{
    if (cfg == NULL) {
        return;
    }
    OPENSSL_cleanse(cfg->db.password, sizeof(cfg->db.password));
    OPENSSL_cleanse(cfg->global.api_token, sizeof(cfg->global.api_token));
    for (size_t i = 0; i < cfg->coin_count; i++) {
        for (size_t n = 0; n < cfg->coins[i].node_count; n++) {
            OPENSSL_cleanse(cfg->coins[i].nodes[n].password,
                            sizeof(cfg->coins[i].nodes[n].password));
        }
    }
}
