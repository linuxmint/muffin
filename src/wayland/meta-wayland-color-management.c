/*
 * wp_color_management_v1
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * Only what the compositor can show correctly is offered: parametric image
 * descriptions with sRGB or BT.2020 primaries, and an SDR transfer function
 * or PQ. That covers HDR10 games (Vulkan VK_COLOR_SPACE_HDR10_ST2084_EXT
 * through Mesa's WSI) and HDR video players.
 */

#include "config.h"

#include "wayland/meta-wayland-color-management.h"

#include <glib.h>

#include "backends/meta-hdr.h"
#include "backends/meta-logical-monitor.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-monitor.h"
#include "backends/meta-output.h"
#include "wayland/meta-wayland-outputs.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-versions.h"

#include "color-management-v1-server-protocol.h"

/* Version 1: Mesa's Vulkan WSI binds version 1, and version 2 only adds
 * identities on 64 bits and image description references. */
#define META_WP_COLOR_MANAGER_V1_VERSION 1

/* Chromaticities in the protocol's unit, 1 / 1 000 000. */
#define CIE(v) ((int32_t) ((v) * 1000000.0 + 0.5))

typedef struct
{
  int32_t r_x, r_y, g_x, g_y, b_x, b_y, w_x, w_y;
} Primaries;

static const Primaries srgb_primaries = {
  CIE (0.640), CIE (0.330), CIE (0.300), CIE (0.600),
  CIE (0.150), CIE (0.060), CIE (0.3127), CIE (0.3290),
};

static const Primaries bt2020_primaries = {
  CIE (0.708), CIE (0.292), CIE (0.170), CIE (0.797),
  CIE (0.131), CIE (0.046), CIE (0.3127), CIE (0.3290),
};

typedef enum
{
  DESCRIPTION_STATE_READY,
  DESCRIPTION_STATE_FAILED,
} DescriptionState;

typedef struct
{
  DescriptionState state;
  MetaWaylandColorEncoding encoding;
  /* Only descriptions made by the compositor can be queried. */
  gboolean has_information;
} ImageDescription;

typedef struct
{
  gboolean tf_set;
  uint32_t tf;
  gboolean primaries_set;
  uint32_t primaries;
  gboolean luminances_set;
  gboolean mastering_primaries_set;
  gboolean mastering_luminance_set;
  gboolean max_cll_set;
  gboolean max_fall_set;
} ParamsCreator;

typedef struct
{
  MetaWaylandCompositor *compositor;
  /* wp_color_management_output_v1 and _surface_feedback_v1 resources, to
   * tell them when HDR is turned on or off. */
  GList *output_resources;
  GList *feedback_resources;
  gboolean hdr_active;
} MetaWaylandColorManagement;

static MetaWaylandColorManagement *color_management;

static uint32_t next_identity = 1000;

/* Identities of the descriptions the compositor hands out. */
#define IDENTITY_PREFERRED_SDR 1
#define IDENTITY_PREFERRED_HDR 2

static MetaOutput *
find_hdr_output (void)
{
  MetaMonitorManager *monitor_manager = meta_monitor_manager_get ();
  GList *l;

  if (!monitor_manager)
    return NULL;

  for (l = meta_monitor_manager_get_logical_monitors (monitor_manager);
       l; l = l->next)
    {
      MetaLogicalMonitor *logical_monitor = l->data;
      GList *m;

      for (m = meta_logical_monitor_get_monitors (logical_monitor);
           m; m = m->next)
        {
          MetaOutput *output = meta_monitor_get_main_output (m->data);

          if (meta_output_can_drive_hdr (output) &&
              meta_hdr_is_requested_for_output (output))
            return output;
        }
    }

  return NULL;
}

gboolean
meta_wayland_color_management_is_hdr_active (void)
{
  return find_hdr_output () != NULL;
}

/* wp_image_description_info_v1 */

static void
send_primaries (struct wl_resource *info,
                const Primaries    *p,
                gboolean            target)
{
  if (target)
    wp_image_description_info_v1_send_target_primaries (info,
                                                         p->r_x, p->r_y,
                                                         p->g_x, p->g_y,
                                                         p->b_x, p->b_y,
                                                         p->w_x, p->w_y);
  else
    wp_image_description_info_v1_send_primaries (info,
                                                 p->r_x, p->r_y,
                                                 p->g_x, p->g_y,
                                                 p->b_x, p->b_y,
                                                 p->w_x, p->w_y);
}

static void
send_information (struct wl_resource     *info,
                  const ImageDescription *description)
{
  if (description->encoding == META_WAYLAND_COLOR_ENCODING_PQ_BT2020)
    {
      MetaOutput *output = find_hdr_output ();
      float sdr_white = meta_hdr_get_sdr_white_level ();
      float max_luminance = 1000.0f;
      float max_frame_avg = 0.0f;
      float min_luminance = 0.0f;

      if (output && output->hdr_caps.max_luminance > 0.0f)
        {
          max_luminance = output->hdr_caps.max_luminance;
          max_frame_avg = output->hdr_caps.max_frame_avg_luminance;
          min_luminance = output->hdr_caps.min_luminance;
        }

      send_primaries (info, &bt2020_primaries, FALSE);
      wp_image_description_info_v1_send_primaries_named (info,
        WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
      wp_image_description_info_v1_send_tf_named (info,
        WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
      /* PQ: the luminance range is fixed by the transfer function; the
       * reference white is where SDR white is shown. */
      wp_image_description_info_v1_send_luminances (info, 50, 10000,
                                                    (uint32_t) (sdr_white + 0.5f));
      /* The monitor covers about DCI-P3, but its exact gamut is not kept;
       * BT.2020 is a safe upper bound for tone mapping. */
      send_primaries (info, &bt2020_primaries, TRUE);
      wp_image_description_info_v1_send_target_luminance (info,
        (uint32_t) (min_luminance * 10000.0f + 0.5f),
        (uint32_t) (max_luminance + 0.5f));
      wp_image_description_info_v1_send_target_max_cll (info,
        (uint32_t) (max_luminance + 0.5f));
      if (max_frame_avg > 0.0f)
        wp_image_description_info_v1_send_target_max_fall (info,
          (uint32_t) (max_frame_avg + 0.5f));
    }
  else
    {
      send_primaries (info, &srgb_primaries, FALSE);
      wp_image_description_info_v1_send_primaries_named (info,
        WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
      wp_image_description_info_v1_send_tf_named (info,
        WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
      wp_image_description_info_v1_send_luminances (info, 2000, 80, 80);
      send_primaries (info, &srgb_primaries, TRUE);
      wp_image_description_info_v1_send_target_luminance (info, 2000, 80);
    }

  wp_image_description_info_v1_send_done (info);
  wl_resource_destroy (info);
}

/* wp_image_description_v1 */

static void
image_description_destructor (struct wl_resource *resource)
{
  g_free (wl_resource_get_user_data (resource));
}

static void
image_description_destroy (struct wl_client   *client,
                           struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
image_description_get_information (struct wl_client   *client,
                                   struct wl_resource *resource,
                                   uint32_t            id)
{
  ImageDescription *description = wl_resource_get_user_data (resource);
  struct wl_resource *info;

  if (description->state != DESCRIPTION_STATE_READY)
    {
      wl_resource_post_error (resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY,
                              "image description is not ready");
      return;
    }

  if (!description->has_information)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                              "only compositor made image descriptions can "
                              "be queried");
      return;
    }

  info = wl_resource_create (client, &wp_image_description_info_v1_interface,
                             wl_resource_get_version (resource), id);
  send_information (info, description);
}

static const struct wp_image_description_v1_interface
image_description_interface = {
  image_description_destroy,
  image_description_get_information,
};

static struct wl_resource *
create_image_description (struct wl_client         *client,
                          int                       version,
                          uint32_t                  id,
                          MetaWaylandColorEncoding  encoding,
                          gboolean                  has_information)
{
  ImageDescription *description;
  struct wl_resource *resource;

  description = g_new0 (ImageDescription, 1);
  description->state = DESCRIPTION_STATE_READY;
  description->encoding = encoding;
  description->has_information = has_information;

  resource = wl_resource_create (client, &wp_image_description_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource, &image_description_interface,
                                  description, image_description_destructor);
  return resource;
}

static MetaWaylandColorEncoding
get_preferred_encoding (void)
{
  return meta_wayland_color_management_is_hdr_active () ?
         META_WAYLAND_COLOR_ENCODING_PQ_BT2020 :
         META_WAYLAND_COLOR_ENCODING_SDR;
}

static uint32_t
get_preferred_identity (void)
{
  return meta_wayland_color_management_is_hdr_active () ?
         IDENTITY_PREFERRED_HDR : IDENTITY_PREFERRED_SDR;
}

static void
send_preferred_description (struct wl_client   *client,
                            struct wl_resource *parent,
                            uint32_t            id)
{
  struct wl_resource *resource;

  resource = create_image_description (client,
                                       wl_resource_get_version (parent), id,
                                       get_preferred_encoding (), TRUE);
  wp_image_description_v1_send_ready (resource, get_preferred_identity ());
}

/* wp_image_description_creator_params_v1 */

static void
params_creator_destructor (struct wl_resource *resource)
{
  g_free (wl_resource_get_user_data (resource));
}

static gboolean
is_supported_tf (uint32_t tf)
{
  switch (tf)
    {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
      return TRUE;
    default:
      return FALSE;
    }
}

static gboolean
is_known_tf (uint32_t tf)
{
  return tf >= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886 &&
         tf <= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG;
}

static gboolean
is_known_primaries (uint32_t primaries)
{
  return primaries >= WP_COLOR_MANAGER_V1_PRIMARIES_SRGB &&
         primaries <= WP_COLOR_MANAGER_V1_PRIMARIES_ADOBE_RGB;
}

static void
params_creator_create (struct wl_client   *client,
                       struct wl_resource *resource,
                       uint32_t            id)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);
  struct wl_resource *description_resource;
  ImageDescription *description;
  const char *unsupported = NULL;

  if (!params->tf_set || !params->primaries_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
                              "transfer function and primaries are required");
      return;
    }

  description_resource =
    create_image_description (client, wl_resource_get_version (resource), id,
                              META_WAYLAND_COLOR_ENCODING_SDR, FALSE);
  description = wl_resource_get_user_data (description_resource);

  if (params->tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ)
    {
      if (params->primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020)
        description->encoding = META_WAYLAND_COLOR_ENCODING_PQ_BT2020;
      else
        unsupported = "PQ is only supported with BT.2020 primaries";
    }
  else if (!is_supported_tf (params->tf))
    {
      unsupported = "unsupported transfer function";
    }
  else if (params->primaries != WP_COLOR_MANAGER_V1_PRIMARIES_SRGB)
    {
      unsupported = "SDR content is only supported with sRGB primaries";
    }

  if (unsupported)
    {
      description->state = DESCRIPTION_STATE_FAILED;
      wp_image_description_v1_send_failed (description_resource,
                                           WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                           unsupported);
    }
  else
    {
      wp_image_description_v1_send_ready (description_resource,
                                          next_identity++);
    }

  /* create is a destructor request. */
  wl_resource_destroy (resource);
}

static void
params_creator_set_tf_named (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            tf)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->tf_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "transfer function already set");
      return;
    }

  if (!is_known_tf (tf))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                              "unknown transfer function %u", tf);
      return;
    }

  /* Known but not advertised: the protocol makes that an error too. */
  if (!is_supported_tf (tf))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                              "transfer function %u is not supported", tf);
      return;
    }

  params->tf_set = TRUE;
  params->tf = tf;
}

static void
params_creator_set_tf_power (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            eexp)
{
  wl_resource_post_error (resource,
                          WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                          "set_tf_power is not supported");
}

static void
params_creator_set_primaries_named (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            primaries)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->primaries_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "primaries already set");
      return;
    }

  if (!is_known_primaries (primaries) ||
      (primaries != WP_COLOR_MANAGER_V1_PRIMARIES_SRGB &&
       primaries != WP_COLOR_MANAGER_V1_PRIMARIES_BT2020))
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                              "primaries %u are not supported", primaries);
      return;
    }

  params->primaries_set = TRUE;
  params->primaries = primaries;
}

static void
params_creator_set_primaries (struct wl_client   *client,
                              struct wl_resource *resource,
                              int32_t r_x, int32_t r_y,
                              int32_t g_x, int32_t g_y,
                              int32_t b_x, int32_t b_y,
                              int32_t w_x, int32_t w_y)
{
  wl_resource_post_error (resource,
                          WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
                          "set_primaries is not supported");
}

static void
params_creator_set_luminances (struct wl_client   *client,
                               struct wl_resource *resource,
                               uint32_t            min_lum,
                               uint32_t            max_lum,
                               uint32_t            reference_lum)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->luminances_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "luminances already set");
      return;
    }

  /* min_lum is in 0.0001 cd/m², the others in cd/m². */
  if ((double) max_lum <= min_lum / 10000.0 ||
      (double) reference_lum <= min_lum / 10000.0)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                              "maximum and reference luminance must be above "
                              "the minimum");
      return;
    }

  /* Accepted and ignored: SDR content keeps the user's SDR white, and PQ
   * is absolute. */
  params->luminances_set = TRUE;
}

static void
params_creator_set_mastering_display_primaries (struct wl_client   *client,
                                                struct wl_resource *resource,
                                                int32_t r_x, int32_t r_y,
                                                int32_t g_x, int32_t g_y,
                                                int32_t b_x, int32_t b_y,
                                                int32_t w_x, int32_t w_y)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->mastering_primaries_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "mastering display primaries already set");
      return;
    }

  /* Accepted and ignored: the content is shown as is, the monitor does the
   * tone mapping. */
  params->mastering_primaries_set = TRUE;
}

static void
params_creator_set_mastering_luminance (struct wl_client   *client,
                                        struct wl_resource *resource,
                                        uint32_t            min_lum,
                                        uint32_t            max_lum)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->mastering_luminance_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "mastering luminance already set");
      return;
    }

  if ((double) max_lum <= min_lum / 10000.0)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                              "maximum mastering luminance must be above the "
                              "minimum");
      return;
    }

  params->mastering_luminance_set = TRUE;
}

static void
params_creator_set_max_cll (struct wl_client   *client,
                            struct wl_resource *resource,
                            uint32_t            max_cll)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->max_cll_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "max_cll already set");
      return;
    }

  params->max_cll_set = TRUE;
}

static void
params_creator_set_max_fall (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            max_fall)
{
  ParamsCreator *params = wl_resource_get_user_data (resource);

  if (params->max_fall_set)
    {
      wl_resource_post_error (resource,
                              WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                              "max_fall already set");
      return;
    }

  params->max_fall_set = TRUE;
}

static const struct wp_image_description_creator_params_v1_interface
params_creator_interface = {
  params_creator_create,
  params_creator_set_tf_named,
  params_creator_set_tf_power,
  params_creator_set_primaries_named,
  params_creator_set_primaries,
  params_creator_set_luminances,
  params_creator_set_mastering_display_primaries,
  params_creator_set_mastering_luminance,
  params_creator_set_max_cll,
  params_creator_set_max_fall,
};

/* wp_color_management_output_v1 */

static void
output_resource_destructor (struct wl_resource *resource)
{
  if (color_management)
    color_management->output_resources =
      g_list_remove (color_management->output_resources, resource);
}

static void
output_destroy (struct wl_client   *client,
                struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
output_get_image_description (struct wl_client   *client,
                              struct wl_resource *resource,
                              uint32_t            id)
{
  send_preferred_description (client, resource, id);
}

static const struct wp_color_management_output_v1_interface
output_interface = {
  output_destroy,
  output_get_image_description,
};

/* wp_color_management_surface_v1 */

static void
on_color_surface_destroyed (MetaWaylandSurface *surface)
{
  if (surface->color.resource)
    wl_resource_set_user_data (surface->color.resource, NULL);
  surface->color.resource = NULL;
}

static void
color_surface_destructor (struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    return;

  g_clear_signal_handler (&surface->color.destroy_handler_id, surface);
  surface->color.resource = NULL;

  /* Destroying the object unsets the image description, on next commit. */
  pending = meta_wayland_surface_get_pending_state (surface);
  pending->has_new_color_encoding = TRUE;
  pending->color_encoding = META_WAYLAND_COLOR_ENCODING_SDR;
}

static void
color_surface_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
color_surface_set_image_description (struct wl_client   *client,
                                     struct wl_resource *resource,
                                     struct wl_resource *description_resource,
                                     uint32_t            render_intent)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  ImageDescription *description =
    wl_resource_get_user_data (description_resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                              "the wl_surface no longer exists");
      return;
    }

  if (render_intent != WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                              "only the perceptual render intent is supported");
      return;
    }

  if (description->state != DESCRIPTION_STATE_READY)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
                              "image description is not ready");
      return;
    }

  pending = meta_wayland_surface_get_pending_state (surface);
  pending->has_new_color_encoding = TRUE;
  pending->color_encoding = description->encoding;
}

static void
color_surface_unset_image_description (struct wl_client   *client,
                                       struct wl_resource *resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (resource);
  MetaWaylandSurfaceState *pending;

  if (!surface)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                              "the wl_surface no longer exists");
      return;
    }

  pending = meta_wayland_surface_get_pending_state (surface);
  pending->has_new_color_encoding = TRUE;
  pending->color_encoding = META_WAYLAND_COLOR_ENCODING_SDR;
}

static const struct wp_color_management_surface_v1_interface
color_surface_interface = {
  color_surface_destroy,
  color_surface_set_image_description,
  color_surface_unset_image_description,
};

/* wp_color_management_surface_feedback_v1 */

static void
feedback_resource_destructor (struct wl_resource *resource)
{
  if (color_management)
    color_management->feedback_resources =
      g_list_remove (color_management->feedback_resources, resource);
}

static void
feedback_destroy (struct wl_client   *client,
                  struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
feedback_get_preferred (struct wl_client   *client,
                        struct wl_resource *resource,
                        uint32_t            id)
{
  send_preferred_description (client, resource, id);
}

static const struct wp_color_management_surface_feedback_v1_interface
feedback_interface = {
  feedback_destroy,
  feedback_get_preferred,
  feedback_get_preferred, /* get_preferred_parametric: ours always is */
};

/* wp_color_manager_v1 */

static void
color_manager_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
color_manager_get_output (struct wl_client   *client,
                          struct wl_resource *resource,
                          uint32_t            id,
                          struct wl_resource *output_resource)
{
  struct wl_resource *output;

  output = wl_resource_create (client, &wp_color_management_output_v1_interface,
                               wl_resource_get_version (resource), id);
  wl_resource_set_implementation (output, &output_interface, NULL,
                                  output_resource_destructor);
  color_management->output_resources =
    g_list_prepend (color_management->output_resources, output);
}

static void
color_manager_get_surface (struct wl_client   *client,
                           struct wl_resource *resource,
                           uint32_t            id,
                           struct wl_resource *surface_resource)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  struct wl_resource *color_surface;

  if (surface->color.resource)
    {
      wl_resource_post_error (resource,
                              WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                              "the surface already has a color management "
                              "surface object");
      return;
    }

  color_surface =
    wl_resource_create (client, &wp_color_management_surface_v1_interface,
                        wl_resource_get_version (resource), id);
  wl_resource_set_implementation (color_surface, &color_surface_interface,
                                  surface, color_surface_destructor);

  surface->color.resource = color_surface;
  surface->color.destroy_handler_id =
    g_signal_connect (surface, "destroy",
                      G_CALLBACK (on_color_surface_destroyed), NULL);
}

static void
color_manager_get_surface_feedback (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            id,
                                    struct wl_resource *surface_resource)
{
  struct wl_resource *feedback;

  feedback =
    wl_resource_create (client,
                        &wp_color_management_surface_feedback_v1_interface,
                        wl_resource_get_version (resource), id);
  wl_resource_set_implementation (feedback, &feedback_interface, NULL,
                                  feedback_resource_destructor);
  color_management->feedback_resources =
    g_list_prepend (color_management->feedback_resources, feedback);
}

static void
color_manager_create_icc_creator (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  uint32_t            id)
{
  wl_resource_post_error (resource,
                          WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                          "ICC profiles are not supported");
}

static void
color_manager_create_parametric_creator (struct wl_client   *client,
                                         struct wl_resource *resource,
                                         uint32_t            id)
{
  struct wl_resource *creator;

  creator =
    wl_resource_create (client,
                        &wp_image_description_creator_params_v1_interface,
                        wl_resource_get_version (resource), id);
  wl_resource_set_implementation (creator, &params_creator_interface,
                                  g_new0 (ParamsCreator, 1),
                                  params_creator_destructor);
}

static void
color_manager_create_windows_scrgb (struct wl_client   *client,
                                    struct wl_resource *resource,
                                    uint32_t            id)
{
  wl_resource_post_error (resource,
                          WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                          "windows scRGB is not supported");
}

static const struct wp_color_manager_v1_interface color_manager_interface = {
  color_manager_destroy,
  color_manager_get_output,
  color_manager_get_surface,
  color_manager_get_surface_feedback,
  color_manager_create_icc_creator,
  color_manager_create_parametric_creator,
  color_manager_create_windows_scrgb,
};

static void
bind_color_manager (struct wl_client *client,
                    void             *data,
                    uint32_t          version,
                    uint32_t          id)
{
  struct wl_resource *resource;

  resource = wl_resource_create (client, &wp_color_manager_v1_interface,
                                 version, id);
  wl_resource_set_implementation (resource, &color_manager_interface,
                                  data, NULL);

  wp_color_manager_v1_send_supported_intent (resource,
    WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);

  wp_color_manager_v1_send_supported_feature (resource,
    WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
  wp_color_manager_v1_send_supported_feature (resource,
    WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES);
  wp_color_manager_v1_send_supported_feature (resource,
    WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES);

  wp_color_manager_v1_send_supported_tf_named (resource,
    WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
  wp_color_manager_v1_send_supported_tf_named (resource,
    WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
  wp_color_manager_v1_send_supported_tf_named (resource,
    WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);

  wp_color_manager_v1_send_supported_primaries_named (resource,
    WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  wp_color_manager_v1_send_supported_primaries_named (resource,
    WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);

  wp_color_manager_v1_send_done (resource);
}

static void
on_monitors_changed (MetaMonitorManager *monitor_manager,
                     gpointer            user_data)
{
  gboolean hdr_active = meta_wayland_color_management_is_hdr_active ();
  GList *l;

  if (hdr_active == color_management->hdr_active)
    return;

  color_management->hdr_active = hdr_active;

  for (l = color_management->output_resources; l; l = l->next)
    wp_color_management_output_v1_send_image_description_changed (l->data);

  for (l = color_management->feedback_resources; l; l = l->next)
    wp_color_management_surface_feedback_v1_send_preferred_changed (l->data,
      get_preferred_identity ());
}

void
meta_wayland_init_color_management (MetaWaylandCompositor *compositor)
{
  color_management = g_new0 (MetaWaylandColorManagement, 1);
  color_management->compositor = compositor;
  color_management->hdr_active = meta_wayland_color_management_is_hdr_active ();

  if (wl_global_create (compositor->wayland_display,
                        &wp_color_manager_v1_interface,
                        META_WP_COLOR_MANAGER_V1_VERSION,
                        color_management,
                        bind_color_manager) == NULL)
    g_error ("Failed to register a global wp_color_manager_v1 object");

  if (meta_monitor_manager_get ())
    g_signal_connect (meta_monitor_manager_get (), "monitors-changed",
                      G_CALLBACK (on_monitors_changed), NULL);
}
