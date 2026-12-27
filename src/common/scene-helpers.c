// SPDX-License-Identifier: GPL-2.0-only

#include "common/scene-helpers.h"
#include <assert.h>
#include <wlr/backend/session.h>
#include <wlr/render/color.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_output.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/util/log.h>
#include "color-filter.h"
#include "frame-stats.h"
#include "labwc.h"
#include "common/mem.h"
#include "magnifier.h"
#include "output.h"
#include "protocols/singularity-brightness.h"

struct wlr_surface *
lab_wlr_surface_from_node(struct wlr_scene_node *node)
{
	struct wlr_scene_buffer *buffer;
	struct wlr_scene_surface *scene_surface;

	if (node && node->type == WLR_SCENE_NODE_BUFFER) {
		buffer = wlr_scene_buffer_from_node(node);
		scene_surface = wlr_scene_surface_try_from_buffer(buffer);
		if (scene_surface) {
			return scene_surface->surface;
		}
	}
	return NULL;
}

struct wlr_scene_tree *
lab_wlr_scene_tree_create(struct wlr_scene_tree *parent)
{
	struct wlr_scene_tree *tree = wlr_scene_tree_create(parent);
	die_if_null(tree);
	return tree;
}

struct wlr_scene_rect *
lab_wlr_scene_rect_create(struct wlr_scene_tree *parent,
		int width, int height, const float color[static 4])
{
	struct wlr_scene_rect *rect =
		wlr_scene_rect_create(parent, width, height, color);
	die_if_null(rect);
	return rect;
}

struct wlr_scene_buffer *
lab_wlr_scene_buffer_create(struct wlr_scene_tree *parent,
		struct wlr_buffer *buffer)
{
	struct wlr_scene_buffer *scene_buffer =
		wlr_scene_buffer_create(parent, buffer);
	die_if_null(scene_buffer);
	return scene_buffer;
}

struct wlr_scene_node *
lab_wlr_scene_get_prev_node(struct wlr_scene_node *node)
{
	assert(node);
	struct wlr_scene_node *prev;
	prev = wl_container_of(node->link.prev, node, link);
	if (&prev->link == &node->parent->children) {
		return NULL;
	}
	return prev;
}

/*
 * This is a slightly modified copy of scene_output_damage(),
 * required to properly add the magnifier damage to scene_output
 * ->damage_ring and scene_output->pending_commit_damage.
 *
 * The only difference is code style and removal of wlr_output_schedule_frame().
 */
static void
scene_output_damage(struct wlr_scene_output *scene_output,
		const pixman_region32_t *damage)
{
	struct wlr_output *output = scene_output->output;

	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, damage, 0, 0, output->width, output->height);

	if (pixman_region32_not_empty(&clipped)) {
		wlr_damage_ring_add(&scene_output->damage_ring, &clipped);
		pixman_region32_union(&scene_output->WLR_PRIVATE.pending_commit_damage,
			&scene_output->WLR_PRIVATE.pending_commit_damage, &clipped);
	}

	pixman_region32_fini(&clipped);
}

void
lab_wlr_scene_output_damage_whole(struct wlr_scene_output *scene_output)
{
	pixman_region32_t region;
	pixman_region32_init_rect(&region, 0, 0,
		scene_output->output->width, scene_output->output->height);
	scene_output_damage(scene_output, &region);
	pixman_region32_fini(&region);
}

#define RENDER_FAILURE_LIMIT 180

static void
render_watchdog(bool ok)
{
	static int failures;
	if (ok || wlr_renderer_is_pixman(server.renderer)
			|| (server.session && !server.session->active)) {
		failures = 0;
		return;
	}
	if (++failures < RENDER_FAILURE_LIMIT || server.render_failed) {
		return;
	}
	wlr_log(WLR_ERROR, "GPU rendering failed for %d frames in a row, "
		"exiting so the session can fall back to software rendering",
		failures);
	server.render_failed = true;
	wl_display_terminate(server.wl_display);
}

/*
 * This is a copy of wlr_scene_output_commit()
 * as it doesn't use the pending state at all.
 */
bool
lab_wlr_scene_output_commit(struct wlr_scene_output *scene_output,
		struct wlr_output_state *state)
{
	assert(scene_output);
	assert(state);
	struct wlr_output *wlr_output = scene_output->output;
	struct output *output = wlr_output->data;
	bool wants_magnification = output_wants_magnification(output);

	/*
	 * FIXME: Regardless of wants_magnification, we are currently adding
	 * damages to next frame when magnifier is shown, which forces
	 * rendering on every output commit and overloads CPU.
	 * We also need to verify the necessity of wants_magnification.
	 */
	if (!wlr_scene_output_needs_frame(scene_output) && !wants_magnification) {
		return true;
	}

	int64_t frame_start = frame_stats_enabled() ? frame_stats_now() : 0;
	struct wlr_scene_output_state_options options = {0};
	if (!wlr_scene_output_build_state(scene_output, state, &options)) {
		wlr_log(WLR_ERROR, "Failed to build output state for %s",
			wlr_output->name);
		render_watchdog(false);
		return false;
	}

	if (state->tearing_page_flip) {
		if (!wlr_output_test_state(wlr_output, state)) {
			state->tearing_page_flip = false;
		}
	}

	struct wlr_box additional_damage = {0};
	if (state->buffer && magnifier_is_enabled()) {
		magnifier_draw(output, state->buffer, &additional_damage);
	}

	/*
	 * Without the magnifier the pixels outside of the part just drawn went
	 * through the filter in an earlier frame. The magnifier copies such
	 * pixels around, so with it every frame starts from scratch.
	 */
	if (state->buffer && magnifier_is_enabled()) {
		pixman_region32_t whole;
		pixman_region32_init_rect(&whole, 0, 0,
			state->buffer->width, state->buffer->height);
		if (color_filter_draw(output, state, &whole)) {
			additional_damage = (struct wlr_box){
				.width = state->buffer->width,
				.height = state->buffer->height,
			};
		}
		pixman_region32_fini(&whole);
	} else if (state->buffer) {
		color_filter_draw(output, state,
			&scene_output->WLR_PRIVATE.rendered_damage);
	}

	bool committed = wlr_output_commit_state(wlr_output, state);
	/*
	 * Handle case where the output state test for tearing succeeded,
	 * but actual commit failed. Retry without tearing.
	 */
	if (!committed && state->tearing_page_flip) {
		state->tearing_page_flip = false;
		committed = wlr_output_commit_state(wlr_output, state);
	}
	/*
	 * A backend without a gamma table passes the test and refuses the
	 * commit. The table has to leave the state, or every later frame fails.
	 */
	if (!committed && (state->committed & WLR_OUTPUT_STATE_COLOR_TRANSFORM)) {
		wlr_color_transform_unref(state->color_transform);
		state->color_transform = NULL;
		state->committed &= ~WLR_OUTPUT_STATE_COLOR_TRANSFORM;
		committed = wlr_output_commit_state(wlr_output, state);
		if (committed) {
			singularity_brightness_gamma_refused(output);
		}
	}
	if (committed) {
		if (state == &output->pending) {
			wlr_output_state_finish(&output->pending);
			wlr_output_state_init(&output->pending);
		}
	} else {
		wlr_log(WLR_INFO, "Failed to commit output %s",
			wlr_output->name);
		render_watchdog(false);
		return false;
	}
	render_watchdog(true);
	if (frame_start) {
		frame_stats_commit(wlr_output, frame_start);
	}

	if (!wlr_box_empty(&additional_damage)) {
		pixman_region32_t region;
		pixman_region32_init_rect(&region,
			additional_damage.x, additional_damage.y,
			additional_damage.width, additional_damage.height);
		scene_output_damage(scene_output, &region);
		pixman_region32_fini(&region);
	}

	return true;
}
