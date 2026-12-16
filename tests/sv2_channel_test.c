/* Regression test for the SV2 channel table.
 *
 * Channels live in fixed slots (alloc_channel returns the first free slot),
 * so after a CloseChannel the used slots can be sparse while channel_count is
 * just the number of live channels. find_channel() must not use channel_count
 * as the scan bound: doing so hides every channel living above the first hole.
 *
 * Built by including sv2_session.c so the static helpers are reachable; the
 * Makefile links this test against the other core objects only (not
 * sv2_session.o).
 */
#include "stratum.h"

#include <stdio.h>
#include <string.h>

#include "../src/sv2_session.c"

int main(void)
{
    struct sp_pool pool;
    struct sp_logger log;
    struct sv2_session s;
    struct sv2_channel *a;
    struct sv2_channel *b;
    uint32_t b_id;
    int failures = 0;

    memset(&pool, 0, sizeof(pool));
    memset(&s, 0, sizeof(s));
    if (sp_logger_init(&log, SP_LOG_ERROR, 0) != 0) {
        fprintf(stderr, "cannot init logger\n");
        return 1;
    }
    pool.log = &log;
    s.pool = &pool;

    a = alloc_channel(&s);
    b = alloc_channel(&s);
    if (a == NULL || b == NULL || s.channel_count != 2) {
        fprintf(stderr, "FAIL: could not allocate two channels\n");
        sp_logger_destroy(&log);
        return 1;
    }
    b_id = b->id;

    /* The miner closes the first channel (slot 0 becomes a hole). */
    {
        uint32_t id = s.channels[0].id;
        uint8_t payload[4] = {(uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16),
                             (uint8_t)(id >> 24)};
        handle_close_channel(&s, payload, sizeof(payload));
    }
    if (s.channel_count != 1 || s.channels[0].used) {
        fprintf(stderr, "FAIL: close did not free slot 0 (count=%zu used=%d)\n",
                s.channel_count, s.channels[0].used);
        failures++;
    }
    if (find_channel(&s, b_id) != b) {
        fprintf(stderr, "FAIL: channel %u is invisible after closing a lower slot\n",
                b_id);
        failures++;
    }
    if (find_channel(&s, 999) != NULL) {
        fprintf(stderr, "FAIL: find_channel returned a channel for an unknown id\n");
        failures++;
    }

    /* A newly allocated channel reuses the hole; both must stay reachable. */
    {
        struct sv2_channel *c = alloc_channel(&s);
        if (c == NULL || find_channel(&s, c->id) != c || find_channel(&s, b_id) != b) {
            fprintf(stderr, "FAIL: reused slot hides another channel\n");
            failures++;
        }
    }

    /* A zero custom target cannot be converted to a difficulty: the request is
     * rejected and must not pin the channel (manual_diff disables vardiff). */
    {
        struct sp_coin coin;
        uint8_t payload[36];

        memset(&coin, 0, sizeof(coin));
        coin.allow_miner_override = 1;
        pool.coin = &coin;
        memset(payload, 0, sizeof(payload));
        payload[0] = (uint8_t)b_id;
        payload[1] = (uint8_t)(b_id >> 8);
        payload[2] = (uint8_t)(b_id >> 16);
        payload[3] = (uint8_t)(b_id >> 24);
        handle_set_custom_target(&s, payload, sizeof(payload));
        if (b->manual_diff != 0) {
            fprintf(stderr,
                    "FAIL: rejected zero custom target pinned the channel\n");
            failures++;
        }
        pool.coin = NULL;
    }

    sp_logger_destroy(&log);
    if (failures == 0) {
        printf("OK sv2 channel table\n");
    }
    return failures == 0 ? 0 : 1;
}
