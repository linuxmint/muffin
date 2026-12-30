/*
 * wp_color_management_v1
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#ifndef META_WAYLAND_COLOR_MANAGEMENT_H
#define META_WAYLAND_COLOR_MANAGEMENT_H

#include <glib.h>

#include "wayland/meta-wayland-types.h"

/* How the pixels of a surface are encoded. Only what can be shown
 * correctly is accepted from clients; anything else fails at creation. */
typedef enum _MetaWaylandColorEncoding
{
  /* sRGB primaries, SDR transfer function: what every surface is without an
   * image description. */
  META_WAYLAND_COLOR_ENCODING_SDR = 0,
  /* BT.2020 primaries, SMPTE ST 2084 (PQ): HDR10. */
  META_WAYLAND_COLOR_ENCODING_PQ_BT2020,
} MetaWaylandColorEncoding;

void meta_wayland_init_color_management (MetaWaylandCompositor *compositor);

/* Whether at least one output is driven in HDR. */
gboolean meta_wayland_color_management_is_hdr_active (void);

#endif /* META_WAYLAND_COLOR_MANAGEMENT_H */
