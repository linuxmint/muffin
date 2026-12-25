/* -*- mode: C; c-file-style: "gnu"; indent-tabs-mode: nil; -*- */

/*
 * Copyright (C) 2013 Red Hat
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
 * Written by:
 *     Jasper St. Pierre <jstpierre@mecheye.net>
 */

#include "config.h"

#include "compositor/meta-surface-actor-wayland.h"

#include <math.h>

#include "backends/meta-backend-private.h"
#include "backends/meta-logical-monitor.h"
#include "cogl/cogl-wayland-server.h"
#include "compositor/meta-shaped-texture-private.h"
#include "compositor/region-utils.h"
#include "core/window-private.h"
#include "meta/meta-window-actor.h"
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-subsurface.h"
#include "wayland/meta-window-wayland.h"

struct _MetaSurfaceActorWayland
{
  MetaSurfaceActor parent;

  MetaWaylandSurface *surface;
};

G_DEFINE_TYPE (MetaSurfaceActorWayland,
               meta_surface_actor_wayland,
               META_TYPE_SURFACE_ACTOR)

static void
meta_surface_actor_wayland_process_damage (MetaSurfaceActor *actor,
                                           int               x,
                                           int               y,
                                           int               width,
                                           int               height)
{
  meta_surface_actor_update_area (actor, x, y, width, height);
}

static void
meta_surface_actor_wayland_pre_paint (MetaSurfaceActor *actor)
{
}

static gboolean
meta_surface_actor_wayland_is_opaque (MetaSurfaceActor *actor)
{
  MetaShapedTexture *stex = meta_surface_actor_get_texture (actor);

  return meta_shaped_texture_is_opaque (stex);
}

CoglScanout *
meta_surface_actor_wayland_try_acquire_scanout (MetaSurfaceActorWayland *self,
                                                CoglOnscreen            *onscreen)
{
  MetaWaylandSurface *surface;
  CoglScanout *scanout;

  surface = meta_surface_actor_wayland_get_surface (self);
  scanout = meta_wayland_surface_try_acquire_scanout (surface, onscreen);
  if (!scanout)
    return NULL;

  return scanout;
}

static float
align_to_pixels (float value,
                 float scale)
{
  return roundf (value * scale) / scale;
}

/*
 * Under a fractional scale, logical coordinates mostly fall between physical
 * pixels, and a buffer painted there gets resampled and looks soft. Work out how
 * far to move and resize the actor so it covers exactly the pixels the client
 * rendered for, using the rounding wp_fractional_scale_v1 expects: window
 * positions, subsurface offsets and sizes land on whole physical pixels.
 */
static gboolean
get_pixel_alignment (MetaSurfaceActorWayland *self,
                     float                   *x_offset,
                     float                   *y_offset,
                     float                   *x_scale,
                     float                   *y_scale)
{
  ClutterActor *actor = CLUTTER_ACTOR (self);
  ClutterActor *parent = clutter_actor_get_parent (actor);
  MetaWaylandSurface *surface = self->surface;
  MetaWindow *window;
  float scale;
  float window_x, window_y;
  float x, y, width, height;
  float aligned_x, aligned_y;
  int sub_x = 0, sub_y = 0;

  /* Surface actors nested in another surface actor (layer-shell subsurfaces)
   * are left alone. */
  if (!surface || !parent || !META_IS_WINDOW_ACTOR (parent))
    return FALSE;

  window = meta_window_actor_get_meta_window (META_WINDOW_ACTOR (parent));
  if (!window || window->unmanaging || !window->monitor ||
      !META_IS_WINDOW_WAYLAND (window))
    return FALSE;

  scale = meta_logical_monitor_get_scale (window->monitor);
  if (G_APPROX_VALUE (scale, roundf (scale), FLT_EPSILON))
    return FALSE;

  clutter_actor_get_position (parent, &window_x, &window_y);
  clutter_actor_get_position (actor, &x, &y);
  clutter_actor_get_size (actor, &width, &height);
  if (width <= 0.f || height <= 0.f)
    return FALSE;

  if (META_IS_WAYLAND_SUBSURFACE (surface->role))
    {
      sub_x = surface->sub.x;
      sub_y = surface->sub.y;

      aligned_x = aligned_y = 0.f;
      for (;
           surface && META_IS_WAYLAND_SUBSURFACE (surface->role);
           surface = surface->sub.parent)
        {
          aligned_x += align_to_pixels (surface->sub.x, scale);
          aligned_y += align_to_pixels (surface->sub.y, scale);
        }
    }
  else
    {
      aligned_x = align_to_pixels (x, scale);
      aligned_y = align_to_pixels (y, scale);
    }

  window_x -= window->monitor->rect.x;
  window_y -= window->monitor->rect.y;

  *x_offset = align_to_pixels (window_x, scale) - window_x + aligned_x - x;
  *y_offset = align_to_pixels (window_y, scale) - window_y + aligned_y - y;
  *x_scale = (align_to_pixels (sub_x + width, scale) -
              align_to_pixels (sub_x, scale)) / width;
  *y_scale = (align_to_pixels (sub_y + height, scale) -
              align_to_pixels (sub_y, scale)) / height;

  return TRUE;
}

static void
meta_surface_actor_wayland_apply_transform (ClutterActor  *actor,
                                            ClutterMatrix *matrix)
{
  MetaSurfaceActorWayland *self = META_SURFACE_ACTOR_WAYLAND (actor);
  ClutterActorClass *parent_class =
    CLUTTER_ACTOR_CLASS (meta_surface_actor_wayland_parent_class);
  float x_offset, y_offset, x_scale, y_scale;

  if (!get_pixel_alignment (self, &x_offset, &y_offset, &x_scale, &y_scale))
    {
      parent_class->apply_transform (actor, matrix);
      return;
    }

  cogl_matrix_translate (matrix, x_offset, y_offset, 0.f);
  parent_class->apply_transform (actor, matrix);
  cogl_matrix_scale (matrix, x_scale, y_scale, 1.f);
}

static void
meta_surface_actor_wayland_dispose (GObject *object)
{
  MetaSurfaceActorWayland *self = META_SURFACE_ACTOR_WAYLAND (object);
  MetaShapedTexture *stex;

  stex = meta_surface_actor_get_texture (META_SURFACE_ACTOR (self));
  if (stex)
    meta_shaped_texture_set_texture (stex, NULL);

  if (self->surface)
    {
      g_object_remove_weak_pointer (G_OBJECT (self->surface),
                                    (gpointer *) &self->surface);
      self->surface = NULL;
    }

  G_OBJECT_CLASS (meta_surface_actor_wayland_parent_class)->dispose (object);
}

static void
meta_surface_actor_wayland_class_init (MetaSurfaceActorWaylandClass *klass)
{
  MetaSurfaceActorClass *surface_actor_class = META_SURFACE_ACTOR_CLASS (klass);
  ClutterActorClass *actor_class = CLUTTER_ACTOR_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  actor_class->apply_transform = meta_surface_actor_wayland_apply_transform;

  surface_actor_class->process_damage = meta_surface_actor_wayland_process_damage;
  surface_actor_class->pre_paint = meta_surface_actor_wayland_pre_paint;
  surface_actor_class->is_opaque = meta_surface_actor_wayland_is_opaque;

  object_class->dispose = meta_surface_actor_wayland_dispose;
}

static void
meta_surface_actor_wayland_init (MetaSurfaceActorWayland *self)
{
}

MetaSurfaceActor *
meta_surface_actor_wayland_new (MetaWaylandSurface *surface)
{
  MetaSurfaceActorWayland *self = g_object_new (META_TYPE_SURFACE_ACTOR_WAYLAND, NULL);

  g_assert (meta_is_wayland_compositor ());

  self->surface = surface;
  g_object_add_weak_pointer (G_OBJECT (self->surface),
                             (gpointer *) &self->surface);

  return META_SURFACE_ACTOR (self);
}

MetaWaylandSurface *
meta_surface_actor_wayland_get_surface (MetaSurfaceActorWayland *self)
{
  return self->surface;
}
