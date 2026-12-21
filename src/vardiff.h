#ifndef SP_VARDIFF_H
#define SP_VARDIFF_H

#include <time.h>

#define SP_VARDIFF_EMA_ALPHA 0.3
#define SP_VARDIFF_MIN_FACTOR 0.5
#define SP_VARDIFF_MAX_FACTOR_STEADY 4.0
#define SP_VARDIFF_MAX_FACTOR_RAMP 16.0
#define SP_VARDIFF_RAMP_RETARGETS 4
#define SP_VARDIFF_MIN_SHARES 4
#define SP_VARDIFF_DEFAULT_TARGET 30

/* Per-session variable difficulty state.
 *
 * The estimate is an EMA of accepted-share intervals; on top of it the
 * retarget is count-aware: when a window accumulates 4x the shares expected
 * for retarget_time, it retargets immediately (ramp-up) instead of waiting
 * the full period. The factor is capped at x16 during the first retargets
 * and x4 afterwards. */
struct sp_vardiff_state {
    int enabled;
    double min_diff;
    double max_diff;
    double target_time;
    double retarget_time;
    double ema_interval;
    double last_diff;
    int share_count;
    int shares_window;
    int retargets;
    int have_interval;
    time_t first_share;
    time_t last_share;
    time_t last_retarget;
    int have_last_share;
};

struct sp_vardiff_result {
    int changed;
    double old_diff;
    double new_diff;
    double interval;
};

void sp_vardiff_init(struct sp_vardiff_state *v, int enabled, double min_diff,
                     double max_diff, int target_time, int retarget_time,
                     double initial_diff);

/* Feed one accepted share. manual != 0 disables any change for this session.
 * Returns 1 when a retarget was evaluated, and out->changed tells whether the
 * difficulty changed. */
int sp_vardiff_on_share(struct sp_vardiff_state *v, time_t now, int manual,
                        struct sp_vardiff_result *out);

/* Force an immediate retarget by `factor` (rate-limit protection during the
 * initial ramp-up). Returns 1 when evaluated, out->changed when it moved. */
int sp_vardiff_force(struct sp_vardiff_state *v, time_t now, double factor,
                     struct sp_vardiff_result *out);

/* Keep the state in sync when difficulty is changed by another path. */
void sp_vardiff_set_difficulty(struct sp_vardiff_state *v, double difficulty);

#endif /* SP_VARDIFF_H */
