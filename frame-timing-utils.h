#ifndef FRAME_TIMING_UTILS_H
#define FRAME_TIMING_UTILS_H

#include <glib.h>

/*
 * Limit the synchronization delay to half of the refresh
 * interval, reserving at least half of the interval
 * for rendering.
 *
 * Preserve the requested delay when the refresh interval
 * is unknown or synchronization is disabled.
 */
static inline gint64
calculate_sync_delay_us (gint64 requested_delay_us,
                         gint64 refresh_interval_us)
{
  if (requested_delay_us < 0 || refresh_interval_us <= 0)
    return requested_delay_us;

  return MIN (requested_delay_us, refresh_interval_us / 2);
}

#endif /* FRAME_TIMING_UTILS_H */
