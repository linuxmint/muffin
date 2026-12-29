/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2026 Linux Mint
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

#include <glib.h>
#include <math.h>

#ifdef HAVE_NATIVE_BACKEND
#include "backends/native/meta-stage-native.h"
#endif
#include "clutter/clutter-muffin.h"

#define TEST_TYPE_STAGE_COGL (test_stage_cogl_get_type ())
G_DECLARE_FINAL_TYPE (TestStageCogl, test_stage_cogl,
                      TEST, STAGE_COGL,
                      ClutterStageCogl)

struct _TestStageCogl
{
  ClutterStageCogl parent;
  gboolean supports_triple_buffering;
};

static void
test_stage_window_iface_init (ClutterStageWindowInterface *iface);

G_DEFINE_TYPE_WITH_CODE (TestStageCogl, test_stage_cogl,
                         CLUTTER_TYPE_STAGE_COGL,
                         G_IMPLEMENT_INTERFACE (CLUTTER_TYPE_STAGE_WINDOW,
                                                test_stage_window_iface_init))

static gboolean
test_stage_cogl_supports_triple_buffering (ClutterStageWindow *stage_window)
{
  return TEST_STAGE_COGL (stage_window)->supports_triple_buffering;
}

static void
test_stage_window_iface_init (ClutterStageWindowInterface *iface)
{
  iface->supports_triple_buffering = test_stage_cogl_supports_triple_buffering;
}

static void
test_stage_cogl_class_init (TestStageCoglClass *klass)
{
}

static void
test_stage_cogl_init (TestStageCogl *self)
{
  self->supports_triple_buffering = FALSE;
}

static TestStageCogl *
create_test_stage (gboolean supports_triple_buffering,
                   float    refresh_rate,
                   gint64   initial_presentation_time_us)
{
  TestStageCogl *test_stage;
  ClutterStageCogl *stage_cogl;

  test_stage = g_object_new (TEST_TYPE_STAGE_COGL, NULL);
  test_stage->supports_triple_buffering = supports_triple_buffering;

  stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  stage_cogl->refresh_rate = refresh_rate;
  stage_cogl->last_presentation_time = initial_presentation_time_us;

  return test_stage;
}

static void
schedule_update (ClutterStageWindow *window,
                 int                 sync_delay)
{
  CLUTTER_STAGE_WINDOW_GET_IFACE (window)->schedule_update (window, sync_delay);
}

static gint64
get_update_time (ClutterStageWindow *window)
{
  return CLUTTER_STAGE_WINDOW_GET_IFACE (window)->get_update_time (window);
}

static void
clear_update_time (ClutterStageWindow *window)
{
  CLUTTER_STAGE_WINDOW_GET_IFACE (window)->clear_update_time (window);
}

static int64_t
get_next_presentation_time (ClutterStageWindow *window)
{
  return CLUTTER_STAGE_WINDOW_GET_IFACE (window)->get_next_presentation_time (window);
}

static void
simulate_frame_presented (ClutterStageCogl *stage_cogl,
                          int64_t           frame_counter,
                          float             refresh_rate,
                          gint64            presentation_time_us)
{
  ClutterFrameInfo frame_info = {
    .frame_counter = frame_counter,
    .refresh_rate = refresh_rate,
    .presentation_time = presentation_time_us * 1000,
  };

  _clutter_stage_cogl_presented (stage_cogl, COGL_FRAME_EVENT_SYNC, &frame_info);
  _clutter_stage_cogl_presented (stage_cogl, COGL_FRAME_EVENT_COMPLETE, &frame_info);
}

static void
test_double_buffered_backend_blocks_on_single_pending_swap (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (FALSE, 60.0f, now);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 first_update_time;

  g_assert_false (_clutter_stage_window_supports_triple_buffering (window));

  schedule_update (window, 2);
  first_update_time = get_update_time (window);
  g_assert_cmpint (first_update_time, !=, -1);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  clear_update_time (window);
  schedule_update (window, 2);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
  g_assert_cmpint (get_update_time (window), ==, -1);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 16667);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_update_time (window), !=, -1);
}

static void
test_fast_frames_stay_double_buffered (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 first_update_time;
  gint64 second_update_time;

  g_assert_true (_clutter_stage_window_supports_triple_buffering (window));

  schedule_update (window, 2);
  first_update_time = get_update_time (window);
  g_assert_cmpint (first_update_time, !=, -1);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  clear_update_time (window);
  schedule_update (window, 2);
  second_update_time = get_update_time (window);
  g_assert_cmpint (second_update_time, >, first_update_time);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 16667);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_update_time (window), !=, -1);
}

static void
test_late_frame_promotes_to_triple_buffering_and_caps_at_two (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 first_update_time;
  gint64 second_update_time;
  gint64 third_update_time;

  schedule_update (window, 2);
  first_update_time = get_update_time (window);
  g_assert_cmpint (first_update_time, !=, -1);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  clear_update_time (window);
  schedule_update (window, 2);

  second_update_time = get_update_time (window);
  g_assert_cmpint (second_update_time, >, first_update_time);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  clear_update_time (window);
  schedule_update (window, 2);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 2);
  g_assert_true (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_update_time (window), ==, -1);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 33334);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
  g_assert_true (stage_cogl->triple_buffering_active);
  third_update_time = get_update_time (window);
  g_assert_cmpint (third_update_time, >, second_update_time);
}

static void
test_returns_to_double_buffering_when_idle (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 2);
  g_assert_true (stage_cogl->triple_buffering_active);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 16667);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
  g_assert_true (stage_cogl->triple_buffering_active);

  simulate_frame_presented (stage_cogl, 2, 60.0f, now + 33334);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_false (stage_cogl->triple_buffering_probe_double);
  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 0);
}

static void
test_cooldown_probes_double_buffering_during_continuous_animation (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int i;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  schedule_update (window, 2);

  for (i = 1; i < 60; i++)
    {
      presentation_time += 16667;
      simulate_frame_presented (stage_cogl, i, 60.0f, presentation_time);
      g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
      g_assert_false (stage_cogl->triple_buffering_probe_double);
      g_assert_cmpint (get_update_time (window), !=, -1);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, 60, 60.0f, presentation_time);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
  g_assert_true (stage_cogl->triple_buffering_probe_double);
  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 0);
  g_assert_cmpint (get_update_time (window), ==, -1);

  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, 61, 60.0f, presentation_time);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_probe_double);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_update_time (window), !=, -1);
}

static void
test_cooldown_scales_with_high_refresh_rate (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 240.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int i;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);

  for (i = 1; i < 240; i++)
    {
      presentation_time += 4167;
      simulate_frame_presented (stage_cogl, i, 240.0f, presentation_time);
      g_assert_false (stage_cogl->triple_buffering_probe_double);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  presentation_time += 4167;
  simulate_frame_presented (stage_cogl, 240, 240.0f, presentation_time);

  g_assert_true (stage_cogl->triple_buffering_probe_double);
}

static void
test_cooldown_exponential_backoff_and_reset_on_recovery (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int64_t frame = 0;
  int i;

  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, G_USEC_PER_SEC);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);

  for (i = 0; i < 60; i++)
    {
      presentation_time += 16667;
      simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
      if (i < 59)
        _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }
  g_assert_true (stage_cogl->triple_buffering_probe_double);

  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 2);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  g_assert_true (stage_cogl->triple_buffering_active);
  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, 2 * G_USEC_PER_SEC);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 0);

  for (i = 0; i < 119; i++)
    {
      presentation_time += 16667;
      simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
      g_assert_false (stage_cogl->triple_buffering_probe_double);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
  g_assert_true (stage_cogl->triple_buffering_probe_double);

  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
  g_assert_false (stage_cogl->triple_buffering_active);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 1);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  presentation_time += 16667;
  simulate_frame_presented (stage_cogl, ++frame, 60.0f, presentation_time);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 0);
  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, G_USEC_PER_SEC);
}

static void
test_late_presentation_resets_cooldown_counter (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int i;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);

  for (i = 1; i <= 10; i++)
    {
      presentation_time += 16667;
      simulate_frame_presented (stage_cogl, i, 60.0f, presentation_time);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 10 * 16667);

  presentation_time += 33334;
  simulate_frame_presented (stage_cogl, 11, 60.0f, presentation_time);

  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_probe_double);
}

static void
test_high_refresh_rate_sync_delay_budget (void)
{
  static const float refresh_rates[] = { 240.0f, 360.0f, 500.0f };
  gsize i;

  for (i = 0; i < G_N_ELEMENTS (refresh_rates); i++)
    {
      gint64 now = g_get_monotonic_time ();
      float refresh_rate = refresh_rates[i];
      gint64 refresh_interval = (gint64) (0.5 + G_USEC_PER_SEC / refresh_rate);
      g_autoptr (TestStageCogl) test_stage =
        create_test_stage (TRUE, refresh_rate, now);
      ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
      ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
      gint64 update_time;
      int64_t next_presentation;

      schedule_update (window, 2);
      update_time = get_update_time (window);
      next_presentation = stage_cogl->next_presentation_time;

      g_assert_cmpint (update_time, !=, -1);
      g_assert_cmpint (next_presentation, >, update_time);
      g_assert_cmpint (next_presentation - update_time, >=, (refresh_interval * 3) / 4);
    }
}

static void
test_next_presentation_time_continuity_across_triple_to_double (void)
{
  gint64 base_time = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, base_time);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  int64_t expected_presentation = base_time + 3 * 16667;

  schedule_update (window, 2);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  clear_update_time (window);
  schedule_update (window, 2);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 2);
  g_assert_true (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_next_presentation_time (window), ==, expected_presentation);

  simulate_frame_presented (stage_cogl, 1, 60.0f, base_time + 16667);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
  g_assert_cmpint (get_next_presentation_time (window), ==, expected_presentation);

  simulate_frame_presented (stage_cogl, 2, 60.0f, base_time + 33334);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpint (get_next_presentation_time (window), ==, expected_presentation);
}

static void
test_zero_refresh_rate_does_not_clobber_stage_refresh_rate (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 144.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  simulate_frame_presented (stage_cogl, 1, 0.0f, 0);
  g_assert_cmpfloat (stage_cogl->refresh_rate, ==, 144.0f);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  simulate_frame_presented (stage_cogl, 2, INFINITY, 0);
  g_assert_cmpfloat (stage_cogl->refresh_rate, ==, 144.0f);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  simulate_frame_presented (stage_cogl, 3, NAN, 0);
  g_assert_cmpfloat (stage_cogl->refresh_rate, ==, 144.0f);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  simulate_frame_presented (stage_cogl, 4, -60.0f, 0);
  g_assert_cmpfloat (stage_cogl->refresh_rate, ==, 144.0f);
}

static void
test_skip_sync_delay_respects_refresh_interval_when_swap_pending (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) native_stage = create_test_stage (TRUE, 60.0f, now);
  g_autoptr (TestStageCogl) x11_stage = create_test_stage (FALSE, 60.0f, now);
  ClutterStageWindow *native_window = CLUTTER_STAGE_WINDOW (native_stage);
  ClutterStageCogl *native_cogl = CLUTTER_STAGE_COGL (native_stage);
  ClutterStageWindow *x11_window = CLUTTER_STAGE_WINDOW (x11_stage);
  ClutterStageCogl *x11_cogl = CLUTTER_STAGE_COGL (x11_stage);
  gint64 before;
  gint64 after;
  gint64 immediate_update_time;
  gint64 throttled_update_time;

  before = g_get_monotonic_time ();
  schedule_update (native_window, -1);
  after = g_get_monotonic_time ();
  immediate_update_time = get_update_time (native_window);
  g_assert_cmpint (immediate_update_time, >=, before);
  g_assert_cmpint (immediate_update_time, <=, after);
  g_assert_cmpint (native_cogl->next_presentation_time, ==, -1);

  _clutter_stage_cogl_note_swap_submitted (native_cogl);
  clear_update_time (native_window);
  schedule_update (native_window, -1);
  throttled_update_time = get_update_time (native_window);
  g_assert_cmpint (throttled_update_time, >, immediate_update_time);

  _clutter_stage_cogl_note_swap_submitted (x11_cogl);
  before = g_get_monotonic_time ();
  schedule_update (x11_window, -1);
  after = g_get_monotonic_time ();
  g_assert_cmpint (x11_cogl->update_time, >=, before);
  g_assert_cmpint (x11_cogl->update_time, <=, after);
  g_assert_cmpint (x11_cogl->next_presentation_time, ==, -1);
}

static void
test_extra_sync_event_does_not_underflow_pending_swaps (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 16667);

  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
}

static void
test_reset_clears_state_after_views_rebuilt (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  stage_cogl->on_time_elapsed_us = 400000;
  stage_cogl->triple_buffering_cooldown_us = 8 * G_USEC_PER_SEC;
  stage_cogl->probe_verify_frames_remaining = 1;
  stage_cogl->triple_buffering_probe_double = TRUE;
  stage_cogl->debug_fps_window_start_us = now;
  stage_cogl->debug_fps_max_delta_us = 16667;
  stage_cogl->debug_fps_frames = 42;
  stage_cogl->debug_fps_triple_frames = 20;
  stage_cogl->last_update_time = now + 16667;

  _clutter_stage_cogl_reset_triple_buffering (stage_cogl);

  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_false (stage_cogl->triple_buffering_probe_double);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 0);
  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 0);
  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, G_USEC_PER_SEC);
  g_assert_cmpint (stage_cogl->debug_fps_window_start_us, ==, 0);
  g_assert_cmpint (stage_cogl->debug_fps_max_delta_us, ==, 0);
  g_assert_cmpuint (stage_cogl->debug_fps_frames, ==, 0);
  g_assert_cmpuint (stage_cogl->debug_fps_triple_frames, ==, 0);
  g_assert_cmpint (stage_cogl->last_update_time, ==, -1);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 2);
}

static void
test_cooldown_caps_at_16s_and_resets_on_idle_drain (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);

  stage_cogl->triple_buffering_cooldown_us = 16 * G_USEC_PER_SEC;
  stage_cogl->probe_verify_frames_remaining = 2;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, 16 * G_USEC_PER_SEC);
  g_assert_cmpuint (stage_cogl->probe_verify_frames_remaining, ==, 0);

  simulate_frame_presented (stage_cogl, 1, 60.0f, now + 16667);
  simulate_frame_presented (stage_cogl, 2, 60.0f, now + 33334);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpint (stage_cogl->triple_buffering_cooldown_us, ==, G_USEC_PER_SEC);
}

static void
test_suspend_resume_stale_future_last_update_time_does_not_stall (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageWindow *window = CLUTTER_STAGE_WINDOW (test_stage);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 before;
  gint64 scheduled_time;

  stage_cogl->last_update_time = now + 10 * G_USEC_PER_SEC;

  before = g_get_monotonic_time ();
  schedule_update (window, 2);
  scheduled_time = get_update_time (window);

  g_assert_cmpint (stage_cogl->last_update_time, ==, -1);
  g_assert_cmpint (scheduled_time, !=, -1);
  g_assert_cmpint (scheduled_time, <, before + 2 * 16667);
}

static void
test_suspend_resume_huge_presentation_gap_resets_cooldown (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 60.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int i;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);

  for (i = 1; i <= 15; i++)
    {
      presentation_time += 16667;
      simulate_frame_presented (stage_cogl, i, 60.0f, presentation_time);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 15 * 16667);

  presentation_time += 8 * G_GINT64_CONSTANT (3600) * G_USEC_PER_SEC;
  simulate_frame_presented (stage_cogl, 16, 60.0f, presentation_time);

  g_assert_cmpint (stage_cogl->on_time_elapsed_us, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_probe_double);
}

#ifdef HAVE_NATIVE_BACKEND
static void
test_multimonitor_out_of_order_sync_does_not_leak_pending_swaps (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (MetaStageNative) stage_native =
    g_object_new (META_TYPE_STAGE_NATIVE, NULL);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_native);
  ClutterFrameInfo frame_10_60hz = {
    .frame_counter = 10,
    .refresh_rate = 60.0f,
    .presentation_time = (now + 16667) * 1000,
  };
  ClutterFrameInfo frame_11_144hz = {
    .frame_counter = 11,
    .refresh_rate = 144.0f,
    .presentation_time = (now + 6944) * 1000,
  };

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 2);

  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_11_144hz);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_COMPLETE,
                                        &frame_11_144hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);

  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_60hz);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_COMPLETE,
                                        &frame_10_60hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
  g_assert_false (stage_cogl->triple_buffering_active);
  g_assert_cmpfloat (stage_cogl->refresh_rate, ==, 144.0f);

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_60hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
}

static void
test_multimonitor_mixed_refresh_360hz_60hz_sync_dedup (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (MetaStageNative) stage_native =
    g_object_new (META_TYPE_STAGE_NATIVE, NULL);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_native);
  ClutterFrameInfo frame_10_360hz = {
    .frame_counter = 10,
    .refresh_rate = 360.0f,
    .presentation_time = (now + 2778) * 1000,
  };
  ClutterFrameInfo frame_10_60hz = {
    .frame_counter = 10,
    .refresh_rate = 60.0f,
    .presentation_time = (now + 16667) * 1000,
  };
  int64_t frame;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_360hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);

  for (frame = 11; frame <= 16; frame++)
    {
      ClutterFrameInfo fast_frame = {
        .frame_counter = frame,
        .refresh_rate = 360.0f,
        .presentation_time = (now + (frame - 9) * 2778) * 1000,
      };

      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
      meta_stage_native_handle_frame_event (stage_native,
                                            COGL_FRAME_EVENT_SYNC,
                                            &fast_frame);
      g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
    }

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_60hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
}

static void
test_multimonitor_sync_ring_wraparound_rejects_stale_duplicate (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (MetaStageNative) stage_native =
    g_object_new (META_TYPE_STAGE_NATIVE, NULL);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_native);
  ClutterFrameInfo frame_10_60hz = {
    .frame_counter = 10,
    .refresh_rate = 60.0f,
    .presentation_time = (now + 16667) * 1000,
  };
  ClutterFrameInfo frame_negative = {
    .frame_counter = -1,
    .refresh_rate = 60.0f,
    .presentation_time = (now + 16667) * 1000,
  };
  int64_t frame;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_60hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);

  for (frame = 11; frame <= 44; frame++)
    {
      ClutterFrameInfo fast_frame = {
        .frame_counter = frame,
        .refresh_rate = 240.0f,
        .presentation_time = (now + (frame - 9) * 4167) * 1000,
      };

      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
      meta_stage_native_handle_frame_event (stage_native,
                                            COGL_FRAME_EVENT_SYNC,
                                            &fast_frame);
      g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
    }

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_negative);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);

  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_10_60hz);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
}

static void
test_multimonitor_unseen_frame_not_dropped_after_ring_wrap (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (MetaStageNative) stage_native =
    g_object_new (META_TYPE_STAGE_NATIVE, NULL);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (stage_native);
  ClutterFrameInfo frame_101_slow = {
    .frame_counter = 101,
    .refresh_rate = 60.0f,
    .presentation_time = (now + 16667) * 1000,
  };
  int64_t frame;

  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  for (frame = 102; frame <= 370; frame++)
    {
      ClutterFrameInfo fast_frame = {
        .frame_counter = frame,
        .refresh_rate = 240.0f,
        .presentation_time = (now + (frame - 100) * 4167) * 1000,
      };

      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
      meta_stage_native_handle_frame_event (stage_native,
                                            COGL_FRAME_EVENT_SYNC,
                                            &fast_frame);
      g_assert_cmpint (stage_cogl->pending_swaps, ==, 1);
    }

  meta_stage_native_handle_frame_event (stage_native,
                                        COGL_FRAME_EVENT_SYNC,
                                        &frame_101_slow);
  g_assert_cmpint (stage_cogl->pending_swaps, ==, 0);
}
#endif

static void
test_debug_fps_window_tracks_180hz_and_resets_after_idle_gap (void)
{
  gint64 now = g_get_monotonic_time ();
  g_autoptr (TestStageCogl) test_stage = create_test_stage (TRUE, 180.0f, now);
  ClutterStageCogl *stage_cogl = CLUTTER_STAGE_COGL (test_stage);
  gint64 presentation_time = now;
  int i;

  stage_cogl->debug_triple_buffering = TRUE;
  g_test_expect_message ("Clutter",
                         G_LOG_LEVEL_MESSAGE,
                         "Dynamic triple buffering 2 -> 3 "
                         "(reason=pending_flip_at_deadline, pending_swaps=2, "
                         "cooldown_ms=1000, double=1, triple=1, "
                         "full_redraw_fallbacks=0)");
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  _clutter_stage_cogl_note_swap_submitted (stage_cogl);
  g_test_assert_expected_messages ();

  for (i = 1; i <= 10; i++)
    {
      presentation_time += 5556;
      simulate_frame_presented (stage_cogl, i, 180.0f, presentation_time);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }

  g_assert_cmpuint (stage_cogl->debug_fps_frames, ==, 10);
  g_assert_cmpuint (stage_cogl->debug_fps_triple_frames, ==, 10);
  g_assert_cmpint (stage_cogl->debug_fps_max_delta_us, ==, 5556);

  g_test_expect_message ("Clutter",
                         G_LOG_LEVEL_MESSAGE,
                         "Dynamic triple buffering pacing: 179.99 fps "
                         "(target=180.00 Hz, frames=180, triple_frames=180, "
                         "max_frame_ms=5.56)");
  for (i = 11; i <= 180; i++)
    {
      presentation_time += 5556;
      simulate_frame_presented (stage_cogl, i, 180.0f, presentation_time);
      _clutter_stage_cogl_note_swap_submitted (stage_cogl);
    }
  g_test_assert_expected_messages ();

  g_assert_cmpuint (stage_cogl->debug_fps_frames, ==, 0);
  g_assert_cmpuint (stage_cogl->debug_fps_triple_frames, ==, 0);
  g_assert_cmpint (stage_cogl->debug_fps_max_delta_us, ==, 0);
  g_assert_cmpint (stage_cogl->debug_fps_window_start_us, ==, presentation_time);

  presentation_time += 5556;
  simulate_frame_presented (stage_cogl, 181, 180.0f, presentation_time);
  g_assert_cmpuint (stage_cogl->debug_fps_frames, ==, 1);

  presentation_time += 2 * G_USEC_PER_SEC;
  g_test_expect_message ("Clutter",
                         G_LOG_LEVEL_MESSAGE,
                         "Dynamic triple buffering 3 -> 2 "
                         "(reason=stability_window_reached, pending_swaps=0, "
                         "cooldown_ms=1000, double=1, triple=181, "
                         "full_redraw_fallbacks=0)");
  simulate_frame_presented (stage_cogl, 182, 180.0f, presentation_time);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (stage_cogl->debug_fps_frames, ==, 0);
  g_assert_cmpuint (stage_cogl->debug_fps_triple_frames, ==, 0);
  g_assert_cmpint (stage_cogl->debug_fps_max_delta_us, ==, 0);
  g_assert_cmpint (stage_cogl->debug_fps_window_start_us, ==, presentation_time);
}

int
main (int   argc,
      char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/triple-buffering/double-buffered-backend-blocks-on-single-pending-swap",
                   test_double_buffered_backend_blocks_on_single_pending_swap);
  g_test_add_func ("/triple-buffering/fast-frames-stay-double-buffered",
                   test_fast_frames_stay_double_buffered);
  g_test_add_func ("/triple-buffering/late-frame-promotes-to-triple-buffering-and-caps-at-two",
                   test_late_frame_promotes_to_triple_buffering_and_caps_at_two);
  g_test_add_func ("/triple-buffering/returns-to-double-buffering-when-idle",
                   test_returns_to_double_buffering_when_idle);
  g_test_add_func ("/triple-buffering/cooldown-probes-double-buffering-during-continuous-animation",
                   test_cooldown_probes_double_buffering_during_continuous_animation);
  g_test_add_func ("/triple-buffering/cooldown-scales-with-high-refresh-rate",
                   test_cooldown_scales_with_high_refresh_rate);
  g_test_add_func ("/triple-buffering/cooldown-exponential-backoff-and-reset-on-recovery",
                   test_cooldown_exponential_backoff_and_reset_on_recovery);
  g_test_add_func ("/triple-buffering/late-presentation-resets-cooldown-counter",
                   test_late_presentation_resets_cooldown_counter);
  g_test_add_func ("/triple-buffering/high-refresh-rate-sync-delay-budget",
                   test_high_refresh_rate_sync_delay_budget);
  g_test_add_func ("/triple-buffering/next-presentation-time-continuity-across-triple-to-double",
                   test_next_presentation_time_continuity_across_triple_to_double);
  g_test_add_func ("/triple-buffering/zero-refresh-rate-does-not-clobber-stage-refresh-rate",
                   test_zero_refresh_rate_does_not_clobber_stage_refresh_rate);
  g_test_add_func ("/triple-buffering/skip-sync-delay-respects-refresh-interval-when-swap-pending",
                   test_skip_sync_delay_respects_refresh_interval_when_swap_pending);
  g_test_add_func ("/triple-buffering/extra-sync-event-does-not-underflow-pending-swaps",
                   test_extra_sync_event_does_not_underflow_pending_swaps);
  g_test_add_func ("/triple-buffering/reset-clears-state-after-views-rebuilt",
                   test_reset_clears_state_after_views_rebuilt);
  g_test_add_func ("/triple-buffering/cooldown-caps-at-16s-and-resets-on-idle-drain",
                   test_cooldown_caps_at_16s_and_resets_on_idle_drain);
  g_test_add_func ("/triple-buffering/suspend-resume-stale-future-last-update-time-does-not-stall",
                   test_suspend_resume_stale_future_last_update_time_does_not_stall);
  g_test_add_func ("/triple-buffering/suspend-resume-huge-presentation-gap-resets-cooldown",
                   test_suspend_resume_huge_presentation_gap_resets_cooldown);
#ifdef HAVE_NATIVE_BACKEND
  g_test_add_func ("/triple-buffering/multimonitor-out-of-order-sync-does-not-leak-pending-swaps",
                   test_multimonitor_out_of_order_sync_does_not_leak_pending_swaps);
  g_test_add_func ("/triple-buffering/multimonitor-mixed-refresh-360hz-60hz-sync-dedup",
                   test_multimonitor_mixed_refresh_360hz_60hz_sync_dedup);
  g_test_add_func ("/triple-buffering/multimonitor-sync-ring-wraparound-rejects-stale-duplicate",
                   test_multimonitor_sync_ring_wraparound_rejects_stale_duplicate);
  g_test_add_func ("/triple-buffering/multimonitor-unseen-frame-not-dropped-after-ring-wrap",
                   test_multimonitor_unseen_frame_not_dropped_after_ring_wrap);
#endif
  g_test_add_func ("/triple-buffering/debug-fps-window-tracks-180hz-and-resets-after-idle-gap",
                   test_debug_fps_window_tracks_180hz_and_resets_after_idle_gap);

  return g_test_run ();
}
