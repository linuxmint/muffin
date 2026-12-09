/*
 * HDR output configuration.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "config.h"

#include "backends/meta-hdr.h"

#include <gio/gio.h>
#include <string.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-monitor-manager-private.h"
#include "backends/meta-renderer-view.h"
#include "backends/meta-renderer.h"

#define MUFFIN_SCHEMA "org.cinnamon.muffin"
#define KEY_HDR_MONITORS "hdr-monitors"
#define KEY_HDR_SDR_WHITE "hdr-sdr-white"

typedef struct
{
  GSettings *settings;

  /* Environment overrides, for tests. */
  gboolean env_set;
  gboolean env_disabled;
  gboolean env_all_outputs;
  char **env_connectors;
  float env_sdr_white;
} MetaHdrConfig;

static MetaHdrConfig *get_config (void);

/* Monitors are named as in the DisplayConfig D-Bus interface, and not by
 * connector, so that the choice follows the monitor from port to port. */
static gboolean
meta_hdr_monitor_is_listed (GSettings  *settings,
                            MetaOutput *output)
{
  g_auto (GStrv) monitors = NULL;
  g_autofree char *id = NULL;

  id = g_strdup_printf ("%s:%s:%s",
                        output->vendor ? output->vendor : "",
                        output->product ? output->product : "",
                        output->serial ? output->serial : "");
  monitors = g_settings_get_strv (settings, KEY_HDR_MONITORS);

  return g_strv_contains ((const char * const *) monitors, id);
}

static void
on_hdr_monitors_changed (GSettings  *settings,
                        const char *key,
                        gpointer    user_data)
{
  MetaBackend *backend = meta_get_backend ();
  MetaMonitorManager *monitor_manager;

  if (!backend)
    return;

  /* The views are rebuilt and the CRTCs set again: that is where the
   * output encoding and the connector properties are chosen. */
  monitor_manager = meta_backend_get_monitor_manager (backend);
  meta_monitor_manager_reapply_current_config (monitor_manager);
}

static void
on_hdr_sdr_white_changed (GSettings  *settings,
                          const char *key,
                          gpointer    user_data)
{
  MetaBackend *backend = meta_get_backend ();
  float sdr_white = meta_hdr_get_sdr_white_level ();
  MetaRenderer *renderer;
  GList *l;

  if (!backend)
    return;

  /* Only the blit to the onscreen changes: no mode set, so the brightness
   * follows the slider without the screen going blank. */
  renderer = meta_backend_get_renderer (backend);
  for (l = meta_renderer_get_views (renderer); l; l = l->next)
    {
      MetaRendererView *view = l->data;

      if (meta_renderer_view_get_hdr_sdr_white (view) > 0.0f)
        g_object_set (view, "hdr-sdr-white", sdr_white, NULL);
    }

  clutter_actor_queue_redraw (meta_backend_get_stage (backend));
}

static void
read_environment (MetaHdrConfig *config)
{
  const char *outputs = g_getenv ("MUFFIN_HDR");
  const char *white = g_getenv ("MUFFIN_HDR_SDR_WHITE");

  if (white && *white)
    {
      char *end = NULL;
      double value = g_ascii_strtod (white, &end);

      if (end != white && value >= 80.0 && value <= 1000.0)
        config->env_sdr_white = (float) value;
      else
        g_warning ("MUFFIN_HDR_SDR_WHITE=%s ignored, it must be between "
                   "80 and 1000", white);
    }

  if (!outputs || !*outputs)
    return;

  config->env_set = TRUE;
  if (strcmp (outputs, "0") == 0)
    config->env_disabled = TRUE;
  else if (strcmp (outputs, "1") == 0 || strcmp (outputs, "all") == 0)
    config->env_all_outputs = TRUE;
  else
    config->env_connectors = g_strsplit (outputs, ",", -1);
}

static MetaHdrConfig *
get_config (void)
{
  static MetaHdrConfig config;
  static gsize initialized = 0;

  if (g_once_init_enter (&initialized))
    {
      GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
      g_autoptr (GSettingsSchema) schema = NULL;

      read_environment (&config);

      if (source)
        schema = g_settings_schema_source_lookup (source, MUFFIN_SCHEMA, TRUE);

      if (schema && g_settings_schema_has_key (schema, KEY_HDR_MONITORS))
        {
          config.settings = g_settings_new (MUFFIN_SCHEMA);
          g_signal_connect (config.settings, "changed::" KEY_HDR_MONITORS,
                            G_CALLBACK (on_hdr_monitors_changed), NULL);
          g_signal_connect (config.settings, "changed::" KEY_HDR_SDR_WHITE,
                            G_CALLBACK (on_hdr_sdr_white_changed), NULL);
        }

      g_once_init_leave (&initialized, 1);
    }

  return &config;
}

float
meta_hdr_get_sdr_white_level (void)
{
  MetaHdrConfig *config = get_config ();

  if (config->env_sdr_white > 0.0f)
    return config->env_sdr_white;

  if (config->settings)
    return (float) g_settings_get_double (config->settings, KEY_HDR_SDR_WHITE);

  return META_HDR_DEFAULT_SDR_WHITE;
}

gboolean
meta_output_can_drive_hdr (MetaOutput *output)
{
  return output->hdr_caps.supports_pq &&
         output->supports_hdr_metadata &&
         output->supports_bt2020_colorspace;
}

gboolean
meta_hdr_is_requested_for_output (MetaOutput *output)
{
  MetaHdrConfig *config = get_config ();
  const char *name = meta_output_get_name (output);

  if (config->env_set)
    {
      if (config->env_disabled)
        return FALSE;
      if (config->env_all_outputs)
        return TRUE;
      return name &&
             g_strv_contains ((const char * const *) config->env_connectors,
                              name);
    }

  if (!config->settings)
    return FALSE;

  return meta_hdr_monitor_is_listed (config->settings, output);
}
