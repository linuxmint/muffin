/*
 * Copyright (C) 2019 Red Hat Inc.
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
 *
 */

#include "config.h"

#include "compositor/meta-compositor-native.h"

#include "backends/meta-backend-private.h"
#include "backends/meta-crtc.h"
#include "backends/meta-cursor-renderer.h"
#include "backends/meta-logical-monitor.h"
#include "backends/meta-renderer-view.h"
#include "backends/native/meta-renderer-native.h"
#include "compositor/meta-surface-actor-wayland.h"
#include "wayland/meta-wayland-color-management.h"
#include "meta/meta-shaped-texture.h"
#include "meta/prefs.h"
#include "meta/util.h"
#include "wayland/meta-wayland-surface.h"

struct _MetaCompositorNative
{
    MetaCompositorServer parent;

    unsigned int n_scanout_views;
};

G_DEFINE_TYPE (MetaCompositorNative, meta_compositor_native,
               META_TYPE_COMPOSITOR_SERVER)

static GQuark quark_view_scanout_candidate;

typedef struct _ViewScanoutCandidate
{
    MetaWaylandSurface *surface;
    const char *blocked_reason;
} ViewScanoutCandidate;

static void
view_scanout_candidate_free (gpointer data)
{
    ViewScanoutCandidate *view_candidate = data;

    if (view_candidate->surface)
      meta_wayland_surface_set_scanout_candidate (view_candidate->surface,
                                                  NULL);
    g_clear_weak_pointer (&view_candidate->surface);
    g_free (view_candidate);
}

static ViewScanoutCandidate *
ensure_view_scanout_candidate (ClutterStageView *stage_view)
{
    ViewScanoutCandidate *view_candidate;

    view_candidate = g_object_get_qdata (G_OBJECT (stage_view),
                                         quark_view_scanout_candidate);
    if (!view_candidate)
      {
          view_candidate = g_new0 (ViewScanoutCandidate, 1);
          g_object_set_qdata_full (G_OBJECT (stage_view),
                                   quark_view_scanout_candidate,
                                   view_candidate,
                                   view_scanout_candidate_free);
      }

    return view_candidate;
}

/*
 * A cursor the backend can't put on a hardware plane is painted into the stage
 * framebuffer, which scanning out bypasses entirely — the pointer would vanish
 * over the scanned-out window.
 */
static gboolean
software_cursor_overlaps_view (const MetaRectangle *view_layout)
{
    MetaBackend *backend = meta_get_backend ();
    MetaCursorRenderer *cursor_renderer =
      meta_backend_get_cursor_renderer (backend);
    MetaCursorSprite *cursor_sprite;
    graphene_rect_t cursor_rect;
    graphene_rect_t view_rect;

    if (!cursor_renderer ||
        !meta_cursor_renderer_needs_overlay (cursor_renderer))
      return FALSE;

    cursor_sprite = meta_cursor_renderer_get_cursor (cursor_renderer);
    if (!cursor_sprite)
      return FALSE;

    cursor_rect = meta_cursor_renderer_calculate_rect (cursor_renderer,
                                                       cursor_sprite);
    view_rect = GRAPHENE_RECT_INIT (view_layout->x,
                                    view_layout->y,
                                    view_layout->width,
                                    view_layout->height);

    return graphene_rect_intersection (&view_rect, &cursor_rect, NULL);
}

static void
maybe_assign_primary_plane (MetaCompositor *compositor)
{
    MetaCompositorNative *compositor_native = META_COMPOSITOR_NATIVE (compositor);
    MetaBackend *backend = meta_get_backend ();
    MetaRenderer *renderer = meta_backend_get_renderer (backend);
    const char *gated_reason;
    unsigned int n_engaged = 0;
    const char *engaged_title = NULL;
    const char *blocked_reason = NULL;
    GList *l;
    MetaWaylandSurface *claimed_surfaces[16];
    unsigned int n_claimed_surfaces = 0;

    /* Opt-in, like X11 unredirection: handing a client's buffer straight to the
     * plane constrains it to scanout-capable memory, which on a small-VRAM GPU
     * can turn a working fullscreen game into an out-of-memory crash. A latency
     * win is not worth that by default.
     */
    if (!meta_prefs_get_scanout_fullscreen_windows ())
      gated_reason = "scanout-fullscreen-windows is off";
    else if (meta_compositor_is_unredirect_inhibited (compositor))
      gated_reason = "unredirect inhibited";
    else
      gated_reason = NULL;

    for (l = meta_renderer_get_views (renderer); l; l = l->next)
      {
          ClutterStageView *stage_view = l->data;
          ViewScanoutCandidate *view_candidate =
            ensure_view_scanout_candidate (stage_view);
          MetaWaylandSurface *old_candidate = view_candidate->surface;
          MetaWaylandSurface *new_candidate = NULL;
          MetaCrtc *crtc = NULL;
          MetaRectangle view_layout;
          MetaWindowActor *window_actor;
          MetaWindow *window;
          CoglFramebuffer *framebuffer;
          CoglOnscreen *onscreen;
          MetaSurfaceActor *surface_actor;
          MetaSurfaceActorWayland *surface_actor_wayland;
          MetaWaylandSurface *surface;
          const char *reason = NULL;
          gboolean view_is_hdr;
          gboolean surface_is_pq;
          char detail[64] = "";
          g_autoptr (CoglScanout) scanout = NULL;

          if (gated_reason)
            {
              reason = gated_reason;
              goto reconcile;
            }

          clutter_stage_view_get_layout (stage_view, &view_layout);

          reason = "no window on view";
          window_actor =
            meta_compositor_get_top_window_actor_for_view (compositor,
                                                           stage_view);
          if (!window_actor)
            goto reconcile;

          reason = "no scanout candidate";
          surface_actor = meta_window_actor_get_scanout_candidate (window_actor,
                                                                   &reason);
          if (!surface_actor)
            goto reconcile;

          reason = "no window";
          window = meta_window_actor_get_meta_window (window_actor);
          if (!window)
            goto reconcile;

          reason = "window does not cover view";
          if (!meta_rectangle_equal (&window->buffer_rect, &view_layout))
            {
                /* Only interesting where a candidate is being lost; ordinary
                 * non-fullscreen windows fail this every frame. */
                if (old_candidate)
                  meta_topic (META_DEBUG_SCANOUT,
                              "candidate lost: window %d,%d %dx%d != "
                              "view %d,%d %dx%d\n",
                              window->buffer_rect.x, window->buffer_rect.y,
                              window->buffer_rect.width,
                              window->buffer_rect.height,
                              view_layout.x, view_layout.y,
                              view_layout.width, view_layout.height);
                goto reconcile;
            }

          /* An HDR view composites into an offscreen too, but a surface
           * already in PQ / BT.2020 can go to its onscreen as is. Any other
           * offscreen (a rotated view) rules scanout out. */
          view_is_hdr = META_IS_RENDERER_VIEW (stage_view) &&
            meta_renderer_view_get_hdr_sdr_white (META_RENDERER_VIEW (stage_view)) > 0.0f;

          reason = "view has no onscreen framebuffer";
          framebuffer = clutter_stage_view_get_framebuffer (stage_view);
          if (!cogl_is_onscreen (framebuffer) && !view_is_hdr)
            goto reconcile;
          framebuffer = clutter_stage_view_get_onscreen (stage_view);
          if (!cogl_is_onscreen (framebuffer))
            goto reconcile;
          onscreen = COGL_ONSCREEN (framebuffer);

          reason = "not a KMS CRTC";
          crtc = meta_onscreen_native_get_crtc (onscreen);
          if (!crtc || !META_IS_GPU_KMS (crtc->gpu))
            goto reconcile;

          reason = "not a wayland surface";
          if (!META_IS_SURFACE_ACTOR_WAYLAND (surface_actor))
            goto reconcile;

          reason = "surface obscured";
          if (meta_surface_actor_is_obscured (surface_actor))
            goto reconcile;

          /* Scanout substitutes opaque formats, so translucent content must
           * keep compositing or it would render opaque on the plane. */
          reason = "surface not opaque";
          if (!meta_surface_actor_is_opaque (surface_actor))
            goto reconcile;

          reason = "no wayland surface";
          surface_actor_wayland = META_SURFACE_ACTOR_WAYLAND (surface_actor);
          surface = meta_surface_actor_wayland_get_surface (surface_actor_wayland);
          if (!surface)
            goto reconcile;

          /* Scanout shows the client's pixels untouched, so they must already
           * be in the encoding the output is driven with. */
          surface_is_pq =
            surface->color.encoding == META_WAYLAND_COLOR_ENCODING_PQ_BT2020;
          reason = "HDR surface on an SDR output";
          if (surface_is_pq && !view_is_hdr)
            goto reconcile;
          reason = "SDR surface on an HDR output";
          if (!surface_is_pq && view_is_hdr)
            goto reconcile;

          /* Checked before candidacy so that surfaces which can never scan out
           * are not steered into scanout-capable buffer allocations for
           * nothing. */
          reason = "surface not scanout-capable";
          if (!crtc->config || !crtc->config->mode)
            goto reconcile;

          if (!meta_wayland_surface_can_scanout_untransformed (surface,
                                                               crtc->config->mode->width,
                                                               crtc->config->mode->height))
            {
                int buffer_width, buffer_height;

                meta_wayland_surface_get_buffer_size (surface,
                                                      &buffer_width,
                                                      &buffer_height);
                g_snprintf (detail, sizeof (detail),
                            " (buffer %dx%d vs mode %dx%d)",
                            buffer_width, buffer_height,
                            crtc->config->mode->width,
                            crtc->config->mode->height);
                goto reconcile;
            }

          /* Mirrored monitors hand several views the same layout and the same
           * surface, but a surface tracks a single candidate CRTC. Letting
           * every view claim it would rewrite it — and re-send the client's
           * feedback — twice a frame, forever. The first view owns candidacy;
           * the others can still scan out. */
          {
            gboolean already_claimed = FALSE;
            unsigned int i;

            for (i = 0; i < n_claimed_surfaces; i++)
              {
                if (claimed_surfaces[i] == surface)
                  {
                    already_claimed = TRUE;
                    break;
                  }
              }

            if (!already_claimed)
              {
                /* Past the array's capacity a surface can be claimed by more
                 * than one view, as it was before this dedupe existed. */
                if (n_claimed_surfaces < G_N_ELEMENTS (claimed_surfaces))
                  claimed_surfaces[n_claimed_surfaces++] = surface;

                new_candidate = surface;
              }
          }

          /* Transient, unlike the checks above, so they are tested only after
           * candidacy is claimed: the surface stays a scanout candidate
           * through an animation, it just cannot be flipped during one.
           * Dropping candidacy would clear the client's scanout tranche and
           * cost it a full buffer renegotiation once the effect ends. */
          reason = "effect in progress";
          if (meta_window_actor_effect_in_progress (window_actor))
            goto reconcile;

          reason = "actor has transitions";
          if (clutter_actor_has_transitions (CLUTTER_ACTOR (window_actor)))
            goto reconcile;

          reason = "software cursor over view";
          if (software_cursor_overlaps_view (&view_layout))
            goto reconcile;

          reason = "buffer not scanout-compatible";
          scanout = meta_surface_actor_wayland_try_acquire_scanout (surface_actor_wayland,
                                                                    onscreen);
          if (!scanout)
            goto reconcile;

          reason = NULL;
          clutter_stage_view_assign_next_scanout (stage_view, scanout);

          n_engaged++;
          if (!engaged_title)
            engaged_title = meta_window_get_title (window);

reconcile:
          if (reason)
            blocked_reason = reason;

          /* Every reason above is a static literal, so a pointer compare is
           * enough to tell a new block from the same one repeating. Without
           * this a view that can never scan out logs once per frame. */
          if (reason != view_candidate->blocked_reason)
            {
                if (reason)
                  meta_topic (META_DEBUG_SCANOUT, "scanout blocked: %s%s\n",
                              reason, detail);
                view_candidate->blocked_reason = reason;
            }

          /* A view only consumes its assignment if it goes on to redraw, so an
           * assignment left from an earlier frame would be flipped once this
           * view finally repaints — showing a stale buffer instead of the
           * content that made it stop qualifying. */
          if (!scanout)
            clutter_stage_view_assign_next_scanout (stage_view, NULL);

          if (old_candidate && old_candidate != new_candidate)
            {
                meta_wayland_surface_set_scanout_candidate (old_candidate, NULL);
                g_clear_weak_pointer (&view_candidate->surface);
            }

          if (new_candidate)
            {
                if (new_candidate != old_candidate)
                  meta_topic (META_DEBUG_SCANOUT,
                              "scanout candidate set (crtc %ld)\n",
                              crtc->crtc_id);

                meta_wayland_surface_set_scanout_candidate (new_candidate, crtc);
                g_set_weak_pointer (&view_candidate->surface, new_candidate);
            }
      }

    if (n_engaged != compositor_native->n_scanout_views)
      {
          if (n_engaged > 0)
            meta_topic (META_DEBUG_SCANOUT,
                        "direct scanout engaged on %u view(s) ('%s')\n",
                        n_engaged,
                        engaged_title ? engaged_title : "(untitled)");
          else
            meta_topic (META_DEBUG_SCANOUT, "direct scanout disengaged: %s\n",
                        blocked_reason ? blocked_reason : "no reason recorded");

          compositor_native->n_scanout_views = n_engaged;
      }
}

/* A PQ surface covering an HDR view is scanned out when it can be. When it
 * is not (another format than the onscreen's, or scanout turned off), going
 * through the 8 bit offscreen would bring it down to SDR: the view copies it
 * to its 10 bit onscreen as is instead. Unlike scanout this needs no
 * scanout-capable buffer, so it does not depend on
 * scanout-fullscreen-windows. */
static CoglTexture *
find_hdr_passthrough_texture (MetaCompositor   *compositor,
                              ClutterStageView *stage_view)
{
    MetaRectangle view_layout;
    MetaWindowActor *window_actor;
    MetaWindow *window;
    MetaSurfaceActor *surface_actor;
    MetaWaylandSurface *surface;
    MetaShapedTexture *stex;
    CoglFramebuffer *onscreen;
    MetaCrtc *crtc;
    const char *reason = NULL;

    if (!META_IS_RENDERER_VIEW (stage_view) ||
        meta_renderer_view_get_hdr_sdr_white (META_RENDERER_VIEW (stage_view)) <= 0.0f)
      return NULL;

    window_actor =
      meta_compositor_get_top_window_actor_for_view (compositor, stage_view);
    if (!window_actor)
      return NULL;

    surface_actor = meta_window_actor_get_scanout_candidate (window_actor,
                                                             &reason);
    if (!surface_actor || !META_IS_SURFACE_ACTOR_WAYLAND (surface_actor))
      return NULL;

    window = meta_window_actor_get_meta_window (window_actor);
    clutter_stage_view_get_layout (stage_view, &view_layout);
    if (!window || !meta_rectangle_equal (&window->buffer_rect, &view_layout))
      return NULL;

    surface = meta_surface_actor_wayland_get_surface (
      META_SURFACE_ACTOR_WAYLAND (surface_actor));
    if (!surface ||
        surface->color.encoding != META_WAYLAND_COLOR_ENCODING_PQ_BT2020)
      return NULL;

    if (meta_surface_actor_is_obscured (surface_actor) ||
        !meta_surface_actor_is_opaque (surface_actor))
      return NULL;

    onscreen = clutter_stage_view_get_onscreen (stage_view);
    if (!cogl_is_onscreen (onscreen))
      return NULL;

    crtc = meta_onscreen_native_get_crtc (COGL_ONSCREEN (onscreen));
    if (!crtc || !crtc->config || !crtc->config->mode ||
        crtc->config->transform != META_MONITOR_TRANSFORM_NORMAL)
      return NULL;

    if (!meta_wayland_surface_can_scanout_untransformed (surface,
                                                         crtc->config->mode->width,
                                                         crtc->config->mode->height))
      return NULL;

    /* Anything painted over the window would be lost. */
    if (meta_window_actor_effect_in_progress (window_actor) ||
        clutter_actor_has_transitions (CLUTTER_ACTOR (window_actor)) ||
        software_cursor_overlaps_view (&view_layout))
      return NULL;

    stex = meta_surface_actor_get_texture (surface_actor);
    return stex ? meta_shaped_texture_get_texture (stex) : NULL;
}

static void
maybe_assign_hdr_passthrough (MetaCompositor *compositor)
{
    MetaRenderer *renderer = meta_backend_get_renderer (meta_get_backend ());
    GList *l;

    for (l = meta_renderer_get_views (renderer); l; l = l->next)
      {
          ClutterStageView *stage_view = l->data;

          clutter_stage_view_set_passthrough_texture (
            stage_view, find_hdr_passthrough_texture (compositor, stage_view));
      }
}

static void
meta_compositor_native_pre_paint (MetaCompositor *compositor)
{
    MetaCompositorClass *parent_class;

    maybe_assign_primary_plane (compositor);
    maybe_assign_hdr_passthrough (compositor);

    parent_class = META_COMPOSITOR_CLASS (meta_compositor_native_parent_class);
    parent_class->pre_paint (compositor);
}

MetaCompositorNative *
meta_compositor_native_new (MetaDisplay *display)
{
    return g_object_new (META_TYPE_COMPOSITOR_NATIVE,
                         "display", display,
                         NULL);
}

static void
meta_compositor_native_init (MetaCompositorNative *compositor_native)
{
}

static void
meta_compositor_native_class_init (MetaCompositorNativeClass *klass)
{
    MetaCompositorClass *compositor_class = META_COMPOSITOR_CLASS (klass);

    compositor_class->pre_paint = meta_compositor_native_pre_paint;

    quark_view_scanout_candidate =
      g_quark_from_static_string ("-meta-compositor-native-view-scanout-candidate");
}
