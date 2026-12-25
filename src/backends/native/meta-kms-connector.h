/*
 * Copyright (C) 2019 Red Hat
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA
 * 02111-1307, USA.
 */

#ifndef META_KMS_CONNECTOR_H
#define META_KMS_CONNECTOR_H

#include <glib-object.h>
#include <stdint.h>
#include <xf86drmMode.h>

#include "backends/meta-output.h"
#include "backends/native/meta-kms-types.h"

#define META_TYPE_KMS_CONNECTOR (meta_kms_connector_get_type ())
G_DECLARE_FINAL_TYPE (MetaKmsConnector, meta_kms_connector,
                      META, KMS_CONNECTOR, GObject)

typedef struct _MetaKmsConnectorState
{
  uint32_t current_crtc_id;

  uint32_t common_possible_crtcs;
  uint32_t common_possible_clones;
  uint32_t encoder_device_idxs;

  drmModeModeInfo *modes;
  int n_modes;

  uint32_t width_mm;
  uint32_t height_mm;

  MetaTileInfo tile_info;
  GBytes *edid_data;

  gboolean has_scaling;

  CoglSubpixelOrder subpixel_order;

  int suggested_x;
  int suggested_y;
  gboolean hotplug_mode_update;

  MetaMonitorTransform panel_orientation_transform;

  /* Output color state. Only changed by our own updates, so it is left
   * out of the hotplug comparison. */
  struct
  {
    gboolean supported;
    uint64_t value;
    uint64_t min_value;
    uint64_t max_value;
  } max_bpc;

  gboolean colorspace_is_bt2020;
  gboolean hdr_metadata_active;
} MetaKmsConnectorState;

MetaKmsDevice * meta_kms_connector_get_device (MetaKmsConnector *connector);

void meta_kms_connector_update_set_dpms_state (MetaKmsConnector *connector,
                                               MetaKmsUpdate    *update,
                                               uint64_t          state);

void meta_kms_connector_set_underscanning (MetaKmsConnector *connector,
                                           MetaKmsUpdate    *update,
                                           uint64_t          hborder,
                                           uint64_t          vborder);

void meta_kms_connector_unset_underscanning (MetaKmsConnector *connector,
                                             MetaKmsUpdate    *update);

gboolean meta_kms_connector_supports_max_bpc (MetaKmsConnector *connector);

gboolean meta_kms_connector_supports_bt2020_colorspace (MetaKmsConnector *connector);

gboolean meta_kms_connector_supports_hdr_metadata (MetaKmsConnector *connector);

void meta_kms_connector_set_max_bpc (MetaKmsConnector *connector,
                                     MetaKmsUpdate    *update,
                                     uint64_t          max_bpc);

void meta_kms_connector_set_bt2020_colorspace (MetaKmsConnector *connector,
                                               MetaKmsUpdate    *update,
                                               gboolean          enable);

/* metadata: an infoframe of type HDMI_STATIC_METADATA_TYPE1, or NULL to
 * stop sending HDR metadata. */
void meta_kms_connector_set_hdr_metadata (MetaKmsConnector                 *connector,
                                          MetaKmsUpdate                    *update,
                                          const struct hdr_output_metadata *metadata);

MetaConnectorType meta_kms_connector_get_connector_type (MetaKmsConnector *connector);

uint32_t meta_kms_connector_get_id (MetaKmsConnector *connector);

const char * meta_kms_connector_get_name (MetaKmsConnector *connector);

gboolean meta_kms_connector_can_clone (MetaKmsConnector *connector,
                                       MetaKmsConnector *other_connector);

const MetaKmsConnectorState * meta_kms_connector_get_current_state (MetaKmsConnector *connector);

gboolean meta_kms_connector_is_underscanning_supported (MetaKmsConnector *connector);

#endif /* META_KMS_CONNECTOR_H */
