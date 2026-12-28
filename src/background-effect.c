// SPDX-License-Identifier: GPL-2.0-only
/*
 * background-effect.c - ext-background-effect-v1 support for labwc
 *
 * Protocol handling is based on the ext-background-effect-v1 code in
 * wlroots (MIT licensed), see wlroots/types/wlr_ext_background_effect_v1.c
 * (gitlab.freedesktop.org/wlroots/wlroots !5304). labwc cannot use it
 * because the protocol was merged into wlroots master (0.21) while labwc
 * links against wlroots-0.20, so the protocol handling is implemented
 * here instead.
 *
 * The blur itself is rendered by SceneFX: for every surface that requests
 * a blur region, wlr_scene_blur node(s) are kept inside the scene-tree
 * that holds the surface, lowered below the surface content. The nodes
 * blur everything that is rendered below them (wallpaper, other windows)
 * - the same approximation suggested by Consolatis in
 * labwc/labwc discussion #3391.
 *
 * The scene-node rendering a surface is cached (and invalidated when it
 * is destroyed) so that the scene-graph only has to be searched once per
 * surface. Blur parameters come from the <blur> section of rc.xml and are
 * (re)applied by background_effect_reconfigure().
 */
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#include "background-effect.h"
#include "common/macros.h"
#include "common/mem.h"
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "ext-background-effect-v1-protocol.h"
#include "labwc.h"
#include "output.h"
#include "view.h"

#define BACKGROUND_EFFECT_VERSION 1

/* A single wlr_scene_blur node owned by a background_effect_surface */
struct blur_node {
	struct wl_list link; /* background_effect_surface.blur_nodes */
	struct wlr_scene_blur *blur;
	struct wl_listener destroy;
};

struct background_effect_surface {
	struct wl_resource *resource;
	struct wlr_surface *wlr_surface;
	struct wlr_addon addon;
	struct wlr_surface_synced synced;
	struct background_effect_surface_state pending, current;

	struct wl_list link; /* surfaces */

	/* Scene-graph nodes visualising `current.blur_region` */
	struct wl_list blur_nodes; /* blur_node.link */
	pixman_region32_t applied; /* region the blur_nodes cover */
	struct wlr_scene_tree *applied_tree; /* tree the blur_nodes live in */
	int applied_x, applied_y; /* surface node offset inside applied_tree */
	/*
	 * Whether the blur_nodes were created with the SceneFX spill
	 * compensation (see blur_region_compensate()) - the answer changes
	 * with the output scale, so it takes part in the "nothing changed"
	 * check below.
	 */
	bool applied_compensate;
	float applied_liquid;
	int applied_radius;

	/*
	 * Scene-node rendering wlr_surface, cached to avoid searching the
	 * whole scene-graph on every commit. Cleared (and the blur nodes
	 * dropped) when the node is destroyed.
	 */
	struct wlr_scene_node *surface_node;
	struct wl_listener surface_node_destroy;

	bool automatic;
};

struct background_effect {
	struct wl_global *global;
	struct wl_list resources; /* wl_resource.link */
	uint32_t capabilities;
	struct wl_listener display_destroy;
};

/*
 * Return the view whose scene_tree is an ancestor of @node, i.e. the
 * owner of the surface. NULL for surfaces not owned by a view (layer
 * shell clients, popups, ...).
 */
static struct view *
find_view_for_node(struct wlr_scene_node *node)
{
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		if (!view->scene_tree) {
			continue;
		}
		for (struct wlr_scene_node *n = node;
				n;
				n = n->parent ? &n->parent->node : NULL) {
			if (n == &view->scene_tree->node) {
				return view;
			}
		}
	}
	return NULL;
}

/* Absolute (scene root relative) position of @node */
static void
node_absolute_position(struct wlr_scene_node *node, int *x, int *y)
{
	*x = 0;
	*y = 0;
	for (struct wlr_scene_node *n = node;
			n;
			n = n->parent ? &n->parent->node : NULL) {
		*x += n->x;
		*y += n->y;
	}
}

/*
 * Dedicated home for the blur nodes of a view: the bottom-most child of
 * view->scene_tree, i.e. below ssd->tree but above the backdrop.
 *
 * SceneFX renders a WLR_SCENE_NODE_BLUR clipped to its visible region
 * expanded by one buffer pixel at fractional scales (round_up in
 * scene_entry_render()), so the blur always spills ~1px outside its own
 * box. Keeping it below the SSD lets the border cover that spill instead
 * of the other way around.
 *
 * Lowered on every call because ssd_create() lowers ssd->tree to the
 * bottom of view->scene_tree when the SSD is (re)created, e.g. on
 * reconfigure or ToggleDecorations, while an idle client may not commit
 * again for a long time.
 */
static struct wlr_scene_tree *
view_get_blur_tree(struct view *view)
{
	assert(view->scene_tree);
	if (!view->blur_tree) {
		view->blur_tree = lab_wlr_scene_tree_create(view->scene_tree);
	}
	wlr_scene_node_lower_to_bottom(&view->blur_tree->node);
	return view->blur_tree;
}

/*
 * SceneFX renders a WLR_SCENE_NODE_BLUR clipped to the node's visible
 * region converted to buffer coordinates with round_up=true, which
 * expands the region by one buffer pixel whenever the output scale is
 * fractional (scale_region() in scenefx/types/scene/wlr_scene.c). A blur
 * node therefore paints ~1px outside of its own box.
 *
 * For views that spill is hidden by the SSD, which is rendered above the
 * blur nodes. Layer-shell surfaces (bars, docks) have nothing around them:
 * on a detailed wallpaper the spill shows up as a ~1px halo of blurred
 * backdrop hugging the client's outline, made worse by clients that
 * approximate rounded shapes with a staircase of rectangles.
 *
 * Shrink the outer contour of @region by one logical pixel so that the
 * spill lands back on the requested area. The erosion is calculated on the
 * union, so boundaries shared with another rect of the same region - the
 * steps of a client side tessellated rounded rectangle - stay untouched
 * and keep their coverage.
 *
 * Returns false when the region is too small to survive the erosion; the
 * caller then keeps the original region.
 */
static bool
blur_region_compensate(pixman_region32_t *region)
{
	static const int offsets[][2] = {
		{ 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 },
		{ 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 },
	};
	pixman_region32_t eroded, shifted;

	pixman_region32_init(&eroded);
	pixman_region32_copy(&eroded, region);
	for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
		pixman_region32_init(&shifted);
		pixman_region32_copy(&shifted, region);
		pixman_region32_translate(&shifted,
			offsets[i][0], offsets[i][1]);
		pixman_region32_intersect(&eroded, &eroded, &shifted);
		pixman_region32_fini(&shifted);
	}
	bool success = pixman_region32_not_empty(&eroded);
	if (success) {
		pixman_region32_copy(region, &eroded);
	}
	pixman_region32_fini(&eroded);
	return success;
}

/*
 * True when at least one usable output runs at a fractional scale in
 * (1, 2), i.e. when SceneFX applies the one buffer pixel spill and the
 * compensating erosion costs at most one boundary row inside the
 * requested region.
 *
 * Outside that range the trade is not worth it: at scale >= 2 eroding by
 * one logical pixel costs two buffer rows of blur inside the client's
 * shape, at scale <= 1 fractional it would not fully absorb the one pixel
 * spill anyway. Integer scales have no spill at all (scale_region()
 * only expands when floor(scale) != scale).
 */
static bool
spill_compensation_in_use(void)
{
	struct output *output;

	wl_list_for_each(output, &server.outputs, link) {
		if (!output_is_usable(output)) {
			continue;
		}
		float scale = output->wlr_output->scale;
		if (scale > 1.f && scale < 2.f && scale != (float)(int)scale) {
			return true;
		}
	}
	return false;
}

/*
 * All live background_effect_surface objects, so that the <blur> config
 * can be re-applied to already existing blur nodes.
 */
static struct wl_list surfaces = { &surfaces, &surfaces };

static const struct ext_background_effect_surface_v1_interface surface_impl;
static const struct ext_background_effect_manager_v1_interface manager_impl;

static struct background_effect_surface *
surface_from_resource(struct wl_resource *resource)
{
	assert(wl_resource_instance_of(resource,
		&ext_background_effect_surface_v1_interface, &surface_impl));
	return wl_resource_get_user_data(resource);
}

/*
 * Find the scene-node directly rendering @surface. Blur nodes are added to
 * the tree containing that node so that they render above everything below
 * the window but below the window content itself.
 *
 * Returns NULL when the surface is not part of the scene-graph (yet),
 * e.g. for views on an invisible workspace.
 */
static struct wlr_scene_node *
find_surface_node(struct wlr_scene_tree *root, struct wlr_surface *surface)
{
	struct wlr_scene_node *child, *tmp;
	wl_list_for_each_safe(child, tmp, &root->children, link) {
		if (child->type == WLR_SCENE_NODE_TREE) {
			struct wlr_scene_node *found = find_surface_node(
				wlr_scene_tree_from_node(child), surface);
			if (found) {
				return found;
			}
		} else if (child->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_surface *scene_surface =
				wlr_scene_surface_try_from_buffer(
					wlr_scene_buffer_from_node(child));
			if (scene_surface && scene_surface->surface == surface) {
				return child;
			}
		}
	}
	return NULL;
}

static void
handle_blur_node_destroy(struct wl_listener *listener, void *data)
{
	struct blur_node *blur_node =
		wl_container_of(listener, blur_node, destroy);
	wl_list_remove(&blur_node->destroy.link);
	wl_list_remove(&blur_node->link);
	free(blur_node);
}

static void
blur_nodes_destroy(struct background_effect_surface *surface)
{
	struct blur_node *blur_node, *tmp;
	if (!wl_list_empty(&surface->blur_nodes)) {
		wlr_log(WLR_DEBUG, "ext-background-effect-v1: destroying %d "
			"blur node(s) for surface %p",
			(int)wl_list_length(&surface->blur_nodes),
			(void *)surface->wlr_surface);
	}
	wl_list_for_each_safe(blur_node, tmp, &surface->blur_nodes, link) {
		/* frees blur_node through handle_blur_node_destroy() */
		wlr_scene_node_destroy(&blur_node->blur->node);
	}
	pixman_region32_clear(&surface->applied);
	surface->applied_tree = NULL;
}

/*
 * The scene-node rendering the surface went away (view unmapped, content
 * re-created, ...): drop the blur nodes living next to it and cache the
 * surface node anew on the next commit.
 */
static void
handle_surface_node_destroy(struct wl_listener *listener, void *data)
{
	struct background_effect_surface *surface =
		wl_container_of(listener, surface, surface_node_destroy);
	struct wlr_scene_tree *parent = surface->surface_node->parent;
	wl_list_remove(&surface->surface_node_destroy.link);
	surface->surface_node = NULL;

	struct blur_node *blur_node, *tmp;
	wl_list_for_each_safe(blur_node, tmp, &surface->blur_nodes, link) {
		if (blur_node->blur->node.parent == parent) {
			wlr_scene_node_set_enabled(&blur_node->blur->node, false);
		} else {
			wlr_scene_node_destroy(&blur_node->blur->node);
		}
	}
	pixman_region32_clear(&surface->applied);
	surface->applied_tree = NULL;
}

static int
component_root(int *parent, int i)
{
	while (parent[i] != i) {
		parent[i] = parent[parent[i]];
		i = parent[i];
	}
	return i;
}

static bool
boxes_touch(const pixman_box32_t *a, const pixman_box32_t *b)
{
	return a->x1 <= b->x2 && b->x1 <= a->x2
		&& a->y1 <= b->y2 && b->y1 <= a->y2
		&& ((a->x1 < b->x2 && b->x1 < a->x2)
			|| (a->y1 < b->y2 && b->y1 < a->y2));
}

static pixman_box32_t *
region_components(pixman_region32_t *region, int *count)
{
	int n_rects;
	const pixman_box32_t *rects =
		pixman_region32_rectangles(region, &n_rects);
	*count = 0;
	if (n_rects == 0) {
		return NULL;
	}
	int *parent = znew_n(int, n_rects);
	pixman_box32_t *boxes = znew_n(pixman_box32_t, n_rects);
	for (int i = 0; i < n_rects; i++) {
		parent[i] = i;
	}
	for (int i = 0; i < n_rects; i++) {
		for (int j = i + 1; j < n_rects; j++) {
			if (boxes_touch(&rects[i], &rects[j])) {
				parent[component_root(parent, j)] =
					component_root(parent, i);
			}
		}
	}
	for (int i = 0; i < n_rects; i++) {
		if (component_root(parent, i) != i) {
			continue;
		}
		pixman_box32_t box = rects[i];
		for (int j = 0; j < n_rects; j++) {
			if (j != i && component_root(parent, j) == i) {
				box.x1 = MIN(box.x1, rects[j].x1);
				box.y1 = MIN(box.y1, rects[j].y1);
				box.x2 = MAX(box.x2, rects[j].x2);
				box.y2 = MAX(box.y2, rects[j].y2);
			}
		}
		boxes[(*count)++] = box;
	}
	free(parent);
	return boxes;
}

/*
 * Liquid glass has to let what is behind it be recognised, so it blurs less
 * than frosted glass. A large panel holds text over whatever it covers, and
 * keeps more of the blur than a dock or a bar.
 */
static void
blur_apply_strength(struct wlr_scene_blur *blur,
		const struct background_effect_surface_state *state)
{
	float strength = rc.blur.strength * state->strength_scale;
	if (state->liquid > 0.0f && strength > 0.0f) {
		float side = MIN(blur->width, blur->height);
		float large = CLAMP((side - 90.0f) / 210.0f, 0.0f, 1.0f);
		strength = 0.08f + 0.92f * powf(strength, 3.0f - 2.0f * large);
	}
	wlr_scene_blur_set_strength(blur, strength);
}

/*
 * A toplevel paints its own background over the material, which hides
 * the refraction and the rim of a liquid region. A second liquid node
 * right above the surface renders only the bezel band, fading inward.
 */
static void
blur_overlay_create(struct background_effect_surface *surface,
		struct wlr_scene_node *node, const pixman_box32_t *rect)
{
	struct background_effect_surface_state *state = &surface->current;
	int width = rect->x2 - rect->x1;
	int height = rect->y2 - rect->y1;
	/* A clipped surface has its node at the clip, not at its origin */
	bool in_view = find_view_for_node(node);
	int origin_x = in_view ? 0 : node->x;
	int origin_y = in_view ? 0 : node->y;
	struct wlr_scene_blur *blur =
		wlr_scene_blur_create(node->parent, width, height);
	if (!blur) {
		wlr_log(WLR_ERROR, "failed to create liquid overlay node");
		return;
	}
	wlr_scene_node_set_position(&blur->node,
		origin_x + rect->x1, origin_y + rect->y1);
	blur_apply_strength(blur, state);
	wlr_scene_blur_set_corner_radius(blur, state->corner_radius);
	wlr_scene_blur_set_liquid(blur, state->liquid);
	wlr_scene_blur_set_liquid_overlay(blur, true);
	wlr_scene_node_place_above(&blur->node, node);

	struct blur_node *blur_node = znew(*blur_node);
	blur_node->blur = blur;
	blur_node->destroy.notify = handle_blur_node_destroy;
	wl_signal_add(&blur->node.events.destroy, &blur_node->destroy);
	wl_list_insert(&surface->blur_nodes, &blur_node->link);
}

/*
 * Create/destroy wlr_scene_blur nodes so that they match the committed
 * blur region of the surface.
 */
static void
blur_nodes_update(struct background_effect_surface *surface)
{
	struct background_effect_surface_state *state = &surface->current;
	struct blur_node *blur_node;
	wl_list_for_each(blur_node, &surface->blur_nodes, link) {
		blur_apply_strength(blur_node->blur, state);
	}
	int surface_width = surface->wlr_surface->current.width;
	int surface_height = surface->wlr_surface->current.height;
	pixman_region32_t region;

	/* The region is clipped to the surface, as required by the protocol */
	pixman_region32_init(&region);
	if (pixman_region32_not_empty(&state->blur_region)
			&& surface_width > 0 && surface_height > 0) {
		pixman_region32_t surface_box;
		pixman_region32_init_rect(&surface_box, 0, 0,
			surface_width, surface_height);
		pixman_region32_intersect(&region, &surface_box,
			&state->blur_region);
		pixman_region32_fini(&surface_box);
	}

	if (!pixman_region32_not_empty(&region)) {
		/* No blur: empty region (or an unmapped surface) */
		blur_nodes_destroy(surface);
		pixman_region32_fini(&region);
		return;
	}

	/*
	 * Locate the scene-node rendering the surface. It is cached, so the
	 * scene-graph is only searched once per surface; the cache is
	 * invalidated by handle_surface_node_destroy().
	 */
	struct wlr_scene_node *node = surface->surface_node;
	if (!node && server.scene) {
		node = find_surface_node(&server.scene->tree,
			surface->wlr_surface);
		if (!node) {
			/* Not in the scene-graph; retried on the next commit */
			pixman_region32_fini(&region);
			return;
		}
		surface->surface_node = node;
		surface->surface_node_destroy.notify =
			handle_surface_node_destroy;
		wl_signal_add(&node->events.destroy,
			&surface->surface_node_destroy);
	}
	if (!node) {
		pixman_region32_fini(&region);
		return;
	}

	/*
	 * Blur nodes live below the SSD so that the server-side border
	 * covers the ~1px blur spill produced by SceneFX at fractional
	 * scales (see view_get_blur_tree()).
	 * Views without an SSD (CSD) get the same tree at the bottom of
	 * view->scene_tree, which is equivalent to the previous behaviour.
	 * Surfaces not owned by a view (layer-shell, popups, ...) keep the
	 * old placement inside the tree holding the surface node.
	 */
	struct view *view = find_view_for_node(node);
	struct wlr_scene_tree *tree;
	int offset_x, offset_y;
	if (view) {
		tree = view_get_blur_tree(view);
		int node_x, node_y, tree_x, tree_y;
		/*
		 * The tree of the surface starts at its origin, also when
		 * the window geometry clips it and moves the node itself.
		 */
		node_absolute_position(&node->parent->node, &node_x, &node_y);
		node_absolute_position(&tree->node, &tree_x, &tree_y);
		offset_x = node_x - tree_x;
		offset_y = node_y - tree_y;
	} else {
		tree = node->parent;
		offset_x = node->x;
		offset_y = node->y;
	}

	/*
	 * Compensate the SceneFX spill only where it is not covered
	 * anyway: layer-shell surfaces and views without an SSD (CSD).
	 * Where an SSD is present its border renders above the blur nodes
	 * and hides the spill, and compensating would only cost a blurred
	 * pixel row along the window edge.
	 */
	bool compensate = spill_compensation_in_use()
		&& (!view || !view->ssd);

	if (!wl_list_empty(&surface->blur_nodes)
			&& surface->applied_tree == tree
			&& surface->applied_x == offset_x
			&& surface->applied_y == offset_y
			&& surface->applied_compensate == compensate
			&& surface->applied_liquid == state->liquid
			&& surface->applied_radius == state->corner_radius
			&& pixman_region32_equal(&surface->applied, &region)) {
		/* Nothing changed */
		pixman_region32_fini(&region);
		return;
	}

	blur_nodes_destroy(surface);

	/*
	 * Region actually covered by the blur nodes: the requested one,
	 * shrunk by the SceneFX spill where the spill would be visible on
	 * the backdrop (no SSD to hide it under). `region` itself stays the
	 * client's request, it is what `applied` compares against.
	 */
	pixman_region32_t node_region;
	pixman_region32_init(&node_region);
	pixman_region32_copy(&node_region, &region);
	if (compensate && state->liquid <= 0.0f) {
		blur_region_compensate(&node_region);
	}

	int n_rects;
	pixman_box32_t *shapes = NULL;
	const pixman_box32_t *rects;
	if (state->liquid > 0.0f) {
		shapes = region_components(&node_region, &n_rects);
		rects = shapes;
	} else {
		/*
		 * A rounded region arrives as one rectangle per scanline of
		 * its corners, and SceneFX runs the whole blur pipeline once
		 * per node. Blur the region's extents with a single node
		 * clipped to the region instead of one node per rectangle.
		 */
		n_rects = pixman_region32_empty(&node_region) ? 0 : 1;
		rects = pixman_region32_extents(&node_region);
	}
	for (int i = 0; i < n_rects; i++) {
		int x = offset_x + rects[i].x1;
		int y = offset_y + rects[i].y1;
		int width = rects[i].x2 - rects[i].x1;
		int height = rects[i].y2 - rects[i].y1;

		struct wlr_scene_blur *blur =
			wlr_scene_blur_create(tree, width, height);
		if (!blur) {
			wlr_log(WLR_ERROR, "failed to create blur node");
			continue;
		}
		wlr_scene_node_set_position(&blur->node, x, y);
		blur_apply_strength(blur, &surface->current);
		if (state->liquid > 0.0f) {
			wlr_scene_blur_set_corner_radius(blur, state->corner_radius);
			wlr_scene_blur_set_liquid(blur, state->liquid);
		} else if (pixman_region32_n_rects(&node_region) > 1) {
			pixman_region32_t clip;
			pixman_region32_init(&clip);
			pixman_region32_copy(&clip, &node_region);
			pixman_region32_translate(&clip, -rects[i].x1, -rects[i].y1);
			wlr_scene_blur_set_clip_region(blur, &clip);
			pixman_region32_fini(&clip);
		}
		/*
		 * Render below the surface content. Required for the fallback
		 * tree (the surface node is a sibling there); in
		 * view->blur_tree the content always renders above, so
		 * lowering is harmless.
		 */
		wlr_scene_node_lower_to_bottom(&blur->node);

		struct blur_node *blur_node = znew(*blur_node);
		blur_node->blur = blur;
		blur_node->destroy.notify = handle_blur_node_destroy;
		wl_signal_add(&blur->node.events.destroy, &blur_node->destroy);
		wl_list_insert(&surface->blur_nodes, &blur_node->link);

		if (view && state->liquid > 0.0f) {
			blur_overlay_create(surface, node, &rects[i]);
		}
	}

	free(shapes);
	pixman_region32_copy(&surface->applied, &region);
	surface->applied_liquid = state->liquid;
	surface->applied_radius = state->corner_radius;
	surface->applied_tree = tree;
	surface->applied_x = offset_x;
	surface->applied_y = offset_y;
	surface->applied_compensate = compensate;
	const pixman_box32_t *extents = pixman_region32_extents(&node_region);
	wlr_log(WLR_DEBUG, "ext-background-effect-v1: created %d blur "
		"node(s) for surface %p covering %dx%d",
		n_rects, (void *)surface->wlr_surface,
		extents->x2 - extents->x1, extents->y2 - extents->y1);
	pixman_region32_fini(&node_region);
	pixman_region32_fini(&region);
}

static void
background_effect_surface_destroy(struct background_effect_surface *surface)
{
	if (!surface) {
		return;
	}
	blur_nodes_destroy(surface);
	if (surface->surface_node) {
		wl_list_remove(&surface->surface_node_destroy.link);
	}
	wl_list_remove(&surface->link);
	pixman_region32_fini(&surface->applied);
	wlr_surface_synced_finish(&surface->synced);
	wlr_addon_finish(&surface->addon);
	if (surface->resource) {
		wl_resource_set_user_data(surface->resource, NULL);
	}
	free(surface);
}

static void
surface_handle_resource_destroy(struct wl_resource *resource)
{
	background_effect_surface_destroy(surface_from_resource(resource));
}

static void
surface_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
surface_handle_set_blur_region(struct wl_client *client,
		struct wl_resource *resource,
		struct wl_resource *region_resource)
{
	struct background_effect_surface *surface =
		surface_from_resource(resource);

	if (!surface) {
		/* The associated wl_surface has been destroyed: inert object */
		wl_resource_post_error(resource,
			EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED,
			"The wl_surface object has been destroyed");
		return;
	}

	if (region_resource) {
		const pixman_region32_t *region =
			wlr_region_from_resource(region_resource);
		pixman_region32_copy(&surface->pending.blur_region, region);
	} else {
		pixman_region32_clear(&surface->pending.blur_region);
	}
}

static const struct ext_background_effect_surface_v1_interface surface_impl = {
	.destroy = surface_handle_destroy,
	.set_blur_region = surface_handle_set_blur_region,
};

static void
surface_synced_init_state(void *_state)
{
	struct background_effect_surface_state *state = _state;
	pixman_region32_init(&state->blur_region);
	state->strength_scale = 1.0f;
	state->liquid = 0.0f;
	state->corner_radius = 0;
}

static void
surface_synced_finish_state(void *_state)
{
	struct background_effect_surface_state *state = _state;
	pixman_region32_fini(&state->blur_region);
}

static void
surface_synced_move_state(void *_dst, void *_src)
{
	struct background_effect_surface_state *dst = _dst;
	struct background_effect_surface_state *src = _src;
	pixman_region32_copy(&dst->blur_region, &src->blur_region);
	dst->strength_scale = src->strength_scale;
	dst->liquid = src->liquid;
	dst->corner_radius = src->corner_radius;
}

static void
surface_synced_commit(struct wlr_surface_synced *synced)
{
	struct background_effect_surface *surface =
		wl_container_of(synced, surface, synced);
	blur_nodes_update(surface);
}

static const struct wlr_surface_synced_impl surface_synced_impl = {
	.state_size = sizeof(struct background_effect_surface_state),
	.init_state = surface_synced_init_state,
	.finish_state = surface_synced_finish_state,
	.move_state = surface_synced_move_state,
	.commit = surface_synced_commit,
};

static void
surface_addon_destroy(struct wlr_addon *addon)
{
	struct background_effect_surface *surface =
		wl_container_of(addon, surface, addon);
	background_effect_surface_destroy(surface);
}

static const struct wlr_addon_interface surface_addon_impl = {
	.name = "background_effect_surface",
	.destroy = surface_addon_destroy,
};

static struct background_effect_surface *
surface_from_wlr_surface(struct wlr_surface *wlr_surface)
{
	struct wlr_addon *addon = wlr_addon_find(&wlr_surface->addons,
		NULL, &surface_addon_impl);
	if (!addon) {
		return NULL;
	}
	struct background_effect_surface *surface =
		wl_container_of(addon, surface, addon);
	return surface;
}

const struct background_effect_surface_state *
background_effect_get_state(struct wlr_surface *wlr_surface)
{
	struct background_effect_surface *surface =
		surface_from_wlr_surface(wlr_surface);
	if (!surface) {
		return NULL;
	}
	return &surface->current;
}

static void
manager_handle_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
manager_handle_get_background_effect(struct wl_client *client,
		struct wl_resource *manager_resource, uint32_t id,
		struct wl_resource *surface_resource)
{
	struct wlr_surface *wlr_surface =
		wlr_surface_from_resource(surface_resource);

	struct background_effect_surface *existing =
		surface_from_wlr_surface(wlr_surface);
	if (existing && existing->automatic) {
		background_effect_surface_destroy(existing);
	} else if (existing) {
		wl_resource_post_error(manager_resource,
			EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS,
			"The wl_surface object already has a "
			"ext_background_effect_surface_v1 object");
		return;
	}

	struct background_effect_surface *surface =
		calloc(1, sizeof(*surface));
	if (!surface) {
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	if (!wlr_surface_synced_init(&surface->synced, wlr_surface,
			&surface_synced_impl, &surface->pending,
			&surface->current)) {
		free(surface);
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	uint32_t version = wl_resource_get_version(manager_resource);
	surface->resource = wl_resource_create(client,
		&ext_background_effect_surface_v1_interface, version, id);
	if (!surface->resource) {
		wlr_surface_synced_finish(&surface->synced);
		free(surface);
		wl_resource_post_no_memory(manager_resource);
		return;
	}

	wl_resource_set_implementation(surface->resource, &surface_impl,
		surface, surface_handle_resource_destroy);

	surface->wlr_surface = wlr_surface;
	wlr_addon_init(&surface->addon, &wlr_surface->addons, NULL,
		&surface_addon_impl);
	wl_list_init(&surface->blur_nodes);
	pixman_region32_init(&surface->applied);
	wl_list_insert(&surfaces, &surface->link);

	wlr_log(WLR_DEBUG, "ext-background-effect-v1: new background effect "
		"object for surface %p", (void *)wlr_surface);
}

static const struct ext_background_effect_manager_v1_interface manager_impl = {
	.destroy = manager_handle_destroy,
	.get_background_effect = manager_handle_get_background_effect,
};

static void
manager_handle_resource_destroy(struct wl_resource *resource)
{
	wl_list_remove(wl_resource_get_link(resource));
}

static void
manager_bind(struct wl_client *wl_client, void *data, uint32_t version,
		uint32_t id)
{
	struct background_effect *manager = data;

	struct wl_resource *resource = wl_resource_create(wl_client,
		&ext_background_effect_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(wl_client);
		return;
	}

	wl_resource_set_implementation(resource, &manager_impl, manager,
		manager_handle_resource_destroy);
	wl_list_insert(&manager->resources, wl_resource_get_link(resource));

	ext_background_effect_manager_v1_send_capabilities(resource,
		manager->capabilities);
}

static void
handle_display_destroy(struct wl_listener *listener, void *data)
{
	struct background_effect *manager =
		wl_container_of(listener, manager, display_destroy);

	wl_global_destroy(manager->global);
	wl_list_remove(&manager->display_destroy.link);
	free(manager);
}

struct background_effect *
background_effect_create(struct wl_display *display, uint32_t capabilities)
{
	struct background_effect *manager = calloc(1, sizeof(*manager));
	if (!manager) {
		return NULL;
	}

	manager->global = wl_global_create(display,
		&ext_background_effect_manager_v1_interface,
		BACKGROUND_EFFECT_VERSION, manager, manager_bind);
	if (!manager->global) {
		free(manager);
		return NULL;
	}

	manager->capabilities = capabilities;
	wl_list_init(&manager->resources);

	manager->display_destroy.notify = handle_display_destroy;
	wl_display_add_destroy_listener(display, &manager->display_destroy);

	wlr_log(WLR_INFO, "ext-background-effect-v1: advertised with "
		"capabilities 0x%x", capabilities);
	return manager;
}

void
background_effect_reconfigure(void)
{
	if (server.scene) {
		wlr_scene_set_blur_data(server.scene, rc.blur.passes,
			rc.blur.radius, rc.blur.noise, rc.blur.brightness,
			rc.blur.contrast, rc.blur.saturation);
	}

	struct background_effect_surface *surface;
	wl_list_for_each(surface, &surfaces, link) {
		struct blur_node *blur_node;
		wl_list_for_each(blur_node, &surface->blur_nodes, link) {
			blur_apply_strength(blur_node->blur, &surface->current);
		}
	}

	/* The frame on screen may still show the previous parameters */
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		wlr_output_schedule_frame(output->wlr_output);
	}

	wlr_log(WLR_DEBUG, "ext-background-effect-v1: blur parameters: "
		"passes=%d radius=%d noise=%.3f brightness=%.2f contrast=%.2f "
		"saturation=%.2f strength=%.2f", rc.blur.passes, rc.blur.radius,
		rc.blur.noise, rc.blur.brightness, rc.blur.contrast,
		rc.blur.saturation, rc.blur.strength);
}

/*
 * Re-run blur_nodes_update() for every surface that has one. Needed when
 * something the client has no say in changes how the nodes must be built -
 * currently the output scale, which decides whether the SceneFX spill has
 * to be compensated (see blur_region_compensate()). Called on output
 * layout changes; cheap no-op when nothing changed.
 */
void
background_effect_refresh(void)
{
	struct background_effect_surface *surface;
	wl_list_for_each(surface, &surfaces, link) {
		blur_nodes_update(surface);
	}
}

static struct background_effect_surface *
get_internal_surface(struct wlr_surface *wlr_surface,
		const pixman_region32_t *region)
{
	struct background_effect_surface *surface =
		surface_from_wlr_surface(wlr_surface);
	if (!surface) {
		if (!region) {
			return NULL;
		}
		surface = calloc(1, sizeof(*surface));
		if (!surface) {
			return NULL;
		}
		if (!wlr_surface_synced_init(&surface->synced, wlr_surface,
				&surface_synced_impl, &surface->pending,
				&surface->current)) {
			free(surface);
			return NULL;
		}
		surface->wlr_surface = wlr_surface;
		wlr_addon_init(&surface->addon, &wlr_surface->addons, NULL,
			&surface_addon_impl);
		wl_list_init(&surface->blur_nodes);
		pixman_region32_init(&surface->applied);
		wl_list_insert(&surfaces, &surface->link);
	}
	return surface;
}

void
background_effect_set_internal_pending(struct wlr_surface *wlr_surface,
		const pixman_region32_t *region, float strength_scale, float liquid,
		int corner_radius)
{
	struct background_effect_surface *surface =
		get_internal_surface(wlr_surface, region);
	if (!surface) {
		return;
	}
	surface->automatic = false;
	surface->pending.strength_scale = strength_scale;
	surface->pending.liquid = liquid;
	surface->pending.corner_radius = corner_radius;
	if (region) {
		pixman_region32_copy(&surface->pending.blur_region, region);
	} else {
		pixman_region32_clear(&surface->pending.blur_region);
	}
}

void
background_effect_set_internal(struct wlr_surface *wlr_surface,
		const pixman_region32_t *region, float strength_scale, float liquid,
		int corner_radius)
{
	background_effect_set_internal_pending(wlr_surface, region,
		strength_scale, liquid, corner_radius);
	struct background_effect_surface *surface =
		surface_from_wlr_surface(wlr_surface);
	if (!surface) {
		return;
	}
	surface_synced_move_state(&surface->current, &surface->pending);
	blur_nodes_update(surface);
}

void
background_effect_set_automatic(struct wlr_surface *wlr_surface,
		const pixman_region32_t *region, int corner_radius)
{
	struct background_effect_surface *surface =
		surface_from_wlr_surface(wlr_surface);
	if (surface && !surface->automatic) {
		return;
	}
	if (!surface && !region) {
		return;
	}
	if (!surface) {
		surface = get_internal_surface(wlr_surface, region);
		if (!surface) {
			return;
		}
		surface->automatic = true;
	}
	surface->pending.strength_scale = 1.0f;
	surface->pending.liquid = 0.0f;
	surface->pending.corner_radius = corner_radius;
	if (region) {
		pixman_region32_copy(&surface->pending.blur_region, region);
	} else {
		pixman_region32_clear(&surface->pending.blur_region);
	}
	surface_synced_move_state(&surface->current, &surface->pending);
	blur_nodes_update(surface);
}
