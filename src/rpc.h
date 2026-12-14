#ifndef SP_RPC_H
#define SP_RPC_H

#include <stddef.h>
#include <stdint.h>

#include <json-c/json.h>

#include "config.h"
#include "log.h"

#define SP_RPC_MAX_RESPONSE (16u * 1024u * 1024u)

struct sp_rpc_client {
    char host[SP_MAX_HOST];
    uint16_t port;
    char user[128];
    char password[256];
    int use_tls;
    int verify_tls;
    int timeout_ms;
    struct sp_logger *log;
};

/* Initialize from a node config. Host may carry an http:// or https://
 * prefix; otherwise plain HTTP is used. Returns 0 on success. */
int sp_rpc_init(struct sp_rpc_client *c, const struct sp_node *node,
                struct sp_logger *log, char *err, size_t errcap);

/* JSON-RPC call. params_json is a raw JSON array (e.g. "[]" or "[42]") or
 * NULL for no params. On success returns the "result" json_object (caller
 * must json_object_put). Returns NULL on error with err filled; a NULL
 * result with an empty err means the node returned result:null. */
struct json_object *sp_rpc_call(struct sp_rpc_client *c, const char *method,
                                const char *params_json, char *err, size_t errcap);

#endif /* SP_RPC_H */
