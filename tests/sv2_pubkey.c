/* Print the x-only authority public key derived from authority.key.
 * Only the public key is written to stdout; the private key never is. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "crypto.h"
#include "sv2_noise.h"

int main(int argc, char **argv)
{
    char buf[128];
    int fd;
    ssize_t n;
    size_t len;
    uint8_t priv[32];
    uint8_t pub[32];
    char hex[65];

    int token_mode = 0;
    if (argc == 3 && strcmp(argv[1], "--token") == 0) {
        token_mode = 1;
        argc--;
        argv++;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: %s [--token] <authority.key>\n", argv[0]);
        return 2;
    }
    fd = open(argv[1], O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "cannot open key file\n");
        return 1;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "cannot read key file\n");
        return 1;
    }
    len = (size_t)n;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                      buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
        len--;
    }
    if (len != 64 || sp_hex_decode(buf, 64, priv, sizeof(priv), NULL) != 0) {
        fprintf(stderr, "key file is not a 32-byte hex private key\n");
        return 1;
    }
    if (sp_sv2_xonly_pubkey(priv, pub) != 0) {
        fprintf(stderr, "invalid secp256k1 private key\n");
        return 1;
    }
    if (token_mode) {
        char token[80];
        if (sp_sv2_authority_token(pub, token, sizeof(token)) != 0) {
            fprintf(stderr, "token encoding failed\n");
            return 1;
        }
        printf("%s\n", token);
    } else {
        sp_hex_encode(pub, sizeof(pub), hex);
        printf("%s\n", hex);
    }
    memset(priv, 0, sizeof(priv));
    return 0;
}
