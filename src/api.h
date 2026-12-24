#ifndef SP_API_H
#define SP_API_H

#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "log.h"
#include "stratum.h"

struct sp_api;

int sp_api_start(struct sp_api **out, struct sp_config *cfg, struct sp_pool *pools,
                 size_t pool_count, struct sp_logger *log, char *err, size_t errcap);
void sp_api_stop(struct sp_api *api);

/* Accepted-share sum over a window -> hashrate (H/s), the same formula as
 * the in-memory window estimate. The denominator is clamped to the age of
 * the oldest recorded share so a history younger than the window does not
 * under-report. Exposed for unit tests. */
double sp_longhr_hashrate(double diff_sum, double window_s, double available_s);

#endif /* SP_API_H */
