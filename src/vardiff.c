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
    if (initial_diff < v->min_diff) {
        initial_diff = v->min_diff;
    }
    if (initial_diff > v->max_diff) {
        initial_diff = v->max_diff;
    }
    v->last_diff = initial_diff;
}

void sp_vardiff_set_difficulty(struct sp_vardiff_state *v, double difficulty)
{
    v->last_diff = difficulty;
}

int sp_vardiff_on_share(struct sp_vardiff_state *v, time_t now, int manual,
                        struct sp_vardiff_result *out)
{
    double delta;
    double factor;
    double new_diff;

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
        return 0;
    }

    delta = (double)(now - v->last_share);
    if (delta < 0.001) {
        delta = 0.001;
    }
    v->last_share = now;
    v->share_count++;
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
    /* Warm-up: at least one target period of history. */
    if ((double)(now - v->first_share) < v->target_time) {
        return 0;
    }
    if ((double)(now - v->last_retarget) < v->retarget_time) {
        return 0;
    }
    v->last_retarget = now;

    if (v->ema_interval <= 0) {
        return 1;
    }
    factor = v->target_time / v->ema_interval;
    if (factor < SP_VARDIFF_MIN_FACTOR) {
        factor = SP_VARDIFF_MIN_FACTOR;
    }
    if (factor > SP_VARDIFF_MAX_FACTOR) {
        factor = SP_VARDIFF_MAX_FACTOR;
    }
    new_diff = v->last_diff * factor;
    if (new_diff < v->min_diff) {
        new_diff = v->min_diff;
    }
    if (new_diff > v->max_diff) {
        new_diff = v->max_diff;
    }
    if (fabs(new_diff - v->last_diff) <= v->last_diff * 1e-12) {
        return 1;
    }
    out->changed = 1;
    out->new_diff = new_diff;
    v->last_diff = new_diff;
    return 1;
}
