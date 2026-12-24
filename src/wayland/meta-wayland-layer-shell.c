/*
 * Copyright (C) 2024 Linux Mint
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

#include "wayland/meta-wayland-layer-shell.h"

#include "backends/meta-backend-private.h"
#include "backends/meta-logical-monitor.h"
#include "backends/meta-monitor.h"
#include "compositor/compositor-private.h"
#include "compositor/meta-surface-actor-wayland.h"
#include "core/display-private.h"
#include "core/meta-workspace-manager-private.h"
#include "core/workspace-private.h"
#include "meta/boxes.h"
#include "meta/util.h"
#include "wayland/meta-wayland-keyboard.h"
#include "wayland/meta-wayland-outputs.h"
#include "wayland/meta-wayland-private.h"
#include "wayland/meta-wayland-seat.h"
#include "wayland/meta-wayland-surface.h"
#include "wayland/meta-wayland-versions.h"
#include "wayland/meta-wayland-xdg-shell.h"
#include "wayland/meta-window-wayland.h"

#include "wlr-layer-shell-unstable-v1-server-protocol.h"

/* Layer shell global */
struct _MetaWaylandLayerShell
{
  GObject parent;
  GList *shell_resources;
  GList *layer_surfaces;
  MetaWaylandCompositor *compositor;
  gulong workareas_changed_handler_id;
  gulong monitors_changed_handler_id;
};

enum
{
  LAYER_SHELL_SIGNAL_LAYER_SURFACE_MAPPED,
  LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED,
  LAYER_SHELL_N_SIGNALS
};

static guint layer_shell_signals[LAYER_SHELL_N_SIGNALS];

G_DEFINE_TYPE (MetaWaylandLayerShell, meta_wayland_layer_shell, G_TYPE_OBJECT)

/* Layer surface state (pending/current) */
typedef struct
{
  uint32_t anchor;
  int32_t exclusive_zone;
  uint32_t exclusive_edge;
  struct {
    int32_t top;
    int32_t right;
    int32_t bottom;
    int32_t left;
  } margin;
  uint32_t desired_width;
  uint32_t desired_height;
  MetaLayerShellLayer layer;
  uint32_t keyboard_interactivity;
} MetaWaylandLayerSurfaceState;

/* Layer surface */
struct _MetaWaylandLayerSurface
{
  MetaWaylandShellSurface parent;

  struct wl_resource *resource;
  MetaWaylandOutput *output;
  char *namespace;
  MetaLayerShellLayer initial_layer;

  MetaWaylandLayerSurfaceState current;
  MetaWaylandLayerSurfaceState pending;

  uint32_t configure_serial;
  gboolean configured;
  gboolean mapped;
  gboolean closed;

  uint32_t last_sent_width;
  uint32_t last_sent_height;
  gboolean has_sent_configure;

  gulong output_destroyed_handler_id;
};

G_DEFINE_TYPE (MetaWaylandLayerSurface, meta_wayland_layer_surface,
               META_TYPE_WAYLAND_SHELL_SURFACE)

enum
{
  PROP_0,
  PROP_OUTPUT,
  PROP_NAMESPACE,
  PROP_INITIAL_LAYER,
  N_PROPS
};

static GParamSpec *layer_surface_props[N_PROPS] = { NULL, };

static void meta_wayland_layer_surface_send_configure (MetaWaylandLayerSurface *layer_surface);
static void meta_wayland_layer_surface_send_configure_full (MetaWaylandLayerSurface *layer_surface,
                                                            gboolean                 only_if_changed);
static void meta_wayland_layer_shell_sync_keyboard_focus (MetaWaylandCompositor *compositor);
static gboolean layer_wants_window (MetaLayerShellLayer layer);
static void apply_window_type_for_layer (MetaWaylandLayerSurface *layer_surface,
                                         MetaWindow              *window);

static MetaWaylandLayerShell *
meta_wayland_layer_shell_from_compositor (MetaWaylandCompositor *compositor)
{
  return g_object_get_data (G_OBJECT (compositor), "-meta-wayland-layer-shell");
}

static const char *
layer_surface_name (MetaWaylandLayerSurface *layer_surface)
{
  if (!layer_surface || !layer_surface->namespace)
    return "(null)";

  return layer_surface->namespace;
}

static const char *
layer_surface_output_name (MetaWaylandOutput *output)
{
  GList *monitors;

  if (!output || !output->logical_monitor)
    return "(none - primary)";

  monitors = meta_logical_monitor_get_monitors (output->logical_monitor);
  if (!monitors)
    return "(unknown)";

  return meta_monitor_get_connector (monitors->data);
}

static const char *
side_to_string (MetaSide side)
{
  switch (side)
    {
    case META_SIDE_TOP:
      return "top";
    case META_SIDE_BOTTOM:
      return "bottom";
    case META_SIDE_LEFT:
      return "left";
    case META_SIDE_RIGHT:
      return "right";
    }

  return "?";
}

#ifdef WITH_VERBOSE_MODE
static void
log_state_change (MetaWaylandLayerSurface            *layer_surface,
                  const MetaWaylandLayerSurfaceState *old_state,
                  const MetaWaylandLayerSurfaceState *state)
{
  g_autoptr (GString) changes = NULL;

  if (!meta_is_verbose ())
    return;

  changes = g_string_new (NULL);

  if (state->anchor != old_state->anchor)
    g_string_append_printf (changes, " anchor %u->%u",
                            old_state->anchor, state->anchor);
  if (state->exclusive_zone != old_state->exclusive_zone)
    g_string_append_printf (changes, " exclusive_zone %d->%d",
                            old_state->exclusive_zone, state->exclusive_zone);
  if (state->exclusive_edge != old_state->exclusive_edge)
    g_string_append_printf (changes, " exclusive_edge %u->%u",
                            old_state->exclusive_edge, state->exclusive_edge);
  if (state->desired_width != old_state->desired_width ||
      state->desired_height != old_state->desired_height)
    g_string_append_printf (changes, " size %ux%u->%ux%u",
                            old_state->desired_width, old_state->desired_height,
                            state->desired_width, state->desired_height);
  if (state->margin.top != old_state->margin.top ||
      state->margin.right != old_state->margin.right ||
      state->margin.bottom != old_state->margin.bottom ||
      state->margin.left != old_state->margin.left)
    g_string_append_printf (changes, " margin %d,%d,%d,%d->%d,%d,%d,%d",
                            old_state->margin.top, old_state->margin.right,
                            old_state->margin.bottom, old_state->margin.left,
                            state->margin.top, state->margin.right,
                            state->margin.bottom, state->margin.left);
  if (state->keyboard_interactivity != old_state->keyboard_interactivity)
    g_string_append_printf (changes, " keyboard_interactivity %u->%u",
                            old_state->keyboard_interactivity,
                            state->keyboard_interactivity);

  /* Layer changes have their own message from handle_layer_change (). */
  if (changes->len == 0)
    return;

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface %s committed:%s\n",
              layer_surface_name (layer_surface),
              changes->str);
}
#endif /* WITH_VERBOSE_MODE */

/* Also emitted when a mapped surface enters or leaves the wallpaper tier by
 * changing layer (handle_layer_change ()), not only on a real map or unmap:
 * what the handlers track is which surface is currently the wallpaper. */
static void
emit_layer_surface_signal (MetaWaylandLayerSurface *layer_surface,
                           MetaWaylandSurface      *surface,
                           guint                    signal)
{
  MetaWaylandLayerShell *layer_shell;

  if (!surface || !surface->compositor)
    return;

  layer_shell = meta_wayland_layer_shell_from_compositor (surface->compositor);
  if (layer_shell)
    g_signal_emit (layer_shell, layer_shell_signals[signal], 0, layer_surface);
}

static void
on_workareas_changed (MetaDisplay           *display,
                      MetaWaylandLayerShell *layer_shell)
{
  meta_wayland_layer_shell_on_workarea_changed (layer_shell->compositor);
}

static void
on_monitors_changed (MetaMonitorManager    *monitor_manager,
                     MetaWaylandLayerShell *layer_shell)
{
  meta_wayland_layer_shell_on_monitors_changed (layer_shell->compositor);
}

static void
meta_wayland_layer_shell_ensure_signal_connected (MetaWaylandLayerShell *layer_shell)
{
  MetaDisplay *display;

  if (layer_shell->workareas_changed_handler_id != 0)
    return;

  display = meta_get_display ();
  if (!display)
    return;

  layer_shell->workareas_changed_handler_id =
    g_signal_connect (display, "workareas-changed",
                      G_CALLBACK (on_workareas_changed),
                      layer_shell);

  /* "monitors-changed", not "monitors-changed-internal": the latter is where
   * the Wayland outputs refresh their logical monitors, and we must read those
   * after that has happened. */
  layer_shell->monitors_changed_handler_id =
    g_signal_connect (meta_monitor_manager_get (), "monitors-changed",
                      G_CALLBACK (on_monitors_changed),
                      layer_shell);
}

static MetaSide
get_strut_side_from_anchor (uint32_t anchor)
{
  gboolean anchored_top = !!(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP);
  gboolean anchored_bottom = !!(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
  gboolean anchored_left = !!(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
  gboolean anchored_right = !!(anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);

  gboolean single_horizontal = (anchored_left != anchored_right);
  gboolean single_vertical = (anchored_top != anchored_bottom);

  /* Per spec, an exclusive zone only takes effect when anchored to exactly
   * one edge, or one edge plus both perpendicular edges; corner anchors
   * resolve to no edge (matching wlroots). */
  if (single_vertical && !single_horizontal)
    return anchored_top ? META_SIDE_TOP : META_SIDE_BOTTOM;

  if (single_horizontal && !single_vertical)
    return anchored_left ? META_SIDE_LEFT : META_SIDE_RIGHT;

  return -1;
}

/* An explicit exclusive edge (v5) overrides the anchor-derived side; it lets
 * corner- or fully-anchored surfaces disambiguate where their zone applies. */
static MetaSide
get_strut_side_for_state (const MetaWaylandLayerSurfaceState *state)
{
  switch (state->exclusive_edge)
    {
    case ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP:
      return META_SIDE_TOP;
    case ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM:
      return META_SIDE_BOTTOM;
    case ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT:
      return META_SIDE_LEFT;
    case ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT:
      return META_SIDE_RIGHT;
    default:
      return get_strut_side_from_anchor (state->anchor);
    }
}

/* The monitor this surface is placed on: its bound output's, or the primary
 * monitor when it bound none - binding an output is optional. */
static MetaLogicalMonitor *
get_layer_surface_logical_monitor (MetaWaylandLayerSurface *layer_surface)
{
  MetaBackend *backend;
  MetaMonitorManager *monitor_manager;

  if (layer_surface->output && layer_surface->output->logical_monitor)
    return layer_surface->output->logical_monitor;

  backend = meta_get_backend ();
  monitor_manager = meta_backend_get_monitor_manager (backend);
  return meta_monitor_manager_get_primary_logical_monitor (monitor_manager);
}

/* A layer surface belongs to exactly one output - its bound output, or the
 * one the compositor placed it on. Report it as being on that monitor only,
 * rather than every monitor its actor geometrically overlaps: a client reads
 * wl_output.scale from the outputs it enters, so overlapping a neighbouring
 * monitor (e.g. a full-width panel that briefly renders oversized) makes it
 * pick up that monitor's scale and draw at the wrong size. */
static gboolean
meta_wayland_layer_surface_is_on_logical_monitor (MetaWaylandSurfaceRole *surface_role,
                                                  MetaLogicalMonitor     *logical_monitor)
{
  MetaWaylandLayerSurface *layer_surface =
    META_WAYLAND_LAYER_SURFACE (surface_role);

  return get_layer_surface_logical_monitor (layer_surface) == logical_monitor;
}

/* Like windows (get_window_geometry_scale_for_logical_monitor): when stage
 * views are not scaled, the stage is in physical pixels and logical-unit
 * client geometry must be scaled by the monitor scale. */
static double
meta_wayland_layer_surface_get_geometry_scale (MetaWaylandActorSurface *actor_surface)
{
  MetaWaylandLayerSurface *layer_surface =
    META_WAYLAND_LAYER_SURFACE (actor_surface);
  MetaLogicalMonitor *logical_monitor;

  if (meta_is_stage_views_scaled ())
    return 1;

  logical_monitor = get_layer_surface_logical_monitor (layer_surface);
  if (!logical_monitor)
    return 1;

  return (int) meta_logical_monitor_get_scale (logical_monitor);
}

static int
get_layer_surface_scale (MetaWaylandLayerSurface *layer_surface)
{
  return (int) meta_wayland_layer_surface_get_geometry_scale (
    META_WAYLAND_ACTOR_SURFACE (layer_surface));
}

/* Total exclusive-zone offset from the OTHER layer surfaces on the same edge
 * that were created before this one. layer_surfaces is kept in reverse creation
 * order (newest first, see layer_shell_get_layer_surface ()), so the surfaces
 * appearing AFTER this one in the list are the older ones, and they sit closer
 * to the edge. */
static int
get_other_layer_surfaces_exclusive_offset (MetaWaylandLayerSurface *layer_surface,
                                           MetaWaylandCompositor   *compositor,
                                           MetaSide                 side)
{
  MetaWaylandLayerShell *layer_shell;
  GList *l;
  int offset = 0;
  gboolean found_self = FALSE;

  layer_shell = meta_wayland_layer_shell_from_compositor (compositor);
  if (!layer_shell)
    return 0;

  /* Iterate through all layer surfaces. Surfaces after this one in the list
   * were created earlier and are "before" us for stacking purposes. */
  for (l = layer_shell->layer_surfaces; l; l = l->next)
    {
      MetaWaylandLayerSurface *other = l->data;

      if (other == layer_surface)
        {
          found_self = TRUE;
          continue;
        }

      /* Only count surfaces that come after us (created before us) */
      if (!found_self)
        continue;

      /* Only count mapped surfaces with exclusive_zone > 0 on the same edge
       * of the same monitor */
      if (!other->mapped || other->current.exclusive_zone <= 0)
        continue;

      if (get_layer_surface_logical_monitor (other) !=
          get_layer_surface_logical_monitor (layer_surface))
        continue;

      MetaSide other_side = get_strut_side_for_state (&other->current);
      if (other_side != side)
        continue;

      /* Add this surface's exclusive zone (plus its margin on this edge),
       * scaled from the client's logical units to stage units */
      int other_scale = get_layer_surface_scale (other);

      switch (side)
        {
        case META_SIDE_TOP:
          offset += (other->current.exclusive_zone + other->current.margin.top) * other_scale;
          break;
        case META_SIDE_BOTTOM:
          offset += (other->current.exclusive_zone + other->current.margin.bottom) * other_scale;
          break;
        case META_SIDE_LEFT:
          offset += (other->current.exclusive_zone + other->current.margin.left) * other_scale;
          break;
        case META_SIDE_RIGHT:
          offset += (other->current.exclusive_zone + other->current.margin.right) * other_scale;
          break;
        default:
          break;
        }
    }

  return offset;
}

static gboolean
get_layer_surface_bounds (MetaWaylandLayerSurface      *layer_surface,
                          MetaWaylandLayerSurfaceState  *state,
                          MetaRectangle                 *output_rect,
                          MetaRectangle                 *usable_area)
{
  MetaWaylandSurface *surface;
  MetaLogicalMonitor *logical_monitor = NULL;
  MetaRectangle monitor_rect = { 0, 0, 0, 0 };

  surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));

  if (layer_surface->output && layer_surface->output->logical_monitor)
    {
      logical_monitor = layer_surface->output->logical_monitor;
      monitor_rect = logical_monitor->rect;
    }
  else
    {
      MetaBackend *backend = meta_get_backend ();
      MetaMonitorManager *monitor_manager = meta_backend_get_monitor_manager (backend);
      MetaLogicalMonitor *primary = meta_monitor_manager_get_primary_logical_monitor (monitor_manager);

      if (primary)
        {
          logical_monitor = primary;
          monitor_rect = primary->rect;
        }
      else
        {
          monitor_rect.width = 1920;
          monitor_rect.height = 1080;
        }
    }

  *output_rect = monitor_rect;

  if (state->exclusive_zone == -1)
    {
      /* Full output, ignore all panels */
      *usable_area = monitor_rect;
    }
  else if (logical_monitor)
    {
      MetaDisplay *display = meta_get_display ();
      MetaWorkspaceManager *workspace_manager;
      MetaWorkspace *workspace;

      *usable_area = monitor_rect;
      if (display)
        {
          workspace_manager = meta_display_get_workspace_manager (display);
          if (workspace_manager)
            {
              workspace = meta_workspace_manager_get_active_workspace (workspace_manager);
              if (workspace)
                {
                  if (state->exclusive_zone > 0)
                    {
                      MetaSide side;
                      int other_surfaces_offset;

                      /* For surfaces that claim exclusive space, use workarea
                       * excluding layer-shell struts to avoid circular dependency
                       * (surface's own strut affecting its position). */
                      meta_workspace_get_work_area_for_logical_monitor_excluding_layer_shell (
                          workspace, logical_monitor, usable_area);

                      /* Also account for other layer surfaces on the same edge
                       * that were created before this one. */
                      side = get_strut_side_for_state (state);
                      if (side != (MetaSide) -1 && surface && surface->compositor)
                        {
                          other_surfaces_offset =
                            get_other_layer_surfaces_exclusive_offset (layer_surface,
                                                                       surface->compositor,
                                                                       side);
                          switch (side)
                            {
                            case META_SIDE_TOP:
                              usable_area->y += other_surfaces_offset;
                              usable_area->height -= other_surfaces_offset;
                              break;
                            case META_SIDE_BOTTOM:
                              usable_area->height -= other_surfaces_offset;
                              break;
                            case META_SIDE_LEFT:
                              usable_area->x += other_surfaces_offset;
                              usable_area->width -= other_surfaces_offset;
                              break;
                            case META_SIDE_RIGHT:
                              usable_area->width -= other_surfaces_offset;
                              break;
                            default:
                              break;
                            }
                        }
                    }
                  else
                    {
                      /* For surfaces with exclusive_zone == 0, use full workarea
                       * (they respect all panels including other layer surfaces). */
                      meta_workspace_get_work_area_for_logical_monitor (workspace,
                                                                         logical_monitor,
                                                                         usable_area);
                    }
                  return TRUE;
                }
            }
        }
    }
  else
    {
      *usable_area = monitor_rect;
    }

  return TRUE;
}

static MetaStrut *
meta_wayland_layer_surface_create_strut (MetaWaylandLayerSurface *layer_surface)
{
  MetaWaylandLayerSurfaceState *state = &layer_surface->current;
  MetaRectangle output_rect = { 0, 0, 0, 0 };
  MetaRectangle usable_area = { 0, 0, 0, 0 };
  MetaStrut *strut;
  MetaSide side;
  int offset_top, offset_bottom, offset_left, offset_right;

  if (state->exclusive_zone <= 0 || !layer_surface->mapped)
    return NULL;

  side = get_strut_side_for_state (state);
  if (side == (MetaSide) -1)
    {
      meta_topic (META_DEBUG_LAYER_SHELL,
                  "Layer surface %s reserves %d but its anchors (%u) pick out no "
                  "single edge, so it gets no strut\n",
                  layer_surface_name (layer_surface),
                  state->exclusive_zone,
                  state->anchor);
      return NULL;
    }

  get_layer_surface_bounds (layer_surface, state, &output_rect, &usable_area);

  /* Calculate how much the workarea is offset from output on each edge
   * (this accounts for Cinnamon panels via builtin_struts). */
  offset_top = usable_area.y - output_rect.y;
  offset_bottom = (output_rect.y + output_rect.height) -
                  (usable_area.y + usable_area.height);
  offset_left = usable_area.x - output_rect.x;
  offset_right = (output_rect.x + output_rect.width) -
                 (usable_area.x + usable_area.width);

  strut = g_new0 (MetaStrut, 1);
  strut->side = side;

  int scale = get_layer_surface_scale (layer_surface);

  /* Create strut from OUTPUT edge, extending to cover both the existing
   * workarea offset (Cinnamon panels) AND this surface's exclusive zone.
   * This matches how builtin_struts are processed. */
  switch (side)
    {
    case META_SIDE_TOP:
      strut->rect.x = output_rect.x;
      strut->rect.y = output_rect.y;
      strut->rect.width = output_rect.width;
      strut->rect.height = offset_top + (state->exclusive_zone + state->margin.top) * scale;
      break;
    case META_SIDE_BOTTOM:
      strut->rect.x = output_rect.x;
      strut->rect.height = offset_bottom + (state->exclusive_zone + state->margin.bottom) * scale;
      strut->rect.y = output_rect.y + output_rect.height - strut->rect.height;
      strut->rect.width = output_rect.width;
      break;
    case META_SIDE_LEFT:
      strut->rect.x = output_rect.x;
      strut->rect.y = output_rect.y;
      strut->rect.width = offset_left + (state->exclusive_zone + state->margin.left) * scale;
      strut->rect.height = output_rect.height;
      break;
    case META_SIDE_RIGHT:
      strut->rect.y = output_rect.y;
      strut->rect.width = offset_right + (state->exclusive_zone + state->margin.right) * scale;
      strut->rect.x = output_rect.x + output_rect.width - strut->rect.width;
      strut->rect.height = output_rect.height;
      break;
    default:
      g_free (strut);
      return NULL;
    }

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface %s struts %s: %d,%d %dx%d (zone %d, scale %d)\n",
              layer_surface_name (layer_surface),
              side_to_string (side),
              strut->rect.x, strut->rect.y,
              strut->rect.width, strut->rect.height,
              state->exclusive_zone,
              scale);

  return strut;
}

static void
layer_surface_set_size (struct wl_client   *client,
                        struct wl_resource *resource,
                        uint32_t            width,
                        uint32_t            height)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  layer_surface->pending.desired_width = width;
  layer_surface->pending.desired_height = height;
}

static void
layer_surface_set_anchor (struct wl_client   *client,
                          struct wl_resource *resource,
                          uint32_t            anchor)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  if (anchor > (ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR,
                              "Invalid anchor value");
      return;
    }

  layer_surface->pending.anchor = anchor;
}

static void
layer_surface_set_exclusive_zone (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  int32_t             zone)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  layer_surface->pending.exclusive_zone = zone;
}

static void
layer_surface_set_margin (struct wl_client   *client,
                          struct wl_resource *resource,
                          int32_t             top,
                          int32_t             right,
                          int32_t             bottom,
                          int32_t             left)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  layer_surface->pending.margin.top = top;
  layer_surface->pending.margin.right = right;
  layer_surface->pending.margin.bottom = bottom;
  layer_surface->pending.margin.left = left;
}

static void
layer_surface_set_keyboard_interactivity (struct wl_client   *client,
                                          struct wl_resource *resource,
                                          uint32_t            keyboard_interactivity)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  if (keyboard_interactivity > ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
                              "Invalid keyboard interactivity value");
      return;
    }

  layer_surface->pending.keyboard_interactivity = keyboard_interactivity;
}

static void
layer_surface_get_popup (struct wl_client   *client,
                         struct wl_resource *resource,
                         struct wl_resource *popup_resource)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));
  MetaWaylandXdgPopup *xdg_popup;

  if (!popup_resource)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                              "popup resource is NULL");
      return;
    }

  xdg_popup = wl_resource_get_user_data (popup_resource);
  if (!xdg_popup || !META_IS_WAYLAND_XDG_POPUP (xdg_popup))
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
                              "popup is not a valid xdg_popup");
      return;
    }

  meta_wayland_xdg_popup_set_parent_surface (xdg_popup, surface);
}

static void
layer_surface_ack_configure (struct wl_client   *client,
                             struct wl_resource *resource,
                             uint32_t            serial)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  layer_surface->configure_serial = serial;
  layer_surface->configured = TRUE;
}

static void
layer_surface_destroy (struct wl_client   *client,
                       struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static void
layer_surface_set_layer (struct wl_client   *client,
                         struct wl_resource *resource,
                         uint32_t            layer)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                              "Invalid layer value");
      return;
    }

  layer_surface->pending.layer = layer;
}

static void
layer_surface_set_exclusive_edge (struct wl_client   *client,
                                  struct wl_resource *resource,
                                  uint32_t            edge)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  if (edge != 0 &&
      edge != ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP &&
      edge != ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM &&
      edge != ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT &&
      edge != ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
                              "Invalid exclusive edge");
      return;
    }

  layer_surface->pending.exclusive_edge = edge;
}

static const struct zwlr_layer_surface_v1_interface layer_surface_interface = {
  layer_surface_set_size,
  layer_surface_set_anchor,
  layer_surface_set_exclusive_zone,
  layer_surface_set_margin,
  layer_surface_set_keyboard_interactivity,
  layer_surface_get_popup,
  layer_surface_ack_configure,
  layer_surface_destroy,
  layer_surface_set_layer,
  layer_surface_set_exclusive_edge,
};

static void
layer_surface_resource_destroyed (struct wl_resource *resource)
{
  MetaWaylandLayerSurface *layer_surface = wl_resource_get_user_data (resource);

  if (layer_surface)
    {
      layer_surface->resource = NULL;
    }
}

/* Calculate surface position based on anchor, margin, and output/workarea geometry */
static void
calculate_surface_position (MetaWaylandLayerSurface *layer_surface,
                            int                     *out_x,
                            int                     *out_y)
{
  MetaRectangle output_rect = { 0, 0, 0, 0 };
  MetaRectangle usable_area = { 0, 0, 0, 0 };
  MetaRectangle *bounds;
  MetaWaylandSurface *surface;
  int width, height;
  int x = 0, y = 0;
  uint32_t anchor;

  surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));
  if (!surface)
    {
      *out_x = 0;
      *out_y = 0;
      return;
    }

  get_layer_surface_bounds (layer_surface, &layer_surface->current,
                            &output_rect, &usable_area);

  /* Use appropriate bounds based on exclusive_zone:
   * -1: use full output (extend under panels)
   * 0 or >0: use workarea (respect builtin panels like Cinnamon's) */
  if (layer_surface->current.exclusive_zone == -1)
    bounds = &output_rect;
  else
    bounds = &usable_area;

  /* Prefer the attached buffer's dimensions, but fall back to the client's
   * configured desired size when no buffer has been committed yet. The
   * fallback matters when a popup is parented to a layer surface whose first
   * buffer hasn't been drawn — without it we'd treat the surface as 0x0
   * and place the popup at the bounds origin. */
  if (surface->buffer_ref->buffer)
    {
      width = meta_wayland_surface_get_width (surface);
      height = meta_wayland_surface_get_height (surface);
    }
  else
    {
      width = layer_surface->current.desired_width;
      height = layer_surface->current.desired_height;
    }
  anchor = layer_surface->current.anchor;

  /* Client geometry and margins are in logical units; bounds are in stage
   * units (physical pixels when stage views are not scaled) */
  int scale = get_layer_surface_scale (layer_surface);
  width *= scale;
  height *= scale;

  /* Calculate X position */
  if ((anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
      (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
    {
      if (layer_surface->current.desired_width == 0)
        {
          /* Stretched to fill the bounds */
          x = bounds->x + layer_surface->current.margin.left * scale;
        }
      else
        {
          /* Explicitly sized between both anchors: centered, margins
           * ignored (matching wlroots) */
          x = bounds->x + (bounds->width - width) / 2;
        }
    }
  else if (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT)
    {
      x = bounds->x + layer_surface->current.margin.left * scale;
    }
  else if (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)
    {
      x = bounds->x + bounds->width - width - layer_surface->current.margin.right * scale;
    }
  else
    {
      /* Horizontally centered */
      x = bounds->x + (bounds->width - width) / 2;
    }

  /* Calculate Y position */
  if ((anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
      (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
    {
      if (layer_surface->current.desired_height == 0)
        {
          /* Stretched to fill the bounds */
          y = bounds->y + layer_surface->current.margin.top * scale;
        }
      else
        {
          /* Explicitly sized between both anchors: centered, margins
           * ignored (matching wlroots) */
          y = bounds->y + (bounds->height - height) / 2;
        }
    }
  else if (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP)
    {
      y = bounds->y + layer_surface->current.margin.top * scale;
    }
  else if (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)
    {
      y = bounds->y + bounds->height - height - layer_surface->current.margin.bottom * scale;
    }
  else
    {
      /* Vertically centered */
      y = bounds->y + (bounds->height - height) / 2;
    }

  *out_x = x;
  *out_y = y;
}

gboolean
meta_wayland_layer_surface_get_geometry (MetaWaylandLayerSurface *layer_surface,
                                         int                     *out_x,
                                         int                     *out_y,
                                         int                     *out_width,
                                         int                     *out_height)
{
  MetaWaylandSurface *surface;

  g_return_val_if_fail (META_IS_WAYLAND_LAYER_SURFACE (layer_surface), FALSE);

  surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));
  if (!surface)
    return FALSE;

  /* Consumers use this as a popup placement parent_rect, which is in stage
   * units: scale_placement_rule converts the client's logical positioner
   * fields but leaves parent_rect untouched. */
  int scale = get_layer_surface_scale (layer_surface);

  if (surface->buffer_ref->buffer)
    {
      *out_width = meta_wayland_surface_get_width (surface) * scale;
      *out_height = meta_wayland_surface_get_height (surface) * scale;
    }
  else
    {
      *out_width = layer_surface->current.desired_width * scale;
      *out_height = layer_surface->current.desired_height * scale;
    }

  calculate_surface_position (layer_surface, out_x, out_y);

  return TRUE;
}

/* Position comes from the anchors, margins and exclusive zone, so it is
 * decided compositor-side rather than by a client-acked configure. FORCE_MOVE
 * applies it directly instead of configuring the client and waiting for an
 * ack. Windowed layers are moved as windows - the window actor owns the surface
 * actor's placement. */
static void
reposition_layer_window (MetaWaylandLayerSurface *layer_surface,
                         MetaWindow              *window)
{
  MetaRectangle rect;
  int x, y;

  calculate_surface_position (layer_surface, &x, &y);

  /* This runs on every buffer commit, and the position rarely changes - a
   * clock applet would otherwise pay for a full constraint solve plus a
   * whole-stack walk at frame rate. The size is never ours to change here: it
   * is passed through from window->rect below.
   *
   * FORCE_MOVE does not skip the constraint chain - only
   * META_MOVE_RESIZE_WAYLAND_FINISH_MOVE_RESIZE does (see
   * meta_window_move_resize_internal ()) - and the final position comes from
   * the constrained rect. The position asked for here survives because every
   * constraint that would move it bails on META_WINDOW_DESKTOP and
   * META_WINDOW_DOCK, which is what apply_window_type_for_layer () assigns. */
  if (x == window->rect.x && y == window->rect.y)
    return;

  rect = (MetaRectangle) {
    .x = x,
    .y = y,
    .width = window->rect.width,
    .height = window->rect.height,
  };
  meta_window_move_resize_internal (window,
                                    META_MOVE_RESIZE_FORCE_MOVE |
                                    META_MOVE_RESIZE_MOVE_ACTION,
                                    META_GRAVITY_NORTH_WEST,
                                    rect);
}

static gboolean
layer_surface_geometry_state_changed (const MetaWaylandLayerSurfaceState *a,
                                      const MetaWaylandLayerSurfaceState *b)
{
  return a->desired_width != b->desired_width ||
         a->desired_height != b->desired_height ||
         a->anchor != b->anchor ||
         a->exclusive_zone != b->exclusive_zone ||
         a->margin.top != b->margin.top ||
         a->margin.right != b->margin.right ||
         a->margin.bottom != b->margin.bottom ||
         a->margin.left != b->margin.left;
}

/* NULL for the wallpaper, which is not managed as a window */
static MetaWindow *
layer_surface_get_window (MetaWaylandLayerSurface *layer_surface)
{
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));

  return surface ? meta_wayland_surface_get_window (surface) : NULL;
}

static void
detach_surface_actor (MetaSurfaceActor *surface_actor)
{
  ClutterActor *actor;
  ClutterActor *parent;

  if (!surface_actor)
    return;

  actor = CLUTTER_ACTOR (surface_actor);
  parent = clutter_actor_get_parent (actor);
  if (parent)
    clutter_actor_remove_child (parent, actor);
}

/* Close the surface per the protocol: unmap it, tell the client it will no
 * longer be shown, and ignore all further changes (see apply_state). */
static void
meta_wayland_layer_surface_close (MetaWaylandLayerSurface *layer_surface)
{
  MetaWaylandActorSurface *actor_surface = META_WAYLAND_ACTOR_SURFACE (layer_surface);
  MetaWaylandSurface *surface;
  MetaSurfaceActor *surface_actor;
  gboolean had_struts;

  if (layer_surface->closed)
    return;

  layer_surface->closed = TRUE;

  had_struts = layer_surface->mapped && layer_surface->current.exclusive_zone > 0;

  surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));

  if (layer_surface->mapped)
    {
      /* Tear down whichever representation the surface actually has rather
       * than the one its committed layer implies, as in apply_state's unmap
       * path. */
      if (surface && meta_wayland_surface_get_window (surface))
        {
          meta_wayland_shell_surface_destroy_window (
            META_WAYLAND_SHELL_SURFACE (layer_surface));
        }
      else
        {
          surface_actor = meta_wayland_actor_surface_get_actor (actor_surface);
          if (surface_actor)
            clutter_actor_set_reactive (CLUTTER_ACTOR (surface_actor), FALSE);
          detach_surface_actor (surface_actor);
        }

      layer_surface->mapped = FALSE;

      emit_layer_surface_signal (layer_surface, surface,
                                 LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED);
    }

  if (layer_surface->resource)
    zwlr_layer_surface_v1_send_closed (layer_surface->resource);

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface closed: namespace=%s\n",
              layer_surface_name (layer_surface));

  if (had_struts && surface && surface->compositor)
    meta_wayland_layer_shell_update_struts (surface->compositor);

  if (surface && surface->compositor)
    meta_wayland_layer_shell_sync_keyboard_focus (surface->compositor);
}

static void
on_layer_surface_output_destroyed (MetaWaylandOutput       *output,
                                   MetaWaylandLayerSurface *layer_surface)
{
  meta_wayland_layer_surface_close (layer_surface);
}

/* The mapped surface that should hold exclusive keyboard focus, if any:
 * per spec, the top-most surface on the top/overlay layers with keyboard
 * interactivity set to exclusive. The surface list is newest-first, and
 * within a layer newer surfaces stack higher, so the first hit of the
 * highest layer wins. */
MetaWaylandSurface *
meta_wayland_layer_shell_get_exclusive_focus_surface (MetaWaylandCompositor *compositor)
{
  MetaWaylandLayerShell *layer_shell =
    meta_wayland_layer_shell_from_compositor (compositor);
  MetaWaylandLayerSurface *best = NULL;
  GList *l;

  if (!layer_shell)
    return NULL;

  for (l = layer_shell->layer_surfaces; l; l = l->next)
    {
      MetaWaylandLayerSurface *layer_surface = l->data;

      if (!layer_surface->mapped || layer_surface->closed)
        continue;

      if (layer_surface->current.keyboard_interactivity !=
          ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE)
        continue;

      if (layer_surface->current.layer < META_LAYER_SHELL_LAYER_TOP)
        continue;

      if (!best || layer_surface->current.layer > best->current.layer)
        best = layer_surface;
    }

  if (!best)
    return NULL;

  return meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (best));
}

/* Reconcile keyboard focus with layer-shell state: grant focus to the
 * exclusive surface if one exists; otherwise, if focus is stuck on (or was
 * lost with) a layer surface that no longer wants it, return focus to the
 * normal focus chain. Called whenever a layer surface maps, unmaps, closes,
 * is destroyed, or changes keyboard interactivity or layer. */
static void
meta_wayland_layer_shell_sync_keyboard_focus (MetaWaylandCompositor *compositor)
{
  MetaWaylandSeat *seat = compositor->seat;
  MetaWaylandSurface *exclusive;
  MetaWaylandSurface *current;
  MetaDisplay *display = meta_get_display ();
  MetaWorkspaceManager *workspace_manager;
  MetaWorkspace *workspace;

  if (!seat || !meta_wayland_seat_has_keyboard (seat))
    return;

  exclusive = meta_wayland_layer_shell_get_exclusive_focus_surface (compositor);
  current = seat->keyboard->focus_surface;

  if (exclusive)
    {
      if (current != exclusive)
        {
          MetaWindow *window = meta_wayland_surface_get_window (exclusive);

          /* Focus it as a window where there is one, for the same reason as in
           * default_grab_button () (meta-wayland-pointer.c): granting the seat
           * focus on its own leaves focus_window NULL, so muffin reports that
           * nothing is focused for as long as this surface holds the keyboard -
           * losing has_focus, appears-focused and the MRU entry with it. The
           * else branch is for a mapped surface whose window has gone away: an
           * exclusive surface is never BACKGROUND, which
           * get_exclusive_focus_surface () skips along with BOTTOM. */
          if (window && display)
            {
              meta_topic (META_DEBUG_LAYER_SHELL,
                          "Keyboard focus -> exclusive surface %s, via its window\n",
                          layer_surface_name (META_WAYLAND_LAYER_SURFACE (exclusive->role)));

              meta_window_focus (window,
                                 meta_display_get_current_time_roundtrip (display));
            }
          else
            {
              meta_topic (META_DEBUG_LAYER_SHELL,
                          "Keyboard focus -> exclusive surface %s, via the seat "
                          "alone (no window)\n",
                          layer_surface_name (META_WAYLAND_LAYER_SURFACE (exclusive->role)));

              if (display && display->focus_window)
                meta_display_update_focus_window (display, NULL);

              meta_wayland_seat_set_input_focus (seat, exclusive);
            }
        }
      return;
    }

  if (current)
    {
      MetaWaylandLayerSurface *layer_surface;

      if (!META_IS_WAYLAND_LAYER_SURFACE (current->role))
        return;

      layer_surface = META_WAYLAND_LAYER_SURFACE (current->role);
      if (layer_surface->mapped && !layer_surface->closed &&
          meta_wayland_layer_surface_wants_keyboard_focus (layer_surface))
        {
          meta_topic (META_DEBUG_LAYER_SHELL,
                      "Keyboard focus stays on %s, it still wants it\n",
                      layer_surface_name (layer_surface));
          return;
        }
    }

  if (!display)
    return;

  if (display->focus_window)
    {
      meta_topic (META_DEBUG_LAYER_SHELL,
                  "Keyboard focus -> window \"%s\", no layer surface wants it\n",
                  display->focus_window->desc);

      meta_wayland_compositor_set_input_focus (compositor, display->focus_window);
      return;
    }

  workspace_manager = meta_display_get_workspace_manager (display);
  workspace = workspace_manager ?
    meta_workspace_manager_get_active_workspace (workspace_manager) : NULL;

  if (workspace)
    {
      meta_topic (META_DEBUG_LAYER_SHELL,
                  "Keyboard focus -> workspace default, nothing else wants it\n");

      meta_workspace_focus_default_window (workspace, NULL,
                                           meta_display_get_current_time_roundtrip (display));
    }
}

/* Hand the surface actor over to a MetaWindowActor, which from then on owns its
 * placement. The wallpaper path positions and scales the actor itself, in
 * absolute stage coordinates, so clear both here. */
static void
ensure_layer_window (MetaWaylandLayerSurface *layer_surface,
                     MetaWaylandSurface      *surface)
{
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer_surface));
  MetaWindow *window;

  if (meta_wayland_surface_get_window (surface))
    return;

  detach_surface_actor (surface_actor);

  if (surface_actor)
    {
      clutter_actor_set_position (CLUTTER_ACTOR (surface_actor), 0, 0);
      clutter_actor_set_scale (CLUTTER_ACTOR (surface_actor), 1.0, 1.0);
    }

  window = meta_window_wayland_new (meta_get_display (), surface);
  meta_wayland_shell_surface_set_window (META_WAYLAND_SHELL_SURFACE (layer_surface),
                                         window);

  /* The namespace is the only identity a layer surface carries, so it stands
   * in for the app_id an xdg_toplevel would have set. */
  if (layer_surface->namespace && *layer_surface->namespace != '\0' &&
      g_utf8_validate (layer_surface->namespace, -1, NULL))
    meta_window_set_wm_class (window,
                              layer_surface->namespace,
                              layer_surface->namespace);
}

/* An on-demand surface above the toplevels takes the keyboard when it maps, as
 * a newly shown window would. */
static void
focus_on_demand_surface_on_map (MetaWaylandLayerSurface *layer_surface,
                                MetaWaylandSurface      *surface)
{
  MetaWindow *window = meta_wayland_surface_get_window (surface);

  if (layer_surface->current.keyboard_interactivity !=
      ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND)
    return;

  if (layer_surface->current.layer < META_LAYER_SHELL_LAYER_TOP)
    return;

  if (!window ||
      meta_wayland_layer_shell_get_exclusive_focus_surface (surface->compositor))
    return;

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Keyboard focus -> on-demand surface %s, on map\n",
              layer_surface_name (layer_surface));

  meta_window_focus (window,
                     meta_display_get_current_time_roundtrip (window->display));
}

static void
handle_layer_change (MetaWaylandLayerSurface *layer_surface,
                     MetaWaylandSurface      *surface,
                     MetaLayerShellLayer      old_layer)
{
  MetaWaylandShellSurface *shell_surface =
    META_WAYLAND_SHELL_SURFACE (layer_surface);
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer_surface));
  gboolean wanted_window = layer_wants_window (old_layer);
  gboolean wants_window = layer_wants_window (layer_surface->current.layer);
  MetaWindow *window;

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface changing layer %d -> %d (window: %d -> %d)\n",
              old_layer,
              layer_surface->current.layer,
              wanted_window,
              wants_window);

  if (wanted_window && !wants_window)
    {
      /* Becoming the wallpaper: drop the window and take the actor back.
       * Detach before reparenting: unmanaging only queues the window actor's
       * destruction, so while a destroy effect runs the actor is still its
       * child and insert_child_at_index () would refuse it. */
      meta_wayland_shell_surface_destroy_window (shell_surface);
      detach_surface_actor (surface_actor);

      if (surface_actor)
        {
          ClutterActor *actor = CLUTTER_ACTOR (surface_actor);
          ClutterActor *layer_container =
            meta_get_background_window_group_for_display (meta_get_display ());

          clutter_actor_set_reactive (actor, TRUE);
          if (layer_container)
            clutter_actor_insert_child_at_index (layer_container, actor, 0);
        }

      /* The actor only joins the wallpaper tier now, so announce it now. The
       * map path never did: it ran while this was still a windowed layer. */
      emit_layer_surface_signal (layer_surface, surface,
                                 LAYER_SHELL_SIGNAL_LAYER_SURFACE_MAPPED);
      return;
    }

  if (!wanted_window && wants_window)
    {
      /* Leaving the wallpaper tier for a window, so announce that it is no
       * longer the wallpaper - otherwise it stays in the compositor's
       * background-actor list as a panel until it finally unmaps.
       *
       * apply_state already ran ensure_layer_window () for this commit, before
       * chaining up, so the window exists and the actor has been reparented by
       * the time we get here - the call below is the no-op that keeps this
       * branch correct if that ever stops being true. */
      emit_layer_surface_signal (layer_surface, surface,
                                 LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED);
      ensure_layer_window (layer_surface, surface);
      return;
    }

  if (!wants_window)
    return;

  /* Windowed both before and after: the type and/or stage group may change. */
  window = meta_wayland_surface_get_window (surface);
  if (!window)
    return;

  apply_window_type_for_layer (layer_surface, window);
  meta_compositor_sync_window_group (window->display->compositor, window);

  /* TOP and OVERLAY are both docks, so meta_window_set_type () above returns
   * without recalculating anything, and sync_window_group () only restacks
   * actors within their groups. Relayer by hand, or a surface leaving OVERLAY
   * keeps META_LAYER_DOCK and goes on painting over a fullscreen window that
   * meta_window_wayland_calculate_layer () would have demoted it below. */
  meta_window_update_layer (window);
}

static void
meta_wayland_layer_surface_apply_state (MetaWaylandSurfaceRole  *surface_role,
                                        MetaWaylandSurfaceState *pending)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (surface_role);
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (surface_role);
  MetaWaylandActorSurface *actor_surface = META_WAYLAND_ACTOR_SURFACE (surface_role);
  MetaWaylandShellSurface *shell_surface = META_WAYLAND_SHELL_SURFACE (surface_role);
  MetaSurfaceActor *surface_actor;
  gboolean wants_window;
  gboolean had_buffer;
  gboolean has_buffer;
  gboolean struts_changed = FALSE;
  MetaWaylandLayerSurfaceState old_state;
  int x, y;

  /* Per spec, changes to a closed surface are ignored; still release frame
   * callbacks so the client doesn't block waiting on them. */
  if (layer_surface->closed)
    {
      meta_wayland_actor_surface_queue_frame_callbacks (actor_surface, pending);
      return;
    }

  /* A dimension of 0 means "compositor assigns", which is only meaningful
   * when the surface is anchored to both of that axis' edges; the spec makes
   * anything else a protocol error at commit time. */
  if (layer_surface->resource)
    {
      uint32_t anchor = layer_surface->pending.anchor;

      if (layer_surface->pending.desired_width == 0 &&
          !((anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
            (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT)))
        {
          wl_resource_post_error (layer_surface->resource,
                                  ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                                  "width 0 requested without anchoring both "
                                  "left and right edges");
          return;
        }

      if (layer_surface->pending.desired_height == 0 &&
          !((anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
            (anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM)))
        {
          wl_resource_post_error (layer_surface->resource,
                                  ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                                  "height 0 requested without anchoring both "
                                  "top and bottom edges");
          return;
        }

      if (layer_surface->pending.exclusive_edge != 0 &&
          !(anchor & layer_surface->pending.exclusive_edge))
        {
          wl_resource_post_error (layer_surface->resource,
                                  ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
                                  "Exclusive edge is not an anchored edge");
          return;
        }
    }

  had_buffer = layer_surface->mapped;
  has_buffer = surface->buffer_ref->buffer != NULL;

  /* Save old state for strut change detection */
  old_state = layer_surface->current;

  /* Copy pending state to current */
  layer_surface->current = layer_surface->pending;

#ifdef WITH_VERBOSE_MODE
  log_state_change (layer_surface, &old_state, &layer_surface->current);
#endif

  wants_window = layer_wants_window (layer_surface->current.layer);

  /* Fetched up front: the tail of this function bails without it, and creating
   * a window we would then abandon leaves it mapped == FALSE, which is the one
   * state neither close () nor the unmap path can reap. */
  surface_actor = meta_wayland_actor_surface_get_actor (actor_surface);

  /* Create the window before chaining up, so that the shell-surface state
   * application below sees it on this very first commit and can size
   * buffer_rect and queue calc-showing. apply_window_type_for_layer() runs
   * from our managed() vfunc, which meta_window_wayland_new() reaches during
   * construction - it reads current.layer, which we just committed above. */
  if (has_buffer && wants_window && surface_actor)
    ensure_layer_window (layer_surface, surface);

  /* Chain up: frame callbacks, actor state sync, and - once a window exists -
   * buffer_rect sizing and calc-showing. */
  META_WAYLAND_SURFACE_ROLE_CLASS (meta_wayland_layer_surface_parent_class)
    ->apply_state (surface_role, pending);

  /* The initial commit (no buffer, not yet configured) must always be answered
   * with a configure reflecting the state the client just committed. Further
   * buffer-less commits that change size-affecting state also warrant one. */
  if (!has_buffer)
    {
      if (!layer_surface->configured)
        meta_wayland_layer_surface_send_configure (layer_surface);
      else if (layer_surface_geometry_state_changed (&layer_surface->current, &old_state))
        meta_wayland_layer_surface_send_configure_full (layer_surface, TRUE);
    }

  if (!surface_actor)
    return;

  if (has_buffer)
    {
      if (!had_buffer)
        {
          /* Surface is being mapped. Only the window-less BACKGROUND layer
           * parents its actor by hand and has to make it reactive itself. A
           * windowed layer had its actor parented into the MetaWindowActor by
           * rebuild_surface_tree () during meta_window_wayland_new (), and made
           * reactive by meta_wayland_shell_surface_set_window (). */
          if (!wants_window)
            {
              ClutterActor *actor = CLUTTER_ACTOR (surface_actor);
              ClutterActor *layer_container =
                meta_get_background_window_group_for_display (meta_get_display ());

              if (!layer_container)
                return;

              clutter_actor_set_reactive (actor, TRUE);
              clutter_actor_insert_child_at_index (layer_container, actor, 0);
            }

          layer_surface->mapped = TRUE;

          /* Mapping may affect struts */
          if (layer_surface->current.exclusive_zone > 0)
            struts_changed = TRUE;

          meta_topic (META_DEBUG_LAYER_SHELL,
                      "Layer surface mapped: namespace=%s layer=%d\n",
                      layer_surface_name (layer_surface),
                      layer_surface->current.layer);

          emit_layer_surface_signal (layer_surface, surface,
                                     LAYER_SHELL_SIGNAL_LAYER_SURFACE_MAPPED);
        }
      else
        {
          /* Check if strut-affecting properties changed while mapped */
          if (layer_surface->current.exclusive_zone != old_state.exclusive_zone ||
              layer_surface->current.exclusive_edge != old_state.exclusive_edge ||
              layer_surface->current.anchor != old_state.anchor ||
              layer_surface->current.margin.top != old_state.margin.top ||
              layer_surface->current.margin.bottom != old_state.margin.bottom ||
              layer_surface->current.margin.left != old_state.margin.left ||
              layer_surface->current.margin.right != old_state.margin.right)
            {
              if (layer_surface->current.exclusive_zone > 0 ||
                  old_state.exclusive_zone > 0)
                struts_changed = TRUE;
            }

          /* Committed changes to size-affecting state need a new configure
           * (clients like gtk-layer-shell wait for one after set_size), but
           * only if the resulting size actually differs — margin-only moves
           * of an unstretched surface must not trigger a configure storm. */
          if (layer_surface_geometry_state_changed (&layer_surface->current, &old_state))
            meta_wayland_layer_surface_send_configure_full (layer_surface, TRUE);

          if (layer_surface->current.layer != old_state.layer)
            {
              handle_layer_change (layer_surface, surface, old_state.layer);

              meta_topic (META_DEBUG_LAYER_SHELL,
                          "Layer surface moved to layer %d: namespace=%s\n",
                          layer_surface->current.layer,
                          layer_surface_name (layer_surface));
            }
        }

      if (wants_window)
        {
          MetaWindow *window = meta_wayland_surface_get_window (surface);

          if (window)
            {
              MetaRectangle geom;

              /* Size follows the committed buffer, the same way xdg_toplevel
               * does it. finish_move_resize takes logical pixels and applies
               * the geometry scale itself. */
              geom = (MetaRectangle) {
                .width = meta_wayland_surface_get_width (surface),
                .height = meta_wayland_surface_get_height (surface),
              };
              meta_window_wayland_finish_move_resize (window, geom, pending);

              reposition_layer_window (layer_surface, window);
            }
        }
      else
        {
          /* No sync_actor_state () call here - the chain-up above already
           * reached MetaWaylandActorSurface's apply_state, which does it (and
           * recurses into every subsurface). */

          /* Update scale and position. The buffer-scale correction makes the
           * texture logical-sized; on an unscaled-stage-views (physical pixel)
           * stage the actor must be scaled up like window actors are. */
          int geometry_scale = get_layer_surface_scale (layer_surface);

          clutter_actor_set_scale (CLUTTER_ACTOR (surface_actor),
                                   geometry_scale, geometry_scale);

          calculate_surface_position (layer_surface, &x, &y);
          clutter_actor_set_position (CLUTTER_ACTOR (surface_actor), x, y);
        }
    }
  else if (had_buffer && !has_buffer)
    {
      /* Surface is being unmapped. Tear down whichever representation it
       * actually has, rather than the one the committed layer implies - the
       * same commit may have changed layer, and then wants_window describes
       * what this surface is becoming, not what has to be torn down. For
       * windowed layers unmanaging the window tears the actor down. Only the
       * wallpaper path unparents by hand. */
      if (meta_wayland_surface_get_window (surface))
        {
          meta_wayland_shell_surface_destroy_window (shell_surface);
        }
      else
        {
          detach_surface_actor (surface_actor);
        }

      layer_surface->mapped = FALSE;

      /* Per spec, an unmapped surface returns to the unconfigured state and
       * must repeat the initial commit sequence before mapping again. */
      layer_surface->configured = FALSE;
      layer_surface->has_sent_configure = FALSE;

      /* Unmapping may affect struts */
      if (old_state.exclusive_zone > 0)
        struts_changed = TRUE;

      meta_topic (META_DEBUG_LAYER_SHELL,
                  "Layer surface unmapped: namespace=%s\n",
                  layer_surface_name (layer_surface));

      emit_layer_surface_signal (layer_surface, surface,
                                 LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED);
    }

  /* Update workspace struts if needed */
  if (struts_changed)
    meta_wayland_layer_shell_update_struts (surface->compositor);

  if (has_buffer && !had_buffer)
    focus_on_demand_surface_on_map (layer_surface, surface);

  if (had_buffer != has_buffer ||
      layer_surface->current.keyboard_interactivity != old_state.keyboard_interactivity ||
      layer_surface->current.layer != old_state.layer)
    meta_wayland_layer_shell_sync_keyboard_focus (surface->compositor);
}

static void
meta_wayland_layer_surface_send_configure_full (MetaWaylandLayerSurface *layer_surface,
                                                gboolean                 only_if_changed)
{
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));
  MetaWaylandLayerSurfaceState *state = &layer_surface->pending;
  MetaRectangle output_rect = { 0, 0, 0, 0 };
  MetaRectangle usable_area = { 0, 0, 0, 0 };
  MetaRectangle *bounds;
  uint32_t width, height;
  uint32_t serial;

  if (!layer_surface->resource)
    return;

  get_layer_surface_bounds (layer_surface, state, &output_rect, &usable_area);

  /* Use appropriate bounds based on exclusive_zone:
   * -1: use full output (extend under panels)
   * 0 or >0: use workarea (respect builtin panels like Cinnamon's) */
  if (state->exclusive_zone == -1)
    bounds = &output_rect;
  else
    bounds = &usable_area;

  /* Calculate configure size based on anchors and desired size. Configure
   * sizes are in the client's logical units; bounds are in stage units. */
  int scale = get_layer_surface_scale (layer_surface);

  if (state->desired_width != 0)
    width = state->desired_width;
  else if ((state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT) &&
           (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT))
    width = bounds->width / scale -
            state->margin.left -
            state->margin.right;
  else
    width = 0;

  if (state->desired_height != 0)
    height = state->desired_height;
  else if ((state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) &&
           (state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM))
    height = bounds->height / scale -
             state->margin.top -
             state->margin.bottom;
  else
    height = 0;

  if (only_if_changed &&
      layer_surface->has_sent_configure &&
      width == layer_surface->last_sent_width &&
      height == layer_surface->last_sent_height)
    return;

  serial = wl_display_next_serial (surface->compositor->wayland_display);
  zwlr_layer_surface_v1_send_configure (layer_surface->resource, serial, width, height);

  layer_surface->last_sent_width = width;
  layer_surface->last_sent_height = height;
  layer_surface->has_sent_configure = TRUE;

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface configured: serial=%u size=%ux%u\n",
              serial,
              width,
              height);
}

static void
meta_wayland_layer_surface_send_configure (MetaWaylandLayerSurface *layer_surface)
{
  meta_wayland_layer_surface_send_configure_full (layer_surface, FALSE);
}

static void
meta_wayland_layer_surface_dispose (GObject *object)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (object);
  MetaWaylandActorSurface *actor_surface = META_WAYLAND_ACTOR_SURFACE (object);
  MetaWaylandSurface *surface;
  gboolean had_struts;
  gboolean had_window;

  had_struts = layer_surface->mapped && layer_surface->current.exclusive_zone > 0;

  if (layer_surface->mapped)
    {
      surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));

      layer_surface->mapped = FALSE;
      emit_layer_surface_signal (layer_surface, surface,
                                 LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED);
    }

  surface = meta_wayland_surface_role_get_surface (META_WAYLAND_SURFACE_ROLE (layer_surface));
  had_window = surface && meta_wayland_surface_get_window (surface) != NULL;

  /* A windowed layer's surface actor is parented to the MetaWindowActor, which
   * owns it, so tear the window down here rather than leaving it to
   * MetaWaylandShellSurface's finalize - otherwise the window actor is disposed
   * later holding a surface actor we already pulled out from under it. It also
   * gets the window out of the display list before the keyboard-focus sync
   * below. A no-op for the wallpaper, which parents by hand and so detaches by
   * hand. */
  meta_wayland_shell_surface_destroy_window (META_WAYLAND_SHELL_SURFACE (layer_surface));
  detach_surface_actor (meta_wayland_actor_surface_get_actor (actor_surface));

  /* Only a window reaches clear_window (), which is what emits "unmapped". The
   * wallpaper has none, so without this a popup parented to it keeps both a
   * pointer to this surface and a live handler on it, and dereferences them
   * once the surface is freed. Emitted from dispose () alone: close () and the
   * unmap path leave the surface alive, so a stale pointer there is only an
   * undismissed popup, not a crash. */
  if (!had_window && surface)
    meta_wayland_surface_notify_unmapped (surface);

  /* Remove from tracking list and update struts */
  if (surface && surface->compositor)
    {
      MetaWaylandLayerShell *layer_shell =
        meta_wayland_layer_shell_from_compositor (surface->compositor);

      if (layer_shell)
        {
          layer_shell->layer_surfaces = g_list_remove (layer_shell->layer_surfaces,
                                                       layer_surface);
          if (had_struts)
            meta_wayland_layer_shell_update_struts (surface->compositor);

          meta_wayland_layer_shell_sync_keyboard_focus (surface->compositor);
        }
    }

  /* Cleared, not just disconnected: dispose may run more than once, and a
   * second pass would otherwise remove a weak ref that is already gone.
   * Dropping that weak ref also stops output being nulled for us when it
   * finalizes, so a pointer left behind here could be dereferenced later. */
  if (layer_surface->output)
    {
      g_clear_signal_handler (&layer_surface->output_destroyed_handler_id,
                              layer_surface->output);
      g_clear_weak_pointer (&layer_surface->output);
    }
  layer_surface->output_destroyed_handler_id = 0;

  /* The wl_resource and this role object have independent lifetimes. If the
   * object is finalized first (e.g. an abrupt client disconnect tears down the
   * wl_surface, and thus this role, before the layer-surface resource), detach
   * the resource so layer_surface_resource_destroyed() does not dereference and
   * free()-twice this now-dead object. */
  if (layer_surface->resource)
    {
      wl_resource_set_user_data (layer_surface->resource, NULL);
      layer_surface->resource = NULL;
    }

  g_clear_pointer (&layer_surface->namespace, g_free);

  G_OBJECT_CLASS (meta_wayland_layer_surface_parent_class)->dispose (object);
}

static void
meta_wayland_layer_surface_set_property (GObject      *object,
                                         guint         prop_id,
                                         const GValue *value,
                                         GParamSpec   *pspec)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (object);

  switch (prop_id)
    {
    case PROP_OUTPUT:
      layer_surface->output = g_value_get_pointer (value);
      if (layer_surface->output)
        {
          g_object_add_weak_pointer (G_OBJECT (layer_surface->output),
                                     (gpointer *) &layer_surface->output);
          layer_surface->output_destroyed_handler_id =
            g_signal_connect (layer_surface->output, "output-destroyed",
                              G_CALLBACK (on_layer_surface_output_destroyed),
                              layer_surface);
        }
      break;
    case PROP_NAMESPACE:
      layer_surface->namespace = g_value_dup_string (value);
      break;
    case PROP_INITIAL_LAYER:
      layer_surface->initial_layer = g_value_get_uint (value);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
meta_wayland_layer_surface_get_property (GObject    *object,
                                         guint       prop_id,
                                         GValue     *value,
                                         GParamSpec *pspec)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (object);

  switch (prop_id)
    {
    case PROP_OUTPUT:
      g_value_set_pointer (value, layer_surface->output);
      break;
    case PROP_NAMESPACE:
      g_value_set_string (value, layer_surface->namespace);
      break;
    case PROP_INITIAL_LAYER:
      g_value_set_uint (value, layer_surface->initial_layer);
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
    }
}

static void
meta_wayland_layer_surface_constructed (GObject *object)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (object);

  G_OBJECT_CLASS (meta_wayland_layer_surface_parent_class)->constructed (object);

  /* Apply the initial layer and give a sane default to current_layer from
   * construction property. */
  layer_surface->pending.layer = layer_surface->initial_layer;
  layer_surface->current.layer = layer_surface->initial_layer;
}

static void
meta_wayland_layer_surface_init (MetaWaylandLayerSurface *layer_surface)
{
  /* Default state */
  layer_surface->pending.layer = META_LAYER_SHELL_LAYER_BACKGROUND;
  layer_surface->pending.keyboard_interactivity =
    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
  layer_surface->pending.exclusive_zone = 0;
  layer_surface->configured = FALSE;
  layer_surface->mapped = FALSE;
}

static MetaWaylandSurface *
meta_wayland_layer_surface_get_toplevel (MetaWaylandSurfaceRole *surface_role)
{
  return meta_wayland_surface_role_get_surface (surface_role);
}

typedef struct
{
  MetaWaylandSurface *root;
  ClutterActor *parent_actor;
  GHashTable *tree_actors;
} LayerSubsurfaceTraverseData;

static gboolean
raise_layer_subsurface_actor (GNode    *node,
                              gpointer  data)
{
  LayerSubsurfaceTraverseData *traverse_data = data;
  ClutterActor *parent_actor = traverse_data->parent_actor;
  MetaWaylandSurface *surface = node->data;
  MetaSurfaceActor *surface_actor;
  ClutterActor *actor;

  if (surface == traverse_data->root)
    return FALSE;

  surface_actor = meta_wayland_surface_get_actor (surface);
  if (!surface_actor)
    return FALSE;

  actor = CLUTTER_ACTOR (surface_actor);
  g_hash_table_add (traverse_data->tree_actors, actor);

  /* Visit surfaces in paint order and raise each to the top, so subsurfaces
   * end up stacked above the parent's content in the right relative order. */
  if (clutter_actor_contains (parent_actor, actor))
    clutter_actor_set_child_above_sibling (parent_actor, actor, NULL);
  else
    clutter_actor_add_child (parent_actor, actor);

  return FALSE;
}

/* Later subsurface changes are handled here rather than by
 * meta_window_actor_wayland_rebuild_surface_tree (), the way a toplevel's are:
 * a layer surface keeps its own surface actor as the subsurface host, on the
 * windowed layers too. Only the initial tree comes from rebuild_surface_tree (),
 * which runs once when assign_surface_actor () hands the actor over to a newly
 * created window actor. Subsurface positions accumulate up to the tree root, so
 * child actors land in the right place. Actors of subsurfaces that have left
 * the tree are removed here too. */
static void
meta_wayland_layer_surface_notify_subsurface_state_changed (MetaWaylandSurfaceRole *surface_role)
{
  MetaWaylandLayerSurface *layer_surface = META_WAYLAND_LAYER_SURFACE (surface_role);
  MetaWaylandSurface *surface =
    meta_wayland_surface_role_get_surface (surface_role);
  MetaSurfaceActor *surface_actor =
    meta_wayland_actor_surface_get_actor (META_WAYLAND_ACTOR_SURFACE (layer_surface));
  g_autoptr (GHashTable) tree_actors = NULL;
  g_autoptr (GList) children = NULL;
  LayerSubsurfaceTraverseData traverse_data;
  ClutterActor *parent_actor;
  GList *l;

  if (!surface || !surface_actor)
    return;

  parent_actor = CLUTTER_ACTOR (surface_actor);
  tree_actors = g_hash_table_new (NULL, NULL);

  traverse_data = (LayerSubsurfaceTraverseData) {
    .root = surface,
    .parent_actor = parent_actor,
    .tree_actors = tree_actors,
  };

  g_node_traverse (surface->subsurface_branch_node,
                   G_IN_ORDER,
                   G_TRAVERSE_LEAVES,
                   -1,
                   raise_layer_subsurface_actor,
                   &traverse_data);

  children = clutter_actor_get_children (parent_actor);
  for (l = children; l; l = l->next)
    {
      ClutterActor *child_actor = l->data;

      if (META_IS_SURFACE_ACTOR_WAYLAND (child_actor) &&
          !g_hash_table_contains (tree_actors, child_actor))
        clutter_actor_remove_child (parent_actor, child_actor);
    }
}

/* BACKGROUND surfaces are the wallpaper. They are not managed as MetaWindows. */
static gboolean
layer_wants_window (MetaLayerShellLayer layer)
{
  return layer != META_LAYER_SHELL_LAYER_BACKGROUND;
}

static void
apply_window_type_for_layer (MetaWaylandLayerSurface *layer_surface,
                             MetaWindow              *window)
{
  switch (layer_surface->current.layer)
    {
    case META_LAYER_SHELL_LAYER_BACKGROUND:
      g_warn_if_reached (); /* no window is created for this layer */
      break;
    case META_LAYER_SHELL_LAYER_BOTTOM:
      meta_window_set_type (window, META_WINDOW_DESKTOP);
      break;
    case META_LAYER_SHELL_LAYER_TOP:
    case META_LAYER_SHELL_LAYER_OVERLAY:
      /* Both are docks; they are told apart by their stage group, chosen by
       * get_window_group_for_window () for both the initial placement and any
       * later re-evaluation. */
      meta_window_set_type (window, META_WINDOW_DOCK);
      break;
    }
}

static void
meta_wayland_layer_surface_managed (MetaWaylandShellSurface *shell_surface,
                                    MetaWindow              *window)
{
  apply_window_type_for_layer (META_WAYLAND_LAYER_SURFACE (shell_surface),
                               window);
}

static void
meta_wayland_layer_surface_configure (MetaWaylandShellSurface        *shell_surface,
                                      MetaWaylandWindowConfiguration *configuration)
{
  /* Deliberately does nothing. A layer surface's size comes from its anchors,
   * margins and exclusive zone, and the client learns it through
   * zwlr_layer_surface_v1.configure, sent from apply_state. */
}

/* wlr-layer-shell has no counterpart to xdg_surface.ack_configure, so nothing
 * would ever retire a configuration queued for one of these windows. */
static gboolean
meta_wayland_layer_surface_tracks_configurations (MetaWaylandShellSurface *shell_surface)
{
  return FALSE;
}

static void
meta_wayland_layer_surface_shell_close (MetaWaylandShellSurface *shell_surface)
{
  meta_wayland_layer_surface_close (META_WAYLAND_LAYER_SURFACE (shell_surface));
}

static void
meta_wayland_layer_surface_ping (MetaWaylandShellSurface *shell_surface,
                                 uint32_t                 serial)
{
  /* wlr-layer-shell has no ping request. */
  meta_display_pong_for_serial (meta_get_display (), serial);
}

static void
meta_wayland_layer_surface_class_init (MetaWaylandLayerSurfaceClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  MetaWaylandSurfaceRoleClass *surface_role_class =
    META_WAYLAND_SURFACE_ROLE_CLASS (klass);
  MetaWaylandActorSurfaceClass *actor_surface_class =
    META_WAYLAND_ACTOR_SURFACE_CLASS (klass);
  MetaWaylandShellSurfaceClass *shell_surface_class =
    META_WAYLAND_SHELL_SURFACE_CLASS (klass);

  object_class->constructed = meta_wayland_layer_surface_constructed;
  object_class->dispose = meta_wayland_layer_surface_dispose;
  object_class->set_property = meta_wayland_layer_surface_set_property;
  object_class->get_property = meta_wayland_layer_surface_get_property;

  surface_role_class->apply_state = meta_wayland_layer_surface_apply_state;
  surface_role_class->get_toplevel = meta_wayland_layer_surface_get_toplevel;
  surface_role_class->is_on_logical_monitor =
    meta_wayland_layer_surface_is_on_logical_monitor;
  surface_role_class->notify_subsurface_state_changed =
    meta_wayland_layer_surface_notify_subsurface_state_changed;

  actor_surface_class->get_geometry_scale =
    meta_wayland_layer_surface_get_geometry_scale;

  shell_surface_class->configure = meta_wayland_layer_surface_configure;
  shell_surface_class->managed = meta_wayland_layer_surface_managed;
  shell_surface_class->close = meta_wayland_layer_surface_shell_close;
  shell_surface_class->ping = meta_wayland_layer_surface_ping;
  shell_surface_class->tracks_configurations =
    meta_wayland_layer_surface_tracks_configurations;

  layer_surface_props[PROP_OUTPUT] =
    g_param_spec_pointer ("output", NULL, NULL,
                          G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY);

  layer_surface_props[PROP_NAMESPACE] =
    g_param_spec_string ("namespace", NULL, NULL, NULL,
                         G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY);

  layer_surface_props[PROP_INITIAL_LAYER] =
    g_param_spec_uint ("initial-layer", NULL, NULL,
                       0, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
                       META_LAYER_SHELL_LAYER_BACKGROUND,
                       G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY);

  g_object_class_install_properties (object_class, N_PROPS, layer_surface_props);
}

MetaLayerShellLayer
meta_wayland_layer_surface_get_layer (MetaWaylandLayerSurface *layer_surface)
{
  return layer_surface->current.layer;
}

/**
 * meta_wayland_layer_surface_from_window:
 * @window: a #MetaWindow
 *
 * Returns: (nullable) (transfer none): the layer surface backing @window, or
 *   %NULL if @window is not layer-shell chrome.
 */
MetaWaylandLayerSurface *
meta_wayland_layer_surface_from_window (MetaWindow *window)
{
  if (window->client_type != META_WINDOW_CLIENT_TYPE_WAYLAND)
    return NULL;

  if (!window->surface || !window->surface->role)
    return NULL;

  if (!META_IS_WAYLAND_LAYER_SURFACE (window->surface->role))
    return NULL;

  return META_WAYLAND_LAYER_SURFACE (window->surface->role);
}

MetaWaylandOutput *
meta_wayland_layer_surface_get_output (MetaWaylandLayerSurface *layer_surface)
{
  return layer_surface->output;
}

MetaLogicalMonitor *
meta_wayland_layer_surface_get_logical_monitor (MetaWaylandLayerSurface *layer_surface)
{
  return get_layer_surface_logical_monitor (layer_surface);
}

gboolean
meta_wayland_layer_surface_is_overlay (MetaWaylandLayerSurface *layer_surface)
{
  return layer_surface->current.layer == META_LAYER_SHELL_LAYER_OVERLAY;
}

gboolean
meta_wayland_layer_surface_wants_keyboard_focus (MetaWaylandLayerSurface *layer_surface)
{
  return layer_surface->current.keyboard_interactivity !=
    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
}

/* Whether this surface took space out of the work area for itself. A zone of 0
 * reserves nothing, and -1 asks to ignore other surfaces' zones rather than to
 * claim one. Only a surface that reserved space has popups that need to be
 * allowed to cover it - see MetaPlacementRule.constrain_to_entire_monitor.
 *
 * The edge test mirrors meta_wayland_layer_surface_create_strut (): a zone that
 * resolves to no edge - a corner anchor without an explicit exclusive edge -
 * produces no strut, so such a surface reserved nothing however large its zone.
 * create_strut () also requires the surface to be mapped; this deliberately
 * does not, so a popup placed against a layer surface that has not drawn its
 * first buffer yet still gets the allowance its zone will claim. */
gboolean
meta_wayland_layer_surface_reserves_space (MetaWaylandLayerSurface *layer_surface)
{
  return layer_surface->current.exclusive_zone > 0 &&
         get_strut_side_for_state (&layer_surface->current) != (MetaSide) -1;
}

/* Layer shell protocol implementation */
static void
layer_shell_get_layer_surface (struct wl_client   *client,
                               struct wl_resource *resource,
                               uint32_t            id,
                               struct wl_resource *surface_resource,
                               struct wl_resource *output_resource,
                               uint32_t            layer,
                               const char         *namespace)
{
  MetaWaylandSurface *surface = wl_resource_get_user_data (surface_resource);
  MetaWaylandOutput *output = NULL;
  MetaWaylandLayerSurface *layer_surface;

  /* Check if surface already has a role */
  if (surface->role)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SHELL_V1_ERROR_ROLE,
                              "Surface already has a role");
      return;
    }

  /* Validate layer value */
  if (layer > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER,
                              "Invalid layer value");
      return;
    }

  /* Check if surface already has a buffer */
  if (surface->buffer_ref->buffer)
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SHELL_V1_ERROR_ALREADY_CONSTRUCTED,
                              "Surface has a buffer attached");
      return;
    }

  if (output_resource)
    output = wl_resource_get_user_data (output_resource);

  /* Create layer surface role via meta_wayland_surface_assign_role, which
   * also runs the role's assigned() hooks, including the surface actor
   * creation in MetaWaylandActorSurface. */
  if (!meta_wayland_surface_assign_role (surface,
                                         META_TYPE_WAYLAND_LAYER_SURFACE,
                                         "output", output,
                                         "namespace", namespace,
                                         "initial-layer", layer,
                                         NULL))
    {
      wl_resource_post_error (resource,
                              ZWLR_LAYER_SHELL_V1_ERROR_ROLE,
                              "wl_surface@%d already has a different role",
                              wl_resource_get_id (surface_resource));
      return;
    }

  layer_surface = META_WAYLAND_LAYER_SURFACE (surface->role);

  layer_surface->resource =
    wl_resource_create (client,
                        &zwlr_layer_surface_v1_interface,
                        wl_resource_get_version (resource),
                        id);

  wl_resource_set_implementation (layer_surface->resource,
                                  &layer_surface_interface,
                                  layer_surface,
                                  layer_surface_resource_destroyed);

  /* Add to tracking list and ensure signal is connected */
  {
    MetaWaylandLayerShell *layer_shell = wl_resource_get_user_data (resource);
    layer_shell->layer_surfaces = g_list_prepend (layer_shell->layer_surfaces,
                                                  layer_surface);
    meta_wayland_layer_shell_ensure_signal_connected (layer_shell);
  }

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer surface created: namespace=%s layer=%d output=%s\n",
              namespace ? namespace : "(null)",
              layer,
              layer_surface_output_name (output));

  /* Now that the surface's output is known, advertise its scale -- before the
   * initial configure, so the client renders at the right scale from its very
   * first frame. A layer surface names its output up front and needs no
   * inference. (see sway/desktop/layer_shell.c). */
  {
    MetaLogicalMonitor *logical_monitor =
      get_layer_surface_logical_monitor (layer_surface);

    if (logical_monitor)
      meta_wayland_surface_send_preferred_scale (
        surface, meta_logical_monitor_get_scale (logical_monitor));
  }

  /* The initial configure is sent in response to the client's initial commit
   * (see apply_state) — sending one here would reflect default state and its
   * ack could suppress the real configure. */
}

static void
layer_shell_destroy (struct wl_client   *client,
                     struct wl_resource *resource)
{
  wl_resource_destroy (resource);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_interface = {
  layer_shell_get_layer_surface,
  layer_shell_destroy,
};

static void
layer_shell_destructor (struct wl_resource *resource)
{
  MetaWaylandLayerShell *layer_shell = wl_resource_get_user_data (resource);

  layer_shell->shell_resources = g_list_remove (layer_shell->shell_resources,
                                                resource);
}

static void
bind_layer_shell (struct wl_client *client,
                  void             *data,
                  uint32_t          version,
                  uint32_t          id)
{
  MetaWaylandLayerShell *layer_shell = data;
  struct wl_resource *resource;

  resource = wl_resource_create (client,
                                 &zwlr_layer_shell_v1_interface,
                                 version,
                                 id);
  wl_resource_set_implementation (resource,
                                  &layer_shell_interface,
                                  layer_shell,
                                  layer_shell_destructor);

  layer_shell->shell_resources = g_list_prepend (layer_shell->shell_resources,
                                                 resource);
}

static void
meta_wayland_layer_shell_dispose (GObject *object)
{
  MetaWaylandLayerShell *layer_shell = META_WAYLAND_LAYER_SHELL (object);

  if (layer_shell->workareas_changed_handler_id != 0)
    {
      MetaDisplay *display = meta_get_display ();
      if (display)
        g_signal_handler_disconnect (display, layer_shell->workareas_changed_handler_id);
      layer_shell->workareas_changed_handler_id = 0;
    }

  if (layer_shell->monitors_changed_handler_id != 0)
    {
      MetaMonitorManager *monitor_manager = meta_monitor_manager_get ();
      if (monitor_manager)
        g_signal_handler_disconnect (monitor_manager,
                                     layer_shell->monitors_changed_handler_id);
      layer_shell->monitors_changed_handler_id = 0;
    }

  g_clear_pointer (&layer_shell->layer_surfaces, g_list_free);
  g_clear_pointer (&layer_shell->shell_resources, g_list_free);

  G_OBJECT_CLASS (meta_wayland_layer_shell_parent_class)->dispose (object);
}

static void
meta_wayland_layer_shell_init (MetaWaylandLayerShell *layer_shell)
{
}

static void
meta_wayland_layer_shell_class_init (MetaWaylandLayerShellClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = meta_wayland_layer_shell_dispose;

  layer_shell_signals[LAYER_SHELL_SIGNAL_LAYER_SURFACE_MAPPED] =
    g_signal_new ("layer-surface-mapped",
                  G_TYPE_FROM_CLASS (object_class),
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 1,
                  META_TYPE_WAYLAND_LAYER_SURFACE);

  layer_shell_signals[LAYER_SHELL_SIGNAL_LAYER_SURFACE_UNMAPPED] =
    g_signal_new ("layer-surface-unmapped",
                  G_TYPE_FROM_CLASS (object_class),
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 1,
                  META_TYPE_WAYLAND_LAYER_SURFACE);
}

static MetaWaylandLayerShell *
meta_wayland_layer_shell_new (MetaWaylandCompositor *compositor)
{
  MetaWaylandLayerShell *layer_shell;

  layer_shell = g_object_new (META_TYPE_WAYLAND_LAYER_SHELL, NULL);
  layer_shell->compositor = compositor;

  if (wl_global_create (compositor->wayland_display,
                        &zwlr_layer_shell_v1_interface,
                        META_ZWLR_LAYER_SHELL_V1_VERSION,
                        layer_shell, bind_layer_shell) == NULL)
    {
      g_warning ("Failed to register wlr_layer_shell_v1 global");
      g_object_unref (layer_shell);
      return NULL;
    }

  meta_topic (META_DEBUG_LAYER_SHELL,
              "Layer shell protocol initialized (version %d)\n",
              META_ZWLR_LAYER_SHELL_V1_VERSION);

  return layer_shell;
}

void
meta_wayland_layer_shell_update_struts (MetaWaylandCompositor *compositor)
{
  MetaWaylandLayerShell *layer_shell;
  MetaDisplay *display;
  MetaWorkspaceManager *workspace_manager;
  GList *workspaces;
  GList *l;
  GSList *struts = NULL;

  layer_shell = meta_wayland_layer_shell_from_compositor (compositor);
  if (!layer_shell)
    return;

  display = meta_get_display ();
  if (!display)
    return;

  workspace_manager = meta_display_get_workspace_manager (display);
  if (!workspace_manager)
    return;

  for (l = layer_shell->layer_surfaces; l; l = l->next)
    {
      MetaWaylandLayerSurface *surface = l->data;
      MetaStrut *strut = meta_wayland_layer_surface_create_strut (surface);

      if (strut)
        struts = g_slist_prepend (struts, strut);
    }

  workspaces = meta_workspace_manager_get_workspaces (workspace_manager);
  for (l = workspaces; l; l = l->next)
    {
      MetaWorkspace *workspace = l->data;
      meta_workspace_set_layer_shell_struts (workspace, struts);
    }

  g_slist_free_full (struts, g_free);
}

/* @output_resized distinguishes the two reasons a layer surface's bounds can
 * move: a workarea change (a panel's exclusive zone appearing or going away),
 * or the output itself changing size (a monitor rescale or mode change). A
 * full-output surface - exclusive_zone == -1 (like wallpaper) - is unaffected
 * by the former but must be reconfigured for the latter, or it keeps its old
 * logical size and the compositor shows only part of it. */
static void
reconfigure_layer_surfaces (MetaWaylandCompositor *compositor,
                            gboolean               output_resized)
{
  MetaWaylandLayerShell *layer_shell;
  GList *l;

  layer_shell = meta_wayland_layer_shell_from_compositor (compositor);
  if (!layer_shell)
    return;

  for (l = layer_shell->layer_surfaces; l; l = l->next)
    {
      MetaWaylandLayerSurface *layer_surface = l->data;

      /* A bound output whose monitor was unplugged, or whose global was
       * re-created to keep monitor order, is made inert immediately but only
       * destroyed after a delay — close the surface now rather than leaving it
       * misplaced on the fallback monitor until then. */
      if (layer_surface->output && !layer_surface->output->logical_monitor)
        {
          meta_wayland_layer_surface_close (layer_surface);
          continue;
        }

      if (layer_surface->mapped &&
          (output_resized || layer_surface->current.exclusive_zone != -1))
        {
          MetaWindow *window = layer_surface_get_window (layer_surface);

          if (window)
            {
              reposition_layer_window (layer_surface, window);
            }
          else
            {
              MetaSurfaceActor *surface_actor =
                meta_wayland_actor_surface_get_actor (
                  META_WAYLAND_ACTOR_SURFACE (layer_surface));

              if (surface_actor)
                {
                  int x, y;

                  calculate_surface_position (layer_surface, &x, &y);
                  clutter_actor_set_position (CLUTTER_ACTOR (surface_actor), x, y);
                }
            }

          /* Also send configure in case size changed */
          meta_wayland_layer_surface_send_configure (layer_surface);
        }
    }

  /* Recalculate layer-shell struts since surface positions changed */
  meta_wayland_layer_shell_update_struts (compositor);
}

void
meta_wayland_layer_shell_on_workarea_changed (MetaWaylandCompositor *compositor)
{
  reconfigure_layer_surfaces (compositor, FALSE);
}

void
meta_wayland_layer_shell_on_monitors_changed (MetaWaylandCompositor *compositor)
{
  reconfigure_layer_surfaces (compositor, TRUE);
}

MetaWaylandLayerShell *
meta_wayland_compositor_get_layer_shell (MetaWaylandCompositor *compositor)
{
  return meta_wayland_layer_shell_from_compositor (compositor);
}

/**
 * meta_wayland_layer_shell_find_surfaces:
 * @layer_shell: a #MetaWaylandLayerShell
 * @layer: the layer to match
 * @logical_monitor: (nullable): restrict to surfaces shown on this monitor
 *
 * Returns every mapped surface in @layer - the protocol allows any number of
 * them to share one.
 *
 * Matches on the monitor a surface is actually placed on, not on the output it
 * bound: binding one is optional, and a surface without one still gets placed
 * (on the primary monitor). Filtering by bound output would silently drop it.
 *
 * Returns: (transfer container) (element-type MetaWaylandLayerSurface): the
 *   matching surfaces newest-first, or %NULL.
 */
GList *
meta_wayland_layer_shell_find_surfaces (MetaWaylandLayerShell  *layer_shell,
                                        MetaLayerShellLayer     layer,
                                        MetaLogicalMonitor     *logical_monitor)
{
  GList *matches = NULL;
  GList *l;

  g_return_val_if_fail (layer_shell != NULL, NULL);

  for (l = layer_shell->layer_surfaces; l; l = l->next)
    {
      MetaWaylandLayerSurface *surface = l->data;

      if (!surface->mapped)
        continue;

      if (surface->current.layer != layer)
        continue;

      if (logical_monitor != NULL &&
          get_layer_surface_logical_monitor (surface) != logical_monitor)
        continue;

      matches = g_list_prepend (matches, surface);
    }

  return g_list_reverse (matches);
}

const char *
meta_wayland_layer_surface_get_namespace (MetaWaylandLayerSurface *layer_surface)
{
  g_return_val_if_fail (layer_surface != NULL, NULL);

  return layer_surface->namespace;
}

void
meta_wayland_init_layer_shell (MetaWaylandCompositor *compositor)
{
  g_object_set_data_full (G_OBJECT (compositor), "-meta-wayland-layer-shell",
                          meta_wayland_layer_shell_new (compositor),
                          g_object_unref);
}
