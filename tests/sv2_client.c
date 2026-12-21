/* Minimal Stratum V2 test client: Noise NX handshake, SetupConnection,
 * channel open (standard or extended), job reception, share mining/submit. */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "crypto.h"
#include "sv2.h"
#include "sv2_noise.h"

#define BUF_CAP (256u * 1024u)

struct client {
    int fd;
    struct sp_sv2_noise noise;
    uint8_t *in;
    uint8_t *out;
};

static int connect_to(const char *host, uint16_t port)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char portstr[8];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);
    if (getaddrinfo(host, portstr, &hints, &res) != 0) {
        return -1;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_msg(struct client *c, const uint8_t *msg, size_t len)
{
    return sp_sv2_noise_write_frame(&c->noise, msg, len);
}

static int recv_msg(struct client *c, uint8_t *type, uint8_t **payload,
                    size_t *payload_len)
{
    size_t frame_len = 0;
    uint16_t ext;
    uint32_t len;

    {
        char err[160];
        if (sp_sv2_noise_read_frame(&c->noise, c->in, BUF_CAP, &frame_len, err,
                                   sizeof(err)) != 0) {
            fprintf(stderr, "sv2 client: frame read failed: %s\n", err);
            return -1;
        }
    }
    if (sp_sv2_decode_header(c->in, &ext, type, &len) != 0 ||
        frame_len != SP_SV2_HEADER_SIZE + (size_t)len) {
        return -1;
    }
    *payload = c->in + SP_SV2_HEADER_SIZE;
    *payload_len = len;
    return 0;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void u256_le_to_target_be(const uint8_t in[32], struct sp_target *t)
{
    for (size_t i = 0; i < 32; i++) {
        t->be[i] = in[31 - i];
    }
}

static int mine_header(uint32_t version, const uint8_t prev_header[32],
                       const uint8_t merkle[32], uint32_t ntime, uint32_t nbits,
                       const struct sp_target *share_target, uint32_t *nonce_out)
{
    struct sp_target net_target;
    struct sp_target mine_target;
    uint8_t header[80];
    uint8_t hash[32];

    if (sp_target_from_bits(nbits, &net_target) != 0) {
        return -1;
    }
    mine_target = *share_target;
    if (memcmp(net_target.be, mine_target.be, 32) > 0) {
        mine_target = net_target; /* easier of the two */
    }
    for (uint32_t nonce = 0; nonce < 100000000u; nonce++) {
        put_le32(header, version);
        memcpy(header + 4, prev_header, 32);
        memcpy(header + 36, merkle, 32);
        put_le32(header + 68, ntime);
        put_le32(header + 72, nbits);
        put_le32(header + 76, nonce);
        if (sp_hash_header(header, hash) == 0 && sp_target_meets(hash, &mine_target)) {
            *nonce_out = nonce;
            return 0;
        }
    }
    return -1;
}

/* Parse the published SV2 URL form:
 * stratum2+tcp://host:port/<authority-pubkey-hex> */
static int parse_sv2_url(const char *url, char *host, size_t host_cap,
                         uint16_t *port, uint8_t authority[32],
                         int *have_authority)
{
    const char *rest;
    const char *slash;
    char hostport[256];
    char *colon;
    size_t hostport_len;
    long p;

    if (strncmp(url, "stratum2+tcp://", 15) == 0) {
        rest = url + 15;
    } else if (strncmp(url, "stratum+tcp://", 14) == 0) {
        rest = url + 14;
    } else {
        return -1;
    }
    slash = strchr(rest, '/');
    hostport_len = slash != NULL ? (size_t)(slash - rest) : strlen(rest);
    if (hostport_len == 0 || hostport_len >= sizeof(hostport)) {
        return -1;
    }
    memcpy(hostport, rest, hostport_len);
    hostport[hostport_len] = '\0';
    colon = strrchr(hostport, ':');
    if (colon == NULL) {
        return -1;
    }
    *colon = '\0';
    p = strtol(colon + 1, NULL, 10);
    if (p <= 0 || p > 65535) {
        return -1;
    }
    snprintf(host, host_cap, "%s", hostport);
    *port = (uint16_t)p;
    *have_authority = 0;
    if (slash != NULL && slash[1] != '\0') {
        const char *path = slash + 1;
        if (strlen(path) == 64 && sp_hex_decode(path, 64, authority, 32, NULL) == 0) {
            *have_authority = 1;
        } else if (sp_sv2_authority_from_token(path, authority) == 0) {
            *have_authority = 1;
        } else {
            return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1";
    char host_buf[256];
    const char *url = NULL;
    uint8_t authority_pub[32] = {0};
    int have_authority = 0;
    uint16_t port = 0;
    const char *identity = "worker.rig";
    int extended = 0;
    int nx3 = 0;
    int idle_seconds = 0;
    struct client c;
    int rc = 1;
    uint32_t channel_id = 0;
    uint32_t job_sv2_id = 0;
    uint32_t job_version = 0;
    uint32_t job_ntime = 0;
    uint32_t job_nbits = 0;
    uint8_t prev_header[32] = {0};
    uint8_t merkle_std[32] = {0};
    uint8_t prefix[32] = {0};
    size_t prefix_len = 0;
    uint8_t target_u256[32] = {0};
    int have_job = 0;
    int have_prev = 0;
    struct sp_sv2_new_extended_job ext_job;
    int have_ext_job = 0;
    uint8_t en1_prefix[4] = {0};
    uint8_t extranonce[8] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--identity") == 0 && i + 1 < argc) {
            identity = argv[++i];
        } else if (strcmp(argv[i], "--extended") == 0) {
            extended = 1;
        } else if (strcmp(argv[i], "--nx3") == 0) {
            nx3 = 1;
        } else if (strcmp(argv[i], "--nx3-xonly") == 0) {
            nx3 = 2;
        } else if (strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
            url = argv[++i];
        } else if (strcmp(argv[i], "--idle") == 0 && i + 1 < argc) {
            idle_seconds = atoi(argv[++i]);
        }
    }
    if (url != NULL) {
        if (parse_sv2_url(url, host_buf, sizeof(host_buf), &port, authority_pub,
                          &have_authority) != 0) {
            fprintf(stderr, "sv2 client: invalid URL (want "
                            "stratum2+tcp://host:port/<pubkey-hex>)\n");
            return 2;
        }
        host = host_buf;
        printf("sv2 client: url host=%s port=%u authority=%s\n", host,
               (unsigned)port,
               have_authority ? "pinned-from-url" : "not-pinned");
    }
    if (port == 0) {
        fprintf(stderr, "usage: %s --port N [--host H] [--identity wallet.worker] "
                        "[--extended]\n", argv[0]);
        return 2;
    }

    memset(&c, 0, sizeof(c));
    c.fd = connect_to(host, port);
    if (c.fd < 0) {
        fprintf(stderr, "sv2 client: cannot connect to %s:%u\n", host, (unsigned)port);
        return 1;
    }
    c.in = malloc(BUF_CAP);
    c.out = malloc(BUF_CAP);
    if (c.in == NULL || c.out == NULL) {
        return 1;
    }
    {
        char err[256];
        if (sp_sv2_noise_client_ex(c.fd, have_authority ? authority_pub : NULL,
                                   nx3, &c.noise, NULL, err, sizeof(err)) != 0) {
            fprintf(stderr, "sv2 client: handshake failed: %s\n", err);
            goto done;
        }
        printf("sv2 client: handshake OK (act3=%s)\n",
               nx3 == 1 ? "ellswift" : nx3 == 2 ? "xonly" : "no");
    }

    /* SetupConnection */
    {
        struct sp_sv2_setup_connection sc;
        size_t len = 0;
        memset(&sc, 0, sizeof(sc));
        sc.protocol = SP_SV2_PROTOCOL_MINING;
        sc.min_version = SP_SV2_PROTOCOL_VERSION;
        sc.max_version = SP_SV2_PROTOCOL_VERSION;
        sc.flags = SP_SV2_FLAG_REQUIRES_STANDARD_JOBS;
        snprintf(sc.endpoint, sizeof(sc.endpoint), "%s", host);
        sc.endpoint_port = port;
        snprintf(sc.vendor, sizeof(sc.vendor), "spiral-c-test");
        snprintf(sc.hardware, sizeof(sc.hardware), "cpu");
        snprintf(sc.firmware, sizeof(sc.firmware), "0.1");
        snprintf(sc.device, sizeof(sc.device), "sv2-client");
        if (sp_sv2_encode_setup_connection(c.out, BUF_CAP, &len, &sc) != 0 ||
            send_msg(&c, c.out, len) != 0) {
            goto done;
        }
    }
    {
        uint8_t type;
        uint8_t *pl;
        size_t plen;
        uint16_t used;
        uint32_t flags;
        if (recv_msg(&c, &type, &pl, &plen) != 0 ||
            type != SP_SV2_MSG_SETUP_CONNECTION_SUCCESS ||
            sp_sv2_decode_setup_success(pl, plen, &used, &flags) != 0) {
            fprintf(stderr, "sv2 client: SetupConnection failed\n");
            goto done;
        }
        printf("sv2 client: setup OK (version %u)\n", used);
    }

    /* Open channel */
    {
        struct sp_sv2_open_channel oc;
        size_t len = 0;
        memset(&oc, 0, sizeof(oc));
        oc.request_id = 7;
        snprintf(oc.user_identity, sizeof(oc.user_identity), "%s", identity);
        oc.nominal_hash_rate = 1000.0f;
        if (extended) {
            struct sp_sv2_open_extended_channel oec;
            memset(&oec, 0, sizeof(oec));
            oec.base = oc;
            oec.min_extranonce_size = 8;
            if (sp_sv2_encode_open_extended(c.out, BUF_CAP, &len, &oec) != 0 ||
                send_msg(&c, c.out, len) != 0) {
                goto done;
            }
        } else if (sp_sv2_encode_open_standard(c.out, BUF_CAP, &len, &oc) != 0 ||
                   send_msg(&c, c.out, len) != 0) {
            goto done;
        }
    }

    /* Channel success + jobs */
    {
        int got_success = 0;
        time_t deadline = time(NULL) + 10;
        while (time(NULL) < deadline && !(got_success && have_job && have_prev)) {
            uint8_t type;
            uint8_t *pl;
            size_t plen;
            if (recv_msg(&c, &type, &pl, &plen) != 0) {
                break;
            }
            if (type == SP_SV2_MSG_OPEN_STANDARD_CHANNEL_SUCCESS) {
                uint32_t req;
                uint32_t group;
                if (sp_sv2_decode_open_standard_success(pl, plen, &req, &channel_id,
                                                       target_u256, prefix,
                                                       sizeof(prefix), &prefix_len,
                                                       &group) != 0) {
                    break;
                }
                memcpy(en1_prefix, prefix, 4);
                got_success = 1;
                printf("sv2 client: standard channel %u open (prefix %zu bytes)\n",
                       channel_id, prefix_len);
            } else if (type == SP_SV2_MSG_OPEN_EXTENDED_CHANNEL_SUCCESS) {
                uint32_t req;
                uint32_t group;
                uint16_t ensize;
                if (sp_sv2_decode_open_extended_success(pl, plen, &req, &channel_id,
                                                       target_u256, &ensize, prefix,
                                                       sizeof(prefix), &prefix_len,
                                                       &group) != 0) {
                    break;
                }
                memcpy(en1_prefix, prefix, 4);
                got_success = 1;
                printf("sv2 client: extended channel %u open (en1 %zu, miner en %u)\n",
                       channel_id, prefix_len, ensize);
            } else if (type == SP_SV2_MSG_NEW_MINING_JOB) {
                struct sp_sv2_new_job nj;
                if (sp_sv2_decode_new_job(pl, plen, &nj) != 0) {
                    break;
                }
                job_sv2_id = nj.job_id;
                job_version = nj.version;
                memcpy(merkle_std, nj.merkle_root, 32);
                if (nj.has_min_ntime) {
                    job_ntime = nj.min_ntime;
                }
                have_job = 1;
                printf("sv2 client: NewMiningJob id=%u\n", nj.job_id);
            } else if (type == SP_SV2_MSG_NEW_EXTENDED_MINING_JOB) {
                if (sp_sv2_decode_new_extended_job(pl, plen, &ext_job) != 0) {
                    break;
                }
                job_sv2_id = ext_job.job_id;
                job_version = ext_job.version;
                if (ext_job.has_min_ntime) {
                    job_ntime = ext_job.min_ntime;
                }
                have_ext_job = 1;
                have_job = 1;
                printf("sv2 client: NewExtendedMiningJob id=%u\n", ext_job.job_id);
            } else if (type == SP_SV2_MSG_SET_NEW_PREV_HASH) {
                struct sp_sv2_set_new_prev_hash ph;
                if (sp_sv2_decode_set_new_prev_hash(pl, plen, &ph) != 0) {
                    break;
                }
                memcpy(prev_header, ph.prev_hash, 32);
                job_ntime = ph.min_ntime;
                job_nbits = ph.nbits;
                have_prev = 1;
                printf("sv2 client: SetNewPrevHash job=%u nbits=%08x\n", ph.job_id,
                       ph.nbits);
            }
        }
        if (!(got_success && have_job && have_prev)) {
            fprintf(stderr, "sv2 client: channel/job setup incomplete\n");
            goto done;
        }
    }

    /* Idle mode for latency tests: keep the session open and timestamp every
     * new job received, so an external harness can measure wake-to-delivery
     * on an otherwise idle connection. */
    if (idle_seconds > 0) {
        struct timespec ts;
        double deadline;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        deadline = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9 +
                   (double)idle_seconds;
        printf("sv2 client: idle ready\n");
        fflush(stdout);
        for (;;) {
            struct pollfd pfd = {.fd = c.fd, .events = POLLIN};
            uint8_t type;
            uint8_t *pl;
            size_t plen;
            double now;
            int pr;

            clock_gettime(CLOCK_MONOTONIC, &ts);
            now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
            if (now >= deadline) {
                break;
            }
            pr = poll(&pfd, 1, 200);
            if (pr < 0 && errno != EINTR) {
                break;
            }
            if (pr <= 0) {
                continue;
            }
            if (recv_msg(&c, &type, &pl, &plen) != 0) {
                break;
            }
            clock_gettime(CLOCK_MONOTONIC, &ts);
            now = (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
            if (type == SP_SV2_MSG_NEW_MINING_JOB) {
                struct sp_sv2_new_job nj;
                if (sp_sv2_decode_new_job(pl, plen, &nj) == 0) {
                    printf("sv2 client: job %u at %.6f\n", nj.job_id, now);
                    fflush(stdout);
                }
            } else if (type == SP_SV2_MSG_NEW_EXTENDED_MINING_JOB) {
                struct sp_sv2_new_extended_job ej;
                if (sp_sv2_decode_new_extended_job(pl, plen, &ej) == 0) {
                    printf("sv2 client: job %u at %.6f\n", ej.job_id, now);
                    fflush(stdout);
                }
            }
        }
        goto done;
    }

    /* Build merkle root and mine */
    {
        uint8_t merkle[32];
        uint8_t coinbase[SP_MAX_COINBASE];
        size_t cb_len = 0;
        struct sp_target share_target;
        uint32_t nonce = 0;

        if (extended) {
            if (!have_ext_job) {
                goto done;
            }
            if (sp_build_coinbase(ext_job.coinbase_prefix,
                                  ext_job.coinbase_prefix_len, en1_prefix,
                                  sizeof(en1_prefix), extranonce,
                                  sizeof(extranonce), ext_job.coinbase_suffix,
                                  ext_job.coinbase_suffix_len, coinbase,
                                  sizeof(coinbase), &cb_len) != 0) {
                goto done;
            }
            if (sp_sha256d(coinbase, cb_len, merkle) != 0) {
                goto done;
            }
            for (size_t i = 0; i < ext_job.merkle_count; i++) {
                uint8_t pair[64];
                memcpy(pair, merkle, 32);
                memcpy(pair + 32, ext_job.merkle_path[i], 32);
                if (sp_sha256d(pair, 64, merkle) != 0) {
                    goto done;
                }
            }
        } else {
            memcpy(merkle, merkle_std, 32);
        }
        u256_le_to_target_be(target_u256, &share_target);
        if (mine_header(job_version, prev_header, merkle, job_ntime, job_nbits,
                        &share_target, &nonce) != 0) {
            fprintf(stderr, "sv2 client: no nonce found\n");
            goto done;
        }
        printf("sv2 client: mined nonce=%08x\n", nonce);
        {
            size_t len = 0;
            if (extended) {
                struct sp_sv2_submit_extended se;
                memset(&se, 0, sizeof(se));
                se.base.channel_id = channel_id;
                se.base.sequence_num = 1;
                se.base.job_id = job_sv2_id;
                se.base.nonce = nonce;
                se.base.ntime = job_ntime;
                se.base.version = job_version;
                memcpy(se.extranonce, extranonce, sizeof(extranonce));
                se.extranonce_len = sizeof(extranonce);
                if (sp_sv2_encode_submit_extended(c.out, BUF_CAP, &len, &se) != 0) {
                    goto done;
                }
            } else {
                struct sp_sv2_submit_standard ss;
                memset(&ss, 0, sizeof(ss));
                ss.channel_id = channel_id;
                ss.sequence_num = 1;
                ss.job_id = job_sv2_id;
                ss.nonce = nonce;
                ss.ntime = job_ntime;
                ss.version = job_version;
                if (sp_sv2_encode_submit_standard(c.out, BUF_CAP, &len, &ss) != 0) {
                    goto done;
                }
            }
            if (send_msg(&c, c.out, len) != 0) {
                goto done;
            }
        }
        {
            uint8_t type;
            uint8_t *pl;
            size_t plen;
            time_t deadline = time(NULL) + 10;
            while (time(NULL) < deadline) {
                if (recv_msg(&c, &type, &pl, &plen) != 0) {
                    break;
                }
                if (type == SP_SV2_MSG_SUBMIT_SHARES_SUCCESS) {
                    uint32_t cid;
                    uint32_t last;
                    uint32_t count;
                    uint64_t sum;
                    if (sp_sv2_decode_submit_success(pl, plen, &cid, &last, &count,
                                                    &sum) == 0) {
                        printf("sv2 client: PASS share accepted (channel %u seq %u)\n",
                               cid, last);
                        rc = 0;
                    }
                    break;
                }
                if (type == SP_SV2_MSG_SUBMIT_SHARES_ERROR) {
                    uint32_t cid;
                    uint32_t seq;
                    char code[256];
                    if (sp_sv2_decode_submit_error(pl, plen, &cid, &seq, code,
                                                  sizeof(code)) == 0) {
                        fprintf(stderr, "sv2 client: FAIL share rejected: %s\n", code);
                    }
                    break;
                }
            }
        }
    }

    /* close the channel politely */
    {
        uint8_t frame[16];
        size_t len = 0;
        /* CloseChannel has no encoder in sv2.h; build it inline. */
        frame[0] = 0x00;
        frame[1] = 0x80; /* channel message bit */
        frame[2] = SP_SV2_MSG_CLOSE_CHANNEL;
        frame[3] = 4;
        frame[4] = 0;
        frame[5] = 0;
        put_le32(frame + 6, channel_id);
        len = 10;
        (void)send_msg(&c, frame, len);
    }

done:
    free(c.in);
    free(c.out);
    if (c.fd >= 0) {
        close(c.fd);
    }
    return rc;
}
