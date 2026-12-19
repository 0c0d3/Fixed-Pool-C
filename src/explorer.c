#include "explorer.h"

#include <string.h>
#include <strings.h>

/* One explorer per coin (the multi-coin explorers were rejected: they are
 * cluttered and do not show output wallets simply). Overridable per coin with
 * web.explorer_url in the pool YAML. TokenView has no eCash page, so XEC keeps
 * its own explorer. */
static const struct {
    const char *symbol;
    const char *url;
} sp_explorer_defaults[] = {
    {"DGB", "https://dgb.tokenview.io/"},
    {"BTC", "https://btc.tokenview.io/"},
    {"BCH", "https://bch.tokenview.io/"},
    {"XEC", "https://explorer.e.cash/"},
};

const char *sp_explorer_default_url(const char *symbol)
{
    if (symbol == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(sp_explorer_defaults) / sizeof(sp_explorer_defaults[0]);
         i++) {
        if (strcasecmp(symbol, sp_explorer_defaults[i].symbol) == 0) {
            return sp_explorer_defaults[i].url;
        }
    }
    return NULL;
}

int sp_explorer_url_valid(const char *url)
{
    const char *rest;

    if (url == NULL) {
        return 0;
    }
    if (strncmp(url, "https://", 8) == 0) {
        rest = url + 8;
    } else if (strncmp(url, "http://", 7) == 0) {
        rest = url + 7;
    } else {
        return 0;
    }
    if (rest[0] == '\0' || rest[0] == '/' || rest[0] == '?' || rest[0] == '#') {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)url; *p != '\0'; p++) {
        if (*p <= 0x20 || *p == 0x7f || *p == '<' || *p == '>' || *p == '"' ||
            *p == '\'' || *p == '`' || *p == '\\') {
            return 0;
        }
    }
    return 1;
}
