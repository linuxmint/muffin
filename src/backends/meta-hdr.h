/*
 * HDR output configuration.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef META_HDR_H
#define META_HDR_H

#include <glib.h>

#include "backends/meta-output.h"

/* HDR is set per monitor with the org.cinnamon.muffin key hdr-monitors,
 * and the brightness of SDR content with hdr-sdr-white; both apply at once. For tests, the environment
 * overrides them:
 *
 *   MUFFIN_HDR=DP-2          connector names, comma separated, "all", or "0"
 *                            to keep everything SDR
 *   MUFFIN_HDR_SDR_WHITE=203 luminance of SDR white, in cd/m² (80 to 1000)
 */

#define META_HDR_DEFAULT_SDR_WHITE 203.0f

float meta_hdr_get_sdr_white_level (void);

gboolean meta_output_can_drive_hdr (MetaOutput *output);

gboolean meta_hdr_is_requested_for_output (MetaOutput *output);

#endif /* META_HDR_H */
