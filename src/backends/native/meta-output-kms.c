/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2013-2017 Red Hat
 * Copyright (C) 2018 DisplayLink (UK) Ltd.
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

#include "config.h"

#include "backends/native/meta-output-kms.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "backends/meta-crtc.h"
#include "backends/native/meta-kms-connector.h"
#include "backends/native/meta-kms-utils.h"
#include "backends/native/meta-crtc-kms.h"

#include "meta-default-modes.h"

#define SYNC_TOLERANCE 0.01    /* 1 percent */

typedef struct _MetaOutputKms
{
  MetaOutput parent;

  MetaKmsConnector *kms_connector;
} MetaOutputKms;

MetaKmsConnector *
meta_output_kms_get_kms_connector (MetaOutput *output)
{
  MetaOutputKms *output_kms = output->driver_private;

  return output_kms->kms_connector;
}

void
meta_output_kms_set_underscan (MetaOutput    *output,
                               MetaKmsUpdate *kms_update)
{
  MetaOutputKms *output_kms = output->driver_private;

  if (!output->supports_underscanning)
    return;

  if (output->is_underscanning)
    {
      MetaCrtc *crtc;
      MetaCrtcConfig *crtc_config;
      uint64_t hborder, vborder;

      crtc = meta_output_get_assigned_crtc (output);
      crtc_config = crtc->config;
      hborder = MIN (128, (uint64_t) round (crtc_config->mode->width * 0.05));
      vborder = MIN (128, (uint64_t) round (crtc_config->mode->height * 0.05));

      g_debug ("Setting underscan of connector %s to %" G_GUINT64_FORMAT " x %" G_GUINT64_FORMAT,
               meta_kms_connector_get_name (output_kms->kms_connector),
               hborder, vborder);

      meta_kms_connector_set_underscanning (output_kms->kms_connector,
                                            kms_update,
                                            hborder,
                                            vborder);
    }
  else
    {
      g_debug ("Unsetting underscan of connector %s",
               meta_kms_connector_get_name (output_kms->kms_connector));

      meta_kms_connector_unset_underscanning (output_kms->kms_connector,
                                              kms_update);
    }
}

uint32_t
meta_output_kms_get_connector_id (MetaOutput *output)
{
  MetaOutputKms *output_kms = output->driver_private;

  return meta_kms_connector_get_id (output_kms->kms_connector);
}

void
meta_output_kms_set_power_save_mode (MetaOutput    *output,
                                     uint64_t       dpms_state,
                                     MetaKmsUpdate *kms_update)
{
  MetaOutputKms *output_kms = output->driver_private;

  g_debug ("Setting DPMS state of connector %s to %" G_GUINT64_FORMAT,
           meta_kms_connector_get_name (output_kms->kms_connector),
           dpms_state);

  meta_kms_connector_update_set_dpms_state (output_kms->kms_connector,
                                            kms_update,
                                            dpms_state);
}

/* CTA-861-G 6.9 static metadata, display primaries in units of 0.00002. */
static uint16_t
chromaticity_to_u16 (double value)
{
  return (uint16_t) CLAMP (value * 50000.0 + 0.5, 0.0, 50000.0);
}

static void
fill_hdr_metadata (MetaOutput                 *output,
                   float                       sdr_white,
                   struct hdr_output_metadata *metadata)
{
  struct hdr_metadata_infoframe *infoframe = &metadata->hdmi_metadata_type1;
  /* What we send is SDR content: sRGB primaries, D65. */
  static const double primaries[3][2] = {
    { 0.640, 0.330 }, /* red */
    { 0.300, 0.600 }, /* green */
    { 0.150, 0.060 }, /* blue */
  };
  float max_luminance = output->hdr_caps.max_luminance;
  float min_luminance = output->hdr_caps.min_luminance;
  int i;

  memset (metadata, 0, sizeof (*metadata));
  metadata->metadata_type = 0; /* HDMI_STATIC_METADATA_TYPE1 */
  infoframe->eotf = 2; /* HDMI_EOTF_SMPTE_ST2084 */
  infoframe->metadata_type = 0;

  for (i = 0; i < 3; i++)
    {
      infoframe->display_primaries[i].x = chromaticity_to_u16 (primaries[i][0]);
      infoframe->display_primaries[i].y = chromaticity_to_u16 (primaries[i][1]);
    }
  infoframe->white_point.x = chromaticity_to_u16 (0.3127);
  infoframe->white_point.y = chromaticity_to_u16 (0.3290);

  if (max_luminance <= 0.0f)
    max_luminance = sdr_white;
  infoframe->max_display_mastering_luminance =
    (uint16_t) CLAMP (max_luminance + 0.5f, 1.0f, 65535.0f);
  infoframe->min_display_mastering_luminance =
    (uint16_t) CLAMP (min_luminance * 10000.0f + 0.5f, 0.0f, 65535.0f);

  /* HDR surfaces can reach the monitor's peak; announcing that peak as the
   * content's keeps the monitor from tone mapping, so PQ values are shown
   * as they are, like on other systems. */
  infoframe->max_cll = (uint16_t) CLAMP (max_luminance + 0.5f, 1.0f, 65535.0f);
  if (output->hdr_caps.max_frame_avg_luminance > 0.0f)
    infoframe->max_fall =
      (uint16_t) CLAMP (output->hdr_caps.max_frame_avg_luminance + 0.5f,
                        1.0f, 65535.0f);
  else
    infoframe->max_fall = infoframe->max_cll;
}

void
meta_output_kms_set_hdr (MetaOutput    *output,
                         MetaKmsUpdate *kms_update,
                         float          sdr_white)
{
  MetaOutputKms *output_kms = output->driver_private;
  MetaKmsConnector *kms_connector = output_kms->kms_connector;
  const MetaKmsConnectorState *state;
  gboolean enable = sdr_white > 0.0f;

  state = meta_kms_connector_get_current_state (kms_connector);
  if (!state)
    return;

  if (!meta_kms_connector_supports_bt2020_colorspace (kms_connector) ||
      !meta_kms_connector_supports_hdr_metadata (kms_connector))
    return;

  /* Leave the connector alone when SDR was asked and it already is SDR, so
   * that SDR users never see a property commit. */
  if (!enable && !state->colorspace_is_bt2020 && !state->hdr_metadata_active)
    return;

  if (enable)
    {
      struct hdr_output_metadata metadata;

      g_debug ("Enabling HDR on connector %s, SDR white %.0f cd/m²",
               meta_kms_connector_get_name (kms_connector), sdr_white);

      /* "max bpc" is an upper bound: only raise it if it would hold the
       * link below 10 bits. */
      if (state->max_bpc.supported && state->max_bpc.value < 10 &&
          state->max_bpc.max_value >= 10)
        meta_kms_connector_set_max_bpc (kms_connector, kms_update, 10);

      fill_hdr_metadata (output, sdr_white, &metadata);
      meta_kms_connector_set_bt2020_colorspace (kms_connector, kms_update,
                                                TRUE);
      meta_kms_connector_set_hdr_metadata (kms_connector, kms_update,
                                           &metadata);
    }
  else
    {
      g_debug ("Disabling HDR on connector %s",
               meta_kms_connector_get_name (kms_connector));

      meta_kms_connector_set_bt2020_colorspace (kms_connector, kms_update,
                                                FALSE);
      meta_kms_connector_set_hdr_metadata (kms_connector, kms_update, NULL);
    }
}

gboolean
meta_output_kms_can_clone (MetaOutput *output,
                           MetaOutput *other_output)
{
  MetaOutputKms *output_kms = output->driver_private;
  MetaOutputKms *other_output_kms = other_output->driver_private;

  return meta_kms_connector_can_clone (output_kms->kms_connector,
                                       other_output_kms->kms_connector);
}

GBytes *
meta_output_kms_read_edid (MetaOutput *output)
{
  MetaOutputKms *output_kms = output->driver_private;
  const MetaKmsConnectorState *connector_state;
  GBytes *edid_data;

  connector_state =
    meta_kms_connector_get_current_state (output_kms->kms_connector);
  edid_data = connector_state->edid_data;
  if (!edid_data)
    return NULL;

  return g_bytes_new_from_bytes (edid_data, 0, g_bytes_get_size (edid_data));
}

static void
meta_output_destroy_notify (MetaOutput *output)
{
  MetaOutputKms *output_kms;

  output_kms = output->driver_private;

  g_slice_free (MetaOutputKms, output_kms);
}

static void
add_common_modes (MetaOutput *output,
                  MetaGpuKms *gpu_kms)
{
  const drmModeModeInfo *drm_mode;
  MetaCrtcMode *crtc_mode;
  GPtrArray *array;
  float refresh_rate;
  unsigned i;
  unsigned max_hdisplay = 0;
  unsigned max_vdisplay = 0;
  float max_refresh_rate = 0.0;

  for (i = 0; i < output->n_modes; i++)
    {
      drm_mode = output->modes[i]->driver_private;
      refresh_rate = meta_calculate_drm_mode_refresh_rate (drm_mode);
      max_hdisplay = MAX (max_hdisplay, drm_mode->hdisplay);
      max_vdisplay = MAX (max_vdisplay, drm_mode->vdisplay);
      max_refresh_rate = MAX (max_refresh_rate, refresh_rate);
    }

  max_refresh_rate = MAX (max_refresh_rate, 60.0);
  max_refresh_rate *= (1 + SYNC_TOLERANCE);

  array = g_ptr_array_new ();
  if (max_hdisplay > max_vdisplay)
    {
      for (i = 0; i < G_N_ELEMENTS (meta_default_landscape_drm_mode_infos); i++)
        {
          drm_mode = &meta_default_landscape_drm_mode_infos[i];
          refresh_rate = meta_calculate_drm_mode_refresh_rate (drm_mode);
          if (drm_mode->hdisplay > max_hdisplay ||
              drm_mode->vdisplay > max_vdisplay ||
              refresh_rate > max_refresh_rate)
            continue;

          crtc_mode = meta_gpu_kms_get_mode_from_drm_mode (gpu_kms,
                                                           drm_mode);
          g_ptr_array_add (array, crtc_mode);
        }
    }
  else
    {
      for (i = 0; i < G_N_ELEMENTS (meta_default_portrait_drm_mode_infos); i++)
        {
          drm_mode = &meta_default_portrait_drm_mode_infos[i];
          refresh_rate = meta_calculate_drm_mode_refresh_rate (drm_mode);
          if (drm_mode->hdisplay > max_hdisplay ||
              drm_mode->vdisplay > max_vdisplay ||
              refresh_rate > max_refresh_rate)
            continue;

          crtc_mode = meta_gpu_kms_get_mode_from_drm_mode (gpu_kms,
                                                           drm_mode);
          g_ptr_array_add (array, crtc_mode);
        }
    }

  output->modes = g_renew (MetaCrtcMode *, output->modes,
                           output->n_modes + array->len);
  memcpy (output->modes + output->n_modes, array->pdata,
          array->len * sizeof (MetaCrtcMode *));
  output->n_modes += array->len;

  g_ptr_array_free (array, TRUE);
}

static int
compare_modes (const void *one,
               const void *two)
{
  MetaCrtcMode *a = *(MetaCrtcMode **) one;
  MetaCrtcMode *b = *(MetaCrtcMode **) two;

  if (a->width != b->width)
    return a->width > b->width ? -1 : 1;
  if (a->height != b->height)
    return a->height > b->height ? -1 : 1;
  if (a->refresh_rate != b->refresh_rate)
    return a->refresh_rate > b->refresh_rate ? -1 : 1;

  return g_strcmp0 (b->name, a->name);
}

static gboolean
init_output_modes (MetaOutput  *output,
                   MetaGpuKms  *gpu_kms,
                   GError     **error)
{
  MetaOutputKms *output_kms = output->driver_private;
  const MetaKmsConnectorState *connector_state;
  int i;

  connector_state =
    meta_kms_connector_get_current_state (output_kms->kms_connector);

  output->preferred_mode = NULL;

  output->n_modes = connector_state->n_modes;
  output->modes = g_new0 (MetaCrtcMode *, output->n_modes);
  for (i = 0; i < connector_state->n_modes; i++)
    {
      drmModeModeInfo *drm_mode = &connector_state->modes[i];
      MetaCrtcMode *crtc_mode;

      crtc_mode = meta_gpu_kms_get_mode_from_drm_mode (gpu_kms, drm_mode);
      output->modes[i] = crtc_mode;
      if (drm_mode->type & DRM_MODE_TYPE_PREFERRED)
        output->preferred_mode = output->modes[i];
    }

  /* FIXME: MSC feature bit? */
  /* Presume that if the output supports scaling, then we have
   * a panel fitter capable of adjusting any mode to suit.
   */
  if (connector_state->has_scaling)
    add_common_modes (output, gpu_kms);

  if (!output->modes)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "No modes available");
      return FALSE;
    }

  qsort (output->modes, output->n_modes,
         sizeof (MetaCrtcMode *), compare_modes);

  if (!output->preferred_mode)
    output->preferred_mode = output->modes[0];

  return TRUE;
}

MetaOutput *
meta_create_kms_output (MetaGpuKms        *gpu_kms,
                        MetaKmsConnector  *kms_connector,
                        MetaOutput        *old_output,
                        GError           **error)
{
  MetaGpu *gpu = META_GPU (gpu_kms);
  MetaOutput *output;
  MetaOutputKms *output_kms;
  const MetaKmsConnectorState *connector_state;
  uint32_t connector_id;
  GArray *crtcs;
  GList *l;
  uint32_t gpu_id;

  output = g_object_new (META_TYPE_OUTPUT, NULL);

  output_kms = g_slice_new0 (MetaOutputKms);
  output->driver_private = output_kms;
  output->driver_notify = (GDestroyNotify) meta_output_destroy_notify;

  output->gpu = gpu;
  output->name = g_strdup (meta_kms_connector_get_name (kms_connector));

  gpu_id = meta_gpu_kms_get_id (gpu_kms);
  connector_id = meta_kms_connector_get_id (kms_connector);
  output->winsys_id = ((uint64_t) gpu_id << 32) | connector_id;

  output_kms->kms_connector = kms_connector;

  connector_state = meta_kms_connector_get_current_state (kms_connector);

  output->panel_orientation_transform =
    connector_state->panel_orientation_transform;
  if (meta_monitor_transform_is_rotated (output->panel_orientation_transform))
    {
      output->width_mm = connector_state->height_mm;
      output->height_mm = connector_state->width_mm;
    }
  else
    {
      output->width_mm = connector_state->width_mm;
      output->height_mm = connector_state->height_mm;
    }

  if (!init_output_modes (output, gpu_kms, error))
    {
      g_object_unref (output);
      return NULL;
    }

  crtcs = g_array_new (FALSE, FALSE, sizeof (MetaCrtc *));

  for (l = meta_gpu_get_crtcs (gpu); l; l = l->next)
    {
      MetaCrtc *crtc = l->data;
      MetaKmsCrtc *kms_crtc = meta_crtc_kms_get_kms_crtc (crtc);
      uint32_t crtc_idx;

      crtc_idx = meta_kms_crtc_get_idx (kms_crtc);
      if (connector_state->common_possible_crtcs & (1 << crtc_idx))
        g_array_append_val (crtcs, crtc);
    }

  output->n_possible_crtcs = crtcs->len;
  output->possible_crtcs = (MetaCrtc **) g_array_free (crtcs, FALSE);

  if (connector_state->current_crtc_id)
    {
      for (l = meta_gpu_get_crtcs (gpu); l; l = l->next)
        {
          MetaCrtc *crtc = l->data;

          if (crtc->crtc_id == connector_state->current_crtc_id)
            {
              meta_output_assign_crtc (output, crtc);
              break;
            }
        }
    }
  else
    {
      meta_output_unassign_crtc (output);
    }

  if (old_output)
    {
      output->is_primary = old_output->is_primary;
      output->is_presentation = old_output->is_presentation;
    }
  else
    {
      output->is_primary = FALSE;
      output->is_presentation = FALSE;
    }

  output->suggested_x = connector_state->suggested_x;
  output->suggested_y = connector_state->suggested_y;
  output->hotplug_mode_update = connector_state->hotplug_mode_update;
  output->supports_underscanning =
    meta_kms_connector_is_underscanning_supported (kms_connector);
  output->supports_hdr_metadata =
    meta_kms_connector_supports_hdr_metadata (kms_connector);
  output->supports_bt2020_colorspace =
    meta_kms_connector_supports_bt2020_colorspace (kms_connector);
  if (connector_state->max_bpc.supported)
    {
      output->max_bpc_min = connector_state->max_bpc.min_value;
      output->max_bpc_max = connector_state->max_bpc.max_value;
    }

  meta_output_parse_edid (output, connector_state->edid_data);

  output->connector_type = meta_kms_connector_get_connector_type (kms_connector);

  output->tile_info = connector_state->tile_info;

  /* FIXME: backlight is a very driver specific thing unfortunately,
     every DDX does its own thing, and the dumb KMS API does not include it.

     For example, xf86-video-intel has a list of paths to probe in /sys/class/backlight
     (one for each major HW maker, and then some).
     We can't do the same because we're not root.
     It might be best to leave backlight out of the story and rely on the setuid
     helper in gnome-settings-daemon.
     */
  output->backlight_min = 0;
  output->backlight_max = 0;
  output->backlight = -1;

  return output;
}
