#ifndef SP_VARDIFF_H
#define SP_VARDIFF_H

#include <time.h>

#define SP_VARDIFF_EMA_ALPHA 0.3
#define SP_VARDIFF_MIN_FACTOR 0.5
#define SP_VARDIFF_MAX_FACTOR 2.0
#define SP_VARDIFF_MIN_SHARES 4
#define SP_VARDIFF_DEFAULT_TARGET 30

/* Per-session variable difficulty state (EMA of accepted-share intervals). */
struct sp_vardiff_state {
    int enabled;
    double min_diff;
    double max_diff;
    double target_time;
    double retarget_time;
    double ema_interval;
    double last_diff;
    int share_count;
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

/* Keep the state in sync when difficulty is changed by another path. */
void sp_vardiff_set_difficulty(struct sp_vardiff_state *v, double difficulty);

#endif /* SP_VARDIFF_H */
