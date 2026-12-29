/*
 * Clutter.
 *
 * An OpenGL based 'interactive canvas' library.
 *
 * Copyright (C) 2007,2008,2009,2010,2011  Intel Corporation.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.

 * Authors:
 *  Matthew Allum
 *  Robert Bragg
 *  Neil Roberts
 *  Emmanuele Bassi
 */

#include "clutter-build-config.h"

#define CLUTTER_ENABLE_EXPERIMENTAL_API

#include "clutter-config.h"

#include "clutter-stage-cogl.h"

#include <stdlib.h>
#include <math.h>

#include "clutter-actor-private.h"
#include "clutter-backend-private.h"
#include "clutter-damage-history.h"
#include "clutter-debug.h"
#include "clutter-event.h"
#include "clutter-enum-types.h"
#include "clutter-feature.h"
#include "clutter-main.h"
#include "clutter-private.h"
#include "clutter-stage-private.h"
#include "clutter-stage-view-private.h"

#define MAX_STACK_RECTS 256
#define TRIPLE_BUFFERING_COOLDOWN_BASE_US (G_USEC_PER_SEC)
#define TRIPLE_BUFFERING_COOLDOWN_MAX_US (16 * G_USEC_PER_SEC)
#define TRIPLE_BUFFERING_PROBE_VERIFY_FRAMES 2

typedef struct _ClutterStageViewCoglPrivate
{
  /* Damage history, in stage view render target framebuffer coordinate space.
   */
  ClutterDamageHistory *damage_history;
} ClutterStageViewCoglPrivate;

G_DEFINE_TYPE_WITH_PRIVATE (ClutterStageViewCogl, clutter_stage_view_cogl,
                            CLUTTER_TYPE_STAGE_VIEW)

static void
clutter_stage_window_iface_init (ClutterStageWindowInterface *iface);

G_DEFINE_TYPE_WITH_CODE (ClutterStageCogl,
                         _clutter_stage_cogl,
                         G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (CLUTTER_TYPE_STAGE_WINDOW,
                                                clutter_stage_window_iface_init));

enum
{
  PROP_0,
  PROP_WRAPPER,
  PROP_BACKEND,
  PROP_LAST
};

static void
clutter_stage_cogl_schedule_update (ClutterStageWindow *stage_window,
                                    gint                sync_delay);

static void
clutter_stage_cogl_unrealize (ClutterStageWindow *stage_window)
{
  CLUTTER_NOTE (BACKEND, "Unrealizing Cogl stage [%p]", stage_window);
}

static void
clutter_stage_cogl_set_triple_buffering_active (ClutterStageCogl *stage_cogl,
                                                gboolean          active,
                                                const char       *reason)
{
  if (stage_cogl->triple_buffering_active == active)
    return;

  stage_cogl->triple_buffering_active = active;
  stage_cogl->on_time_elapsed_us = 0;

  if (active && stage_cogl->probe_verify_frames_remaining > 0)
    {
      stage_cogl->probe_verify_frames_remaining = 0;
      stage_cogl->triple_buffering_cooldown_us =
        MIN (stage_cogl->triple_buffering_cooldown_us * 2,
             TRIPLE_BUFFERING_COOLDOWN_MAX_US);
    }

  if (stage_cogl->debug_triple_buffering)
    {
      g_message ("Dynamic triple buffering %s (reason=%s, pending_swaps=%d, "
                 "cooldown_ms=%" G_GINT64_FORMAT ", "
                 "double=%" G_GUINT64_FORMAT ", triple=%" G_GUINT64_FORMAT ", "
                 "full_redraw_fallbacks=%" G_GUINT64_FORMAT ")",
                 active ? "2 -> 3" : "3 -> 2",
                 reason,
                 stage_cogl->pending_swaps,
                 stage_cogl->triple_buffering_cooldown_us / 1000,
                 stage_cogl->frames_double_buffered,
                 stage_cogl->frames_triple_buffered,
                 stage_cogl->full_redraw_fallbacks);
    }
}

void
_clutter_stage_cogl_reset_triple_buffering (ClutterStageCogl *stage_cogl)
{
  stage_cogl->triple_buffering_probe_double = FALSE;
  stage_cogl->probe_verify_frames_remaining = 0;
  stage_cogl->on_time_elapsed_us = 0;
  stage_cogl->triple_buffering_cooldown_us = TRIPLE_BUFFERING_COOLDOWN_BASE_US;
  stage_cogl->debug_fps_window_start_us = 0;
  stage_cogl->debug_fps_max_delta_us = 0;
  stage_cogl->debug_fps_frames = 0;
  stage_cogl->debug_fps_triple_frames = 0;
  stage_cogl->last_update_time = -1;
  clutter_stage_cogl_set_triple_buffering_active (stage_cogl,
                                                  FALSE,
                                                  "views_rebuilt");
}

void
_clutter_stage_cogl_note_swap_submitted (ClutterStageCogl *stage_cogl)
{
  g_warn_if_fail (stage_cogl->pending_swaps < 2);

  stage_cogl->pending_swaps++;
  if (stage_cogl->pending_swaps >= 2)
    {
      stage_cogl->frames_triple_buffered++;
      clutter_stage_cogl_set_triple_buffering_active (stage_cogl,
                                                      TRUE,
                                                      "pending_flip_at_deadline");
    }
  else
    {
      stage_cogl->frames_double_buffered++;
    }
}

static gboolean
is_valid_refresh_rate (float refresh_rate)
{
  double interval_us;

  if (!isfinite (refresh_rate) || refresh_rate < 1.0f || refresh_rate >= (float) G_USEC_PER_SEC)
    return FALSE;

  interval_us = 0.5 + (double) G_USEC_PER_SEC / refresh_rate;
  return isfinite (interval_us) && interval_us >= 1.0 && interval_us < (double) G_MAXINT64;
}

static gint64
clutter_stage_cogl_get_refresh_interval (ClutterStageCogl *stage_cogl)
{
  float refresh_rate;
  double interval_us;

  refresh_rate = stage_cogl->refresh_rate;
  if (!is_valid_refresh_rate (refresh_rate))
    refresh_rate = clutter_get_default_frame_rate ();

  interval_us = 0.5 + (double) G_USEC_PER_SEC / refresh_rate;
  if (!isfinite (interval_us) || interval_us < 1.0 || interval_us >= (double) G_MAXINT64)
    return 0;

  return (gint64) interval_us;
}

static void
clutter_stage_cogl_update_debug_fps (ClutterStageCogl *stage_cogl,
                                     gint64            prev_presentation_time)
{
  gint64 presentation_time = stage_cogl->last_presentation_time;
  gint64 delta_us;
  gint64 elapsed_us;

  if (!stage_cogl->debug_triple_buffering)
    return;

  if (presentation_time <= 0 ||
      prev_presentation_time <= 0 ||
      presentation_time <= prev_presentation_time)
    {
      stage_cogl->debug_fps_window_start_us = presentation_time;
      stage_cogl->debug_fps_max_delta_us = 0;
      stage_cogl->debug_fps_frames = 0;
      stage_cogl->debug_fps_triple_frames = 0;
      return;
    }

  delta_us = presentation_time - prev_presentation_time;
  if (delta_us > G_USEC_PER_SEC)
    {
      stage_cogl->debug_fps_window_start_us = presentation_time;
      stage_cogl->debug_fps_max_delta_us = 0;
      stage_cogl->debug_fps_frames = 0;
      stage_cogl->debug_fps_triple_frames = 0;
      return;
    }

  if (stage_cogl->debug_fps_window_start_us <= 0)
    stage_cogl->debug_fps_window_start_us = prev_presentation_time;

  stage_cogl->debug_fps_frames++;
  if (stage_cogl->triple_buffering_active)
    stage_cogl->debug_fps_triple_frames++;
  if (delta_us > stage_cogl->debug_fps_max_delta_us)
    stage_cogl->debug_fps_max_delta_us = delta_us;

  elapsed_us = presentation_time - stage_cogl->debug_fps_window_start_us;
  if (elapsed_us >= G_USEC_PER_SEC)
    {
      double measured_fps =
        ((double) stage_cogl->debug_fps_frames * G_USEC_PER_SEC) /
        (double) elapsed_us;

      g_message ("Dynamic triple buffering pacing: %.2f fps "
                 "(target=%.2f Hz, frames=%u, triple_frames=%u, "
                 "max_frame_ms=%.2f)",
                 measured_fps,
                 stage_cogl->refresh_rate,
                 stage_cogl->debug_fps_frames,
                 stage_cogl->debug_fps_triple_frames,
                 (double) stage_cogl->debug_fps_max_delta_us / 1000.0);

      stage_cogl->debug_fps_window_start_us = presentation_time;
      stage_cogl->debug_fps_max_delta_us = 0;
      stage_cogl->debug_fps_frames = 0;
      stage_cogl->debug_fps_triple_frames = 0;
    }
}

static void
clutter_stage_cogl_update_triple_buffering_cooldown (ClutterStageCogl *stage_cogl,
                                                     gint64            prev_presentation_time)
{
  gint64 refresh_interval;
  gint64 presentation_delta;

  if (!stage_cogl->triple_buffering_active || stage_cogl->pending_swaps <= 0)
    return;

  refresh_interval = clutter_stage_cogl_get_refresh_interval (stage_cogl);
  if (prev_presentation_time <= 0 ||
      stage_cogl->last_presentation_time <= prev_presentation_time ||
      refresh_interval <= 0)
    return;

  presentation_delta = stage_cogl->last_presentation_time - prev_presentation_time;
  if (presentation_delta <= refresh_interval + refresh_interval / 4)
    {
      stage_cogl->on_time_elapsed_us += presentation_delta;
      if (stage_cogl->on_time_elapsed_us >= stage_cogl->triple_buffering_cooldown_us)
        {
          stage_cogl->triple_buffering_probe_double = TRUE;
          stage_cogl->on_time_elapsed_us = 0;
        }
    }
  else
    {
      stage_cogl->on_time_elapsed_us = 0;
    }
}

void
_clutter_stage_cogl_presented (ClutterStageCogl *stage_cogl,
                               CoglFrameEvent    frame_event,
                               ClutterFrameInfo *frame_info)
{

  if (frame_event == COGL_FRAME_EVENT_SYNC)
    {
      /* Early versions of the swap_event implementation in Mesa
       * deliver BufferSwapComplete event when not selected for,
       * so if we get a swap event we aren't expecting, just ignore it.
       *
       * https://bugs.freedesktop.org/show_bug.cgi?id=27962
       */
      if (stage_cogl->pending_swaps > 0)
        {
          stage_cogl->pending_swaps--;

          if (stage_cogl->pending_swaps == 0)
            {
              if (stage_cogl->triple_buffering_probe_double)
                {
                  stage_cogl->triple_buffering_probe_double = FALSE;
                  stage_cogl->probe_verify_frames_remaining =
                    TRIPLE_BUFFERING_PROBE_VERIFY_FRAMES;
                  stage_cogl->on_time_elapsed_us = 0;
                  clutter_stage_cogl_set_triple_buffering_active (stage_cogl,
                                                                  FALSE,
                                                                  "stability_window_reached");
                }
              else
                {
                  stage_cogl->on_time_elapsed_us = 0;
                  if (stage_cogl->probe_verify_frames_remaining > 0)
                    {
                      stage_cogl->probe_verify_frames_remaining--;
                      if (stage_cogl->probe_verify_frames_remaining == 0)
                        stage_cogl->triple_buffering_cooldown_us =
                          TRIPLE_BUFFERING_COOLDOWN_BASE_US;
                    }
                  else if (stage_cogl->triple_buffering_active)
                    {
                      stage_cogl->triple_buffering_cooldown_us =
                        TRIPLE_BUFFERING_COOLDOWN_BASE_US;
                    }
                  clutter_stage_cogl_set_triple_buffering_active (stage_cogl,
                                                                  FALSE,
                                                                  "idle_queue_drained");
                }
            }
        }
    }
  else if (frame_event == COGL_FRAME_EVENT_COMPLETE)
    {
      gint64 presentation_time_cogl = frame_info->presentation_time;
      gint64 prev_presentation_time = stage_cogl->last_presentation_time;

      if (presentation_time_cogl != 0)
        {
          if (stage_cogl->backend != NULL)
            {
              ClutterBackend *backend = stage_cogl->backend;
              CoglContext *context = clutter_backend_get_cogl_context (backend);
              gint64 current_time_cogl = cogl_get_clock_time (context);
              gint64 now = g_get_monotonic_time ();

              stage_cogl->last_presentation_time =
                now + (presentation_time_cogl - current_time_cogl) / 1000;
            }
          else
            {
              stage_cogl->last_presentation_time = presentation_time_cogl / 1000;
            }
        }

      if (is_valid_refresh_rate (frame_info->refresh_rate))
        stage_cogl->refresh_rate = frame_info->refresh_rate;
      clutter_stage_cogl_update_debug_fps (stage_cogl,
                                           prev_presentation_time);
      clutter_stage_cogl_update_triple_buffering_cooldown (stage_cogl,
                                                           prev_presentation_time);
    }

  if (stage_cogl->wrapper != NULL)
    _clutter_stage_presented (stage_cogl->wrapper, frame_event, frame_info);

  if (frame_event == COGL_FRAME_EVENT_COMPLETE &&
      stage_cogl->update_time != -1)
    {
      ClutterStageWindow *stage_window = CLUTTER_STAGE_WINDOW (stage_cogl);

      stage_cogl->update_time = -1;
      clutter_stage_cogl_schedule_update (stage_window,
                                          stage_cogl->last_sync_delay);
    }
}

static gboolean
clutter_stage_cogl_realize (ClutterStageWindow *stage_window)
{
  ClutterBackend *backend;

  CLUTTER_NOTE (BACKEND, "Realizing stage '%s' [%p]",
                G_OBJECT_TYPE_NAME (stage_window),
                stage_window);

  backend = clutter_get_default_backend ();

  if (backend->cogl_context == NULL)
    {
      g_warning ("Failed to realize stage: missing Cogl context");
      return FALSE;
    }

  return TRUE;
}

static void
clutter_stage_cogl_schedule_update (ClutterStageWindow *stage_window,
                                    gint                sync_delay)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  gint64 now;
  gint effective_sync_delay;
  gint64 refresh_interval;
  int64_t sync_delay_us;
  int64_t min_render_time_allowed;
  int64_t max_render_time_allowed;
  int64_t next_presentation_time;

  if (stage_cogl->update_time != -1)
    return;

  stage_cogl->last_sync_delay = sync_delay;

  now = g_get_monotonic_time ();

  if (sync_delay < 0 &&
      (stage_cogl->pending_swaps == 0 ||
       !_clutter_stage_window_supports_triple_buffering (stage_window)))
    {
      stage_cogl->update_time = now;
      stage_cogl->next_presentation_time = -1;
      return;
    }

  effective_sync_delay = MAX (sync_delay, 0);

  refresh_interval = clutter_stage_cogl_get_refresh_interval (stage_cogl);
  if (refresh_interval <= 0)
    {
      stage_cogl->update_time = now;
      return;
    }

  sync_delay_us = MIN ((int64_t) 1000 * effective_sync_delay,
                       refresh_interval / 4);
  min_render_time_allowed = refresh_interval / 2;
  max_render_time_allowed = refresh_interval - sync_delay_us;

  if (max_render_time_allowed <= 0)
    {
      float refresh_rate = stage_cogl->refresh_rate > 0.0
                           ? stage_cogl->refresh_rate
                           : clutter_get_default_frame_rate ();
      g_warning ("Unsupported monitor refresh rate detected. "
                 "(Refresh rate: %.3f, refresh interval: %" G_GINT64_FORMAT ")",
                 refresh_rate,
                 refresh_interval);
      stage_cogl->update_time = now;
      return;
    }

  next_presentation_time = stage_cogl->last_presentation_time + refresh_interval;

  if (next_presentation_time < now)
    {
      int64_t last_virtual_presentation_time = now - now % refresh_interval;
      int64_t hardware_clock_phase =
        stage_cogl->last_presentation_time % refresh_interval;

      next_presentation_time =
        last_virtual_presentation_time + hardware_clock_phase;
    }

  while (next_presentation_time < now + min_render_time_allowed)
    next_presentation_time += refresh_interval;

  stage_cogl->update_time = next_presentation_time - max_render_time_allowed;

  if (stage_cogl->last_update_time != -1 &&
      stage_cogl->last_update_time > now + 2 * refresh_interval)
    stage_cogl->last_update_time = -1;

  while (stage_cogl->last_update_time != -1 &&
         stage_cogl->update_time <= stage_cogl->last_update_time)
    {
      stage_cogl->update_time += refresh_interval;
      next_presentation_time += refresh_interval;
    }

  stage_cogl->next_presentation_time = next_presentation_time;
}

static gint64
clutter_stage_cogl_get_update_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  if (stage_cogl->pending_swaps == 0)
    return stage_cogl->update_time;

  if (stage_cogl->pending_swaps >= 2 ||
      stage_cogl->triple_buffering_probe_double)
    return -1;

  if (!_clutter_stage_window_supports_triple_buffering (stage_window))
    return -1;

  return stage_cogl->update_time;
}

static void
clutter_stage_cogl_clear_update_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  stage_cogl->last_update_time = stage_cogl->update_time;
  stage_cogl->update_time = -1;
  stage_cogl->next_presentation_time = -1;
}

static int64_t
clutter_stage_cogl_get_next_presentation_time (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  int64_t now = g_get_monotonic_time ();

  if (stage_cogl->next_presentation_time > 0 &&
      stage_cogl->next_presentation_time <= now)
    {
      CLUTTER_NOTE (BACKEND,
                    "Missed some frames. Something blocked for over "
                    "%" G_GINT64_FORMAT "ms.",
                    (now - stage_cogl->next_presentation_time) / 1000);

      stage_cogl->update_time = -1;
      clutter_stage_cogl_schedule_update (stage_window,
                                          stage_cogl->last_sync_delay);
    }

  if (stage_cogl->next_presentation_time > 0 &&
      stage_cogl->pending_swaps > 0 &&
      stage_cogl->last_presentation_time > 0)
    {
      int64_t refresh_interval = clutter_stage_cogl_get_refresh_interval (stage_cogl);

      if (refresh_interval > 0)
        {
          int64_t slots = (int64_t) stage_cogl->pending_swaps + 1;

          if (slots > 0 &&
              refresh_interval <= G_MAXINT64 / slots &&
              stage_cogl->last_presentation_time <= G_MAXINT64 - slots * refresh_interval)
            {
              int64_t min_queued_presentation_time =
                stage_cogl->last_presentation_time + slots * refresh_interval;

              return MAX (stage_cogl->next_presentation_time,
                          min_queued_presentation_time);
            }
        }
    }

  return stage_cogl->next_presentation_time;
}

static ClutterActor *
clutter_stage_cogl_get_wrapper (ClutterStageWindow *stage_window)
{
  return CLUTTER_ACTOR (CLUTTER_STAGE_COGL (stage_window)->wrapper);
}

static void
clutter_stage_cogl_show (ClutterStageWindow *stage_window,
			 gboolean            do_raise)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  clutter_actor_map (CLUTTER_ACTOR (stage_cogl->wrapper));
}

static void
clutter_stage_cogl_hide (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);

  clutter_actor_unmap (CLUTTER_ACTOR (stage_cogl->wrapper));
}

static void
clutter_stage_cogl_resize (ClutterStageWindow *stage_window,
                           gint                width,
                           gint                height)
{
}

static void
paint_damage_region (ClutterStageWindow *stage_window,
                     ClutterStageView   *view,
                     cairo_region_t     *swap_region,
                     cairo_region_t     *queued_redraw_clip)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_framebuffer (view);
  CoglContext *ctx = cogl_framebuffer_get_context (framebuffer);
  static CoglPipeline *overlay_blue = NULL;
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  ClutterActor *actor = CLUTTER_ACTOR (stage_cogl->wrapper);
  CoglMatrix transform;
  int n_rects, i;

  cogl_framebuffer_push_matrix (framebuffer);
  clutter_actor_get_transform (actor, &transform);
  cogl_framebuffer_transform (framebuffer, &transform);

  /* Blue for the swap region */
  if (G_UNLIKELY (overlay_blue == NULL))
    {
      overlay_blue = cogl_pipeline_new (ctx);
      cogl_pipeline_set_color4ub (overlay_blue, 0x00, 0x00, 0x33, 0x33);
    }

  n_rects = cairo_region_num_rectangles (swap_region);
  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t rect;
      float x_1, x_2, y_1, y_2;

      cairo_region_get_rectangle (swap_region, i, &rect);
      x_1 = rect.x;
      x_2 = rect.x + rect.width;
      y_1 = rect.y;
      y_2 = rect.y + rect.height;

      cogl_framebuffer_draw_rectangle (framebuffer, overlay_blue, x_1, y_1, x_2, y_2);
    }

  /* Red for the clip */
  if (queued_redraw_clip)
    {
      static CoglPipeline *overlay_red = NULL;

      if (G_UNLIKELY (overlay_red == NULL))
        {
          overlay_red = cogl_pipeline_new (ctx);
          cogl_pipeline_set_color4ub (overlay_red, 0x33, 0x00, 0x00, 0x33);
        }

      n_rects = cairo_region_num_rectangles (queued_redraw_clip);
      for (i = 0; i < n_rects; i++)
        {
          cairo_rectangle_int_t rect;
          float x_1, x_2, y_1, y_2;

          cairo_region_get_rectangle (queued_redraw_clip, i, &rect);
          x_1 = rect.x;
          x_2 = rect.x + rect.width;
          y_1 = rect.y;
          y_2 = rect.y + rect.height;

          cogl_framebuffer_draw_rectangle (framebuffer, overlay_red, x_1, y_1, x_2, y_2);
        }
    }

  cogl_framebuffer_pop_matrix (framebuffer);
}

static gboolean
swap_framebuffer (ClutterStageWindow *stage_window,
                  ClutterStageView   *view,
                  cairo_region_t     *swap_region,
                  gboolean            swap_with_damage)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_onscreen (view);
  clutter_stage_view_before_swap_buffer (view, swap_region);

  if (cogl_is_onscreen (framebuffer))
    {
      CoglOnscreen *onscreen = COGL_ONSCREEN (framebuffer);
      int *damage, n_rects, i;

      n_rects = cairo_region_num_rectangles (swap_region);
      damage = g_newa (int, n_rects * 4);
      for (i = 0; i < n_rects; i++)
        {
          cairo_rectangle_int_t rect;

          cairo_region_get_rectangle (swap_region, i, &rect);
          damage[i * 4] = rect.x;
          damage[i * 4 + 1] = rect.y;
          damage[i * 4 + 2] = rect.width;
          damage[i * 4 + 3] = rect.height;
        }

      /* push on the screen */
      if (n_rects > 0 && !swap_with_damage)
        {
          CLUTTER_NOTE (BACKEND,
                        "cogl_onscreen_swap_region (onscreen: %p)",
                        onscreen);

          cogl_onscreen_swap_region (onscreen,
                                     damage, n_rects);

          return FALSE;
        }
      else
        {
          CLUTTER_NOTE (BACKEND, "cogl_onscreen_swap_buffers (onscreen: %p)",
                        onscreen);

          cogl_onscreen_swap_buffers_with_damage (onscreen,
                                                  damage, n_rects);

          return TRUE;
        }
    }
  else
    {
      CLUTTER_NOTE (BACKEND, "cogl_framebuffer_finish (framebuffer: %p)",
                    framebuffer);
      cogl_framebuffer_finish (framebuffer);

      return FALSE;
    }
}

static cairo_region_t *
offset_scale_and_clamp_region (const cairo_region_t *region,
                               int                   offset_x,
                               int                   offset_y,
                               float                 scale)
{
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  g_autofree cairo_rectangle_int_t *freeme = NULL;

  n_rects = cairo_region_num_rectangles (region);

  if (n_rects == 0)
    return cairo_region_create ();

  if (n_rects < MAX_STACK_RECTS)
    rects = g_newa (cairo_rectangle_int_t, n_rects);
  else
    rects = freeme = g_new (cairo_rectangle_int_t, n_rects);

  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t *rect = &rects[i];
      graphene_rect_t tmp;

      cairo_region_get_rectangle (region, i, rect);

      _clutter_util_rect_from_rectangle (rect, &tmp);
      graphene_rect_offset (&tmp, offset_x, offset_y);
      graphene_rect_scale (&tmp, scale, scale, &tmp);
      _clutter_util_rectangle_int_extents (&tmp, rect);
    }

  return cairo_region_create_rectangles (rects, n_rects);
}

static cairo_region_t *
scale_offset_and_clamp_region (const cairo_region_t *region,
                               float                 scale,
                               int                   offset_x,
                               int                   offset_y)
{
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  g_autofree cairo_rectangle_int_t *freeme = NULL;

  n_rects = cairo_region_num_rectangles (region);

  if (n_rects == 0)
    return cairo_region_create ();

  if (n_rects < MAX_STACK_RECTS)
    rects = g_newa (cairo_rectangle_int_t, n_rects);
  else
    rects = freeme = g_new (cairo_rectangle_int_t, n_rects);

  for (i = 0; i < n_rects; i++)
    {
      cairo_rectangle_int_t *rect = &rects[i];
      graphene_rect_t tmp;

      cairo_region_get_rectangle (region, i, rect);

      _clutter_util_rect_from_rectangle (rect, &tmp);
      graphene_rect_scale (&tmp, scale, scale, &tmp);
      graphene_rect_offset (&tmp, offset_x, offset_y);
      _clutter_util_rectangle_int_extents (&tmp, rect);
    }

  return cairo_region_create_rectangles (rects, n_rects);
}

static void
paint_stage (ClutterStageCogl *stage_cogl,
             ClutterStageView *view,
             cairo_region_t   *redraw_clip)
{
  ClutterStage *stage = stage_cogl->wrapper;

  _clutter_stage_maybe_setup_viewport (stage, view);
  clutter_stage_paint_view (stage, view, redraw_clip);

  clutter_stage_view_after_paint (view, redraw_clip);
}

static cairo_region_t *
transform_swap_region_to_onscreen (ClutterStageView *view,
                                   cairo_region_t   *swap_region)
{
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  int n_rects, i;
  cairo_rectangle_int_t *rects;
  cairo_region_t *transformed_region;
  int width, height;

  width = cogl_framebuffer_get_width (onscreen);
  height = cogl_framebuffer_get_height (onscreen);

  n_rects = cairo_region_num_rectangles (swap_region);
  rects = g_newa (cairo_rectangle_int_t, n_rects);
  for (i = 0; i < n_rects; i++)
    {

      cairo_region_get_rectangle (swap_region, i, &rects[i]);

      clutter_stage_view_transform_rect_to_onscreen (view,
                                                     &rects[i],
                                                     width,
                                                     height,
                                                     &rects[i]);
    }
  transformed_region = cairo_region_create_rectangles (rects, n_rects);

  return transformed_region;
}

static gboolean
clutter_stage_cogl_redraw_view (ClutterStageWindow *stage_window,
                                ClutterStageView   *view)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (view);
  ClutterStageViewCoglPrivate *view_priv =
    clutter_stage_view_cogl_get_instance_private (view_cogl);
  CoglFramebuffer *fb = clutter_stage_view_get_framebuffer (view);
  CoglFramebuffer *onscreen = clutter_stage_view_get_onscreen (view);
  cairo_rectangle_int_t view_rect;
  gboolean is_full_redraw;
  gboolean use_clipped_redraw = TRUE;
  gboolean can_blit_sub_buffer;
  gboolean has_buffer_age;
  gboolean swap_with_damage;
  cairo_region_t *redraw_clip;
  cairo_region_t *queued_redraw_clip = NULL;
  cairo_region_t *fb_clip_region;
  cairo_region_t *swap_region;
  float fb_scale;
  int fb_width, fb_height;
  int buffer_age = 0;

  gboolean res;

  clutter_stage_view_get_layout (view, &view_rect);
  fb_scale = clutter_stage_view_get_scale (view);
  fb_width = cogl_framebuffer_get_width (fb);
  fb_height = cogl_framebuffer_get_height (fb);

  can_blit_sub_buffer =
    cogl_is_onscreen (onscreen) &&
    cogl_clutter_winsys_has_feature (COGL_WINSYS_FEATURE_SWAP_REGION);

  has_buffer_age =
      cogl_is_onscreen (onscreen) &&
      cogl_clutter_winsys_has_feature (COGL_WINSYS_FEATURE_BUFFER_AGE);

  redraw_clip = clutter_stage_view_take_redraw_clip (view);

  /* NB: a NULL redraw clip == full stage redraw */
  if (!redraw_clip)
    is_full_redraw = TRUE;
  else
    is_full_redraw = FALSE;

  _clutter_stage_window_prepare_view_redraw (stage_window, view);

  if (has_buffer_age)
    {
      buffer_age = cogl_onscreen_get_buffer_age (COGL_ONSCREEN (onscreen));
      if (!clutter_damage_history_is_age_valid (view_priv->damage_history,
        buffer_age))
        {
          CLUTTER_NOTE (CLIPPING,
                        "Invalid back buffer(age=%d): forcing full redraw\n",
                        buffer_age);
          stage_cogl->full_redraw_fallbacks++;
          use_clipped_redraw = FALSE;
        }
    }

  use_clipped_redraw =
    use_clipped_redraw &&
    !(clutter_paint_debug_flags & CLUTTER_DEBUG_DISABLE_CLIPPED_REDRAWS) &&
    _clutter_stage_window_can_clip_redraws (stage_window) &&
    (can_blit_sub_buffer || has_buffer_age) &&
    !is_full_redraw &&
    /* some drivers struggle to get going and produce some junk
     * frames when starting up... */
    cogl_onscreen_get_frame_counter (COGL_ONSCREEN (onscreen)) > 3;

  if (use_clipped_redraw)
    {
      fb_clip_region = offset_scale_and_clamp_region (redraw_clip,
                                                      -view_rect.x,
                                                      -view_rect.y,
                                                      fb_scale);
      if (G_UNLIKELY (clutter_paint_debug_flags &
                      CLUTTER_DEBUG_PAINT_DAMAGE_REGION))
        {
          queued_redraw_clip =
          scale_offset_and_clamp_region (fb_clip_region,
                                         1.0 / fb_scale,
                                         view_rect.x,
                                         view_rect.y);
        }
    }
  else
    {
      cairo_rectangle_int_t fb_rect;

      fb_rect = (cairo_rectangle_int_t) {
        .width = fb_width,
        .height = fb_height,
      };
      fb_clip_region = cairo_region_create_rectangle (&fb_rect);

      if (G_UNLIKELY (clutter_paint_debug_flags &
                      CLUTTER_DEBUG_PAINT_DAMAGE_REGION))
        queued_redraw_clip = cairo_region_reference (redraw_clip);

      g_clear_pointer (&redraw_clip, cairo_region_destroy);
      redraw_clip = cairo_region_create_rectangle (&view_rect);
    }

  g_return_val_if_fail (!cairo_region_is_empty (fb_clip_region), FALSE);

  swap_with_damage = FALSE;

  if (has_buffer_age)
    {
      clutter_damage_history_record (view_priv->damage_history,
                                     fb_clip_region);

      if (use_clipped_redraw)
        {
          int age;

          for (age = 1; age <= buffer_age; age++)
            {
              const cairo_region_t *old_damage;

              old_damage =
                clutter_damage_history_lookup (view_priv->damage_history, age);
              cairo_region_union (fb_clip_region, old_damage);
            }

          CLUTTER_NOTE (CLIPPING, "Reusing back buffer(age=%d) - repairing region: num rects: %d\n",
                        buffer_age,
                        cairo_region_num_rectangles (fb_clip_region));

          swap_with_damage = TRUE;
        }

      clutter_damage_history_step (view_priv->damage_history);
    }

  if (use_clipped_redraw)
    {
      /* Regenerate redraw_clip because:
       *  1. It's missing the regions added from damage_history above; and
       *  2. If using fractional scaling then it might be a fraction of a
       *     logical pixel (or one physical pixel) smaller than
       *     fb_clip_region, due to the clamping from
       *     offset_scale_and_clamp_region. So we need to ensure redraw_clip
       *     is a superset of fb_clip_region to avoid such gaps.
       */
      cairo_region_destroy (redraw_clip);
      redraw_clip = scale_offset_and_clamp_region (fb_clip_region,
                                                   1.0 / fb_scale,
                                                   view_rect.x,
                                                   view_rect.y);
    }

  if (clutter_paint_debug_flags & CLUTTER_DEBUG_PAINT_DAMAGE_REGION)
    {
      cairo_region_t *debug_redraw_clip;

      debug_redraw_clip = cairo_region_create_rectangle (&view_rect);
      paint_stage (stage_cogl, view, debug_redraw_clip);
      cairo_region_destroy (debug_redraw_clip);
    }
  else if (use_clipped_redraw)
    {
      cogl_framebuffer_push_region_clip (fb, fb_clip_region);

      paint_stage (stage_cogl, view, redraw_clip);

      cogl_framebuffer_pop_clip (fb);
    }
  else
    {
      CLUTTER_NOTE (CLIPPING, "Unclipped stage paint\n");

      paint_stage (stage_cogl, view, redraw_clip);
    }

  /* XXX: It seems there will be a race here in that the stage
   * window may be resized before the cogl_onscreen_swap_region
   * is handled and so we may copy the wrong region. I can't
   * really see how we can handle this with the current state of X
   * but at least in this case a full redraw should be queued by
   * the resize anyway so it should only exhibit temporary
   * artefacts.
   */
  if (use_clipped_redraw)
    swap_region = cairo_region_reference (fb_clip_region);
  else
    swap_region = cairo_region_create ();

  g_clear_pointer (&redraw_clip, cairo_region_destroy);
  g_clear_pointer (&fb_clip_region, cairo_region_destroy);

  COGL_TRACE_BEGIN_SCOPED (ClutterStageCoglRedrawViewSwapFramebuffer,
                           "Paint (swap framebuffer)");

  if (clutter_stage_view_get_onscreen (view) !=
      clutter_stage_view_get_framebuffer (view))
    {
      cairo_region_t *transformed_swap_region;

      transformed_swap_region =
        transform_swap_region_to_onscreen (view, swap_region);

      cairo_region_destroy (swap_region);

      swap_region = transformed_swap_region;
    }
  if (queued_redraw_clip)
    {
      cairo_region_t *swap_region_in_stage_space;

      swap_region_in_stage_space =
      scale_offset_and_clamp_region (swap_region,
                                     1.0f / fb_scale,
                                     view_rect.x,
                                     view_rect.y);

      cairo_region_subtract (swap_region_in_stage_space, queued_redraw_clip);

      paint_damage_region (stage_window, view,
                           swap_region_in_stage_space, queued_redraw_clip);

      cairo_region_destroy (queued_redraw_clip);
      cairo_region_destroy (swap_region_in_stage_space);
    }
  res = swap_framebuffer (stage_window,
                          view,
                          swap_region,
                          swap_with_damage);

  cairo_region_destroy (swap_region);

  return res;
}

static void
clutter_stage_cogl_scanout_view (ClutterStageCogl *stage_cogl,
                                 ClutterStageView *view,
                                 CoglScanout      *scanout)
{
  CoglFramebuffer *framebuffer = clutter_stage_view_get_framebuffer (view);
  CoglOnscreen *onscreen;

  g_return_if_fail (cogl_is_onscreen (framebuffer));

  onscreen = COGL_ONSCREEN (framebuffer);
  cogl_onscreen_direct_scanout (onscreen, scanout);
}

static void
clutter_stage_cogl_redraw (ClutterStageWindow *stage_window)
{
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_window);
  gboolean has_redraw_clip = FALSE;
  gboolean swap_event = FALSE;
  GList *l;

  COGL_TRACE_BEGIN (ClutterStageCoglRedraw, "Paint (Cogl Redraw)");

  for (l = _clutter_stage_window_get_views (stage_window); l; l = l->next)
    {
      ClutterStageView *view = l->data;

      if (!clutter_stage_view_has_redraw_clip (view))
        continue;

      has_redraw_clip = TRUE;
      break;
    }

  if (has_redraw_clip)
    clutter_stage_emit_before_paint (stage_cogl->wrapper);

  for (l = _clutter_stage_window_get_views (stage_window); l; l = l->next)
    {
      ClutterStageView *view = l->data;
      g_autoptr (CoglScanout) scanout = NULL;

      if (!clutter_stage_view_has_redraw_clip (view))
        continue;

      scanout = clutter_stage_view_take_scanout (view);
      if (scanout)
        {
          clutter_stage_cogl_scanout_view (stage_cogl,
                                           view,
                                           scanout);
          swap_event = TRUE;
        }
      else
        {
          swap_event |= clutter_stage_cogl_redraw_view (stage_window, view);
        }
    }

  if (has_redraw_clip)
    clutter_stage_emit_after_paint (stage_cogl->wrapper);

  _clutter_stage_window_finish_frame (stage_window);

  if (swap_event)
    {
      if (clutter_feature_available (CLUTTER_FEATURE_SWAP_EVENTS))
        _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  stage_cogl->frame_count++;

  COGL_TRACE_END (ClutterStageCoglRedraw);
}

static void
clutter_stage_window_iface_init (ClutterStageWindowInterface *iface)
{
  iface->realize = clutter_stage_cogl_realize;
  iface->unrealize = clutter_stage_cogl_unrealize;
  iface->get_wrapper = clutter_stage_cogl_get_wrapper;
  iface->resize = clutter_stage_cogl_resize;
  iface->show = clutter_stage_cogl_show;
  iface->hide = clutter_stage_cogl_hide;
  iface->schedule_update = clutter_stage_cogl_schedule_update;
  iface->get_update_time = clutter_stage_cogl_get_update_time;
  iface->clear_update_time = clutter_stage_cogl_clear_update_time;
  iface->get_next_presentation_time = clutter_stage_cogl_get_next_presentation_time;
  iface->redraw = clutter_stage_cogl_redraw;
}

static void
clutter_stage_cogl_set_property (GObject      *gobject,
				 guint         prop_id,
				 const GValue *value,
				 GParamSpec   *pspec)
{
  ClutterStageCogl *self = CLUTTER_STAGE_COGL (gobject);

  switch (prop_id)
    {
    case PROP_WRAPPER:
      self->wrapper = g_value_get_object (value);
      break;

    case PROP_BACKEND:
      self->backend = g_value_get_object (value);
      break;

    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (gobject, prop_id, pspec);
      break;
    }
}

static void
_clutter_stage_cogl_class_init (ClutterStageCoglClass *klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

  gobject_class->set_property = clutter_stage_cogl_set_property;

  g_object_class_override_property (gobject_class, PROP_WRAPPER, "wrapper");
  g_object_class_override_property (gobject_class, PROP_BACKEND, "backend");
}

static void
_clutter_stage_cogl_init (ClutterStageCogl *stage)
{
  stage->last_presentation_time = 0;
  stage->refresh_rate = 0.0;

  stage->update_time = -1;
  stage->last_update_time = -1;
  stage->next_presentation_time = -1;

  stage->triple_buffering_active = FALSE;
  stage->triple_buffering_probe_double = FALSE;
  stage->probe_verify_frames_remaining = 0;
  stage->on_time_elapsed_us = 0;
  stage->triple_buffering_cooldown_us = TRIPLE_BUFFERING_COOLDOWN_BASE_US;
  {
    const char *debug_env = g_getenv ("MUFFIN_DEBUG_TRIPLE_BUFFERING");

    stage->debug_triple_buffering =
      debug_env != NULL &&
      (g_strcmp0 (debug_env, "1") == 0 ||
       g_ascii_strcasecmp (debug_env, "true") == 0 ||
       g_ascii_strcasecmp (debug_env, "yes") == 0 ||
       g_ascii_strcasecmp (debug_env, "on") == 0);
  }
}

static void
clutter_stage_view_cogl_finalize (GObject *object)
{
  ClutterStageViewCogl *view_cogl = CLUTTER_STAGE_VIEW_COGL (object);
  ClutterStageViewCoglPrivate *view_priv =
  clutter_stage_view_cogl_get_instance_private (view_cogl);

  clutter_damage_history_free (view_priv->damage_history);

  G_OBJECT_CLASS (clutter_stage_view_cogl_parent_class)->finalize (object);
}

static void
clutter_stage_view_cogl_init (ClutterStageViewCogl *view_cogl)
{
  ClutterStageViewCoglPrivate *view_priv =
  clutter_stage_view_cogl_get_instance_private (view_cogl);

  view_priv->damage_history = clutter_damage_history_new ();
}

static void
clutter_stage_view_cogl_class_init (ClutterStageViewCoglClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = clutter_stage_view_cogl_finalize;
}
