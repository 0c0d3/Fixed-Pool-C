#include "vardiff.h"

#include <math.h>
#include <string.h>

void sp_vardiff_init(struct sp_vardiff_state *v, int enabled, double min_diff,
                     double max_diff, int target_time, int retarget_time,
                     double initial_diff)
{
    memset(v, 0, sizeof(*v));
    v->enabled = enabled && min_diff > 0 && max_diff >= min_diff;
    v->min_diff = min_diff > 0 ? min_diff : 1e-9;
    v->max_diff = max_diff >= v->min_diff ? max_diff : v->min_diff;
    v->target_time = target_time > 0 ? target_time : SP_VARDIFF_DEFAULT_TARGET;
    v->retarget_time = retarget_time > 0 ? retarget_time : v->target_time;
    /* Mirror the session's real starting difficulty. min_diff is a floor for
     * retargets, not for the initial value: a weak miner may start below it
     * and be raised on the first retarget. */
    if (initial_diff > v->max_diff) {
        initial_diff = v->max_diff;
    }
    v->last_diff = initial_diff > 0 ? initial_diff : v->min_diff;
}

void sp_vardiff_set_difficulty(struct sp_vardiff_state *v, double difficulty)
{
    v->last_diff = difficulty;
}

/* Clamp a candidate difficulty to [min_diff, max_diff]. */
static double clamp_diff(const struct sp_vardiff_state *v, double d)
{
    if (d < v->min_diff) {
        return v->min_diff;
    }
    if (d > v->max_diff) {
        return v->max_diff;
    }
    return d;
}

/* Publish a retarget result. Returns 1 when the difficulty actually changed. */
static int apply_retarget(struct sp_vardiff_state *v, double factor,
                          struct sp_vardiff_result *out)
{
    double new_diff = clamp_diff(v, v->last_diff * factor);

    if (fabs(new_diff - v->last_diff) <= v->last_diff * 1e-12) {
        return 1; /* evaluated, unchanged */
    }
    out->changed = 1;
    out->new_diff = new_diff;
    v->last_diff = new_diff;
    v->retargets++;
    return 1;
}

int sp_vardiff_on_share(struct sp_vardiff_state *v, time_t now, int manual,
                        struct sp_vardiff_result *out)
{
    double delta;
    double factor;
    double expected_shares;
    int ramp_up;
    int early = 0;

    memset(out, 0, sizeof(*out));
    out->old_diff = v->last_diff;
    out->new_diff = v->last_diff;
    if (manual || !v->enabled) {
        return 0;
    }
    if (!v->have_last_share) {
        v->have_last_share = 1;
        v->first_share = now;
        v->last_share = now;
        v->last_retarget = now;
        v->share_count = 1;
        v->shares_window = 1;
        return 0;
    }

    delta = (double)(now - v->last_share);
    if (delta < 0.001) {
        delta = 0.001;
    }
    v->last_share = now;
    v->share_count++;
    v->shares_window++;
    if (v->have_interval) {
        v->ema_interval = (1.0 - SP_VARDIFF_EMA_ALPHA) * v->ema_interval +
                          SP_VARDIFF_EMA_ALPHA * delta;
    } else {
        v->ema_interval = delta;
        v->have_interval = 1;
    }
    out->interval = v->ema_interval;

    if (v->share_count < SP_VARDIFF_MIN_SHARES) {
        return 0;
    }
    /* Count-based early retarget: a miner that is far too fast produces many
     * shares before retarget_time elapses (an ASIC on a tiny starting
     * difficulty produces millions in the first second). Retargeting after
     * 4x the expected share count protects the pool and the miner without
     * waiting for either the warm-up or the full period. */
    expected_shares = 4.0 * (double)v->retarget_time / v->target_time;
    if (expected_shares < (double)SP_VARDIFF_MIN_SHARES) {
        expected_shares = (double)SP_VARDIFF_MIN_SHARES;
    }
    if ((double)v->shares_window >= expected_shares) {
        early = 1;
    }
    if (!early) {
        /* Warm-up: at least one target period of history. */
        if ((double)(now - v->first_share) < v->target_time) {
            return 0;
        }
        if ((double)(now - v->last_retarget) < v->retarget_time) {
            return 0;
        }
    }
    v->last_retarget = now;
    v->shares_window = 0;

    if (v->ema_interval <= 0) {
        return 1;
    }
    factor = v->target_time / v->ema_interval;
    /* Fast ramp-up: a miner that started orders of magnitude too low needs
     * many retargets; allow x16 while converging, x4 afterwards. */
    ramp_up = v->retargets < SP_VARDIFF_RAMP_RETARGETS;
    if (factor > (ramp_up ? SP_VARDIFF_MAX_FACTOR_RAMP : SP_VARDIFF_MAX_FACTOR_STEADY)) {
        factor = ramp_up ? SP_VARDIFF_MAX_FACTOR_RAMP : SP_VARDIFF_MAX_FACTOR_STEADY;
    }
    if (factor < SP_VARDIFF_MIN_FACTOR) {
        factor = SP_VARDIFF_MIN_FACTOR;
    }
    return apply_retarget(v, factor, out);
}

int sp_vardiff_force(struct sp_vardiff_state *v, time_t now, double factor,
                     struct sp_vardiff_result *out)
{
    memset(out, 0, sizeof(*out));
    out->old_diff = v->last_diff;
    out->new_diff = v->last_diff;
    if (!v->enabled || factor <= 1.0 || !isfinite(factor)) {
        return 0;
    }
    v->last_retarget = now;
    v->shares_window = 0;
    return apply_retarget(v, factor, out);
}
