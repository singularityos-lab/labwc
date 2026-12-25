// SPDX-License-Identifier: GPL-2.0-only
/*
 * Atmosphere: the desktop as a 2.5D scene lit by its wallpaper.
 *
 * The wallpaper frame each output really shows (the background layer
 * surface, as cropped and scaled by its client) is analyzed into at most
 * four virtual lights. Windows get a visual elevation from their state;
 * their shadows are cast away from those lights and their outline catches
 * a thin rim of light on the sides that face them. Elevation is visual
 * only and never changes stacking, and nothing is drawn over the pixels
 * of a client: shadows fall outside the window and the rim lies just
 * outside its edge.
 */
#define _GNU_SOURCE
#include "atmosphere.h"
#include <assert.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <cairo.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "buffer.h"
#include "common/macros.h"
#include "common/mem.h"
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "motion.h"
#include "output.h"
#include "ssd.h"
#include "view.h"

#define DIRECTIONAL (ATMOSPHERE_MAX_LIGHTS * 2)
#define FADE_MS 350
#define ELEVATION_MS 160
#define DEBOUNCE_MS 120
#define MIN_INTERVAL_MS 1000

#define Z_INACTIVE 12.0
#define Z_ACTIVE 28.0
#define Z_DRAG 6.0
#define Z_SETTLED 3.0

/* How far a shadow leans away from its light, over the true projection */
#define SHADOW_THROW 1.8
/* How much of the light colour the rim keeps: a reflection is mostly white */
#define RIM_TINT 0.35

struct atmosphere_view {
	struct view *view;
	struct wlr_scene_tree *tree;
	struct wlr_scene_shadow *contact;
	struct wlr_scene_shadow *overhead;
	struct wlr_scene_shadow *directional[DIRECTIONAL];
	struct wlr_scene_shadow *glow[DIRECTIONAL];
	struct wlr_scene_shadow *rim;
	struct wl_event_source *measure;
	int measured_width;
	int measured_height;
	int client_radius;
	bool radius_known;
	int measure_pass;
	bool measure_armed;
	bool body_known;
	bool body_visible;
	struct border body;
	bool active;
	double z;
	double z_from;
	double z_to;
	int64_t start_ns;
	struct motion_ticker ticker;
	struct wl_list link;
};

struct atmosphere_output {
	struct output *output;
	struct wl_list link;

	struct atmosphere_environment from;
	struct atmosphere_environment to;
	bool has_environment;
	bool fading;
	int64_t fade_start_ns;

	struct wlr_surface *background;
	struct wlr_scene_tree *background_tree;
	struct wl_listener background_destroy;
	struct wl_event_source *debounce;
	int64_t last_analysis_ns;
	bool job_running;
	bool job_again;

	float weights[ATMOSPHERE_GRID * ATMOSPHERE_GRID];
	bool has_weights;
	struct wlr_scene_tree *diagnostics;
};

struct analysis_job {
	struct atmosphere_output *target;
	unsigned long generation;
	unsigned char *pixels;
	int width, height, stride;
	bool bgra;
	bool opaque;
	struct atmosphere_environment environment;
	float weights[ATMOSPHERE_GRID * ATMOSPHERE_GRID];
};

/* An effective light in layout coordinates, after crossfade */
struct placed_light {
	double x, y;
	double height;
	double spread;
	float color[3];
	double weight;
	double radius;
	double confidence;
};

static struct {
	bool initialized;
	bool enabled;
	bool diagnostics;
	struct wl_list views;
	struct wl_list outputs;
	struct motion_ticker fade_ticker;
	int pipe[2];
	struct wl_event_source *pipe_source;
	unsigned long generation;
	unsigned long version;
	struct wlr_scene_tree *diagnostics_tree;
} atmo;

static void apply_view(struct atmosphere_view *state);
static void refresh_output(struct atmosphere_output *out);
static void update_diagnostics(struct atmosphere_output *out);

static struct atmosphere_output *
output_state(struct output *output, bool create)
{
	struct atmosphere_output *out;
	wl_list_for_each(out, &atmo.outputs, link) {
		if (out->output == output) {
			return out;
		}
	}
	if (!create) {
		return NULL;
	}
	out = znew(*out);
	out->output = output;
	wl_list_init(&out->background_destroy.link);
	wl_list_insert(&atmo.outputs, &out->link);
	return out;
}

static bool
output_alive(struct atmosphere_output *candidate)
{
	struct atmosphere_output *out;
	wl_list_for_each(out, &atmo.outputs, link) {
		if (out == candidate) {
			return true;
		}
	}
	return false;
}

static void
neutral_environment(struct atmosphere_environment *env)
{
	memset(env, 0, sizeof(*env));
	env->lights[0] = (struct atmosphere_light) {
		.u = 0.5f,
		.v = 0.0f,
		.color = { 1.0f, 1.0f, 1.0f },
		.energy = 1.0f,
		.radius = 1.0f,
		.confidence = 0.0f,
	};
	env->count = 1;
	env->ambient[0] = env->ambient[1] = env->ambient[2] = 0.2f;
}

static double
fade_progress(struct atmosphere_output *out, int64_t now)
{
	if (!out->fading) {
		return 1.0;
	}
	if (!motion_enabled()) {
		return 1.0;
	}
	double t = (double)(now - out->fade_start_ns) / (FADE_MS * 1000000.0);
	if (t >= 1.0) {
		return 1.0;
	}
	return motion_ease(MOTION_CURVE_STANDARD, t < 0.0 ? 0.0 : t);
}

static int
placed_lights(struct atmosphere_output *out, struct placed_light *lights,
		float ambient[3])
{
	struct atmosphere_environment neutral;
	const struct atmosphere_environment *from = &out->from;
	const struct atmosphere_environment *to = &out->to;
	if (!out->has_environment) {
		neutral_environment(&neutral);
		from = to = &neutral;
	}
	double t = fade_progress(out, motion_now_ns());
	struct wlr_box box;
	wlr_output_layout_get_box(server.output_layout, out->output->wlr_output, &box);
	double diagonal = hypot(box.width, box.height);
	int count = 0;
	for (int pass = 0; pass < 2; pass++) {
		const struct atmosphere_environment *env = pass ? to : from;
		double share = pass ? t : 1.0 - t;
		if (share <= 0.001) {
			continue;
		}
		for (int i = 0; i < env->count && count < DIRECTIONAL; i++) {
			const struct atmosphere_light *light = &env->lights[i];
			struct placed_light *placed = &lights[count++];
			placed->x = box.x + light->u * box.width;
			placed->y = box.y + light->v * box.height;
			placed->height = 0.55 * diagonal;
			placed->spread = (0.35 + light->radius) * diagonal;
			placed->radius = light->radius;
			placed->confidence = light->confidence;
			placed->weight = share * light->energy;
			for (int c = 0; c < 3; c++) {
				placed->color[c] = light->color[c];
			}
		}
	}
	for (int c = 0; c < 3; c++) {
		ambient[c] = (1.0 - t) * from->ambient[c] + t * to->ambient[c];
	}
	return count;
}

static double
target_elevation(struct atmosphere_view *state)
{
	struct view *view = state->view;
	double z = state->active ? Z_ACTIVE : Z_INACTIVE;
	if (view->maximized == VIEW_AXIS_BOTH || view->tiled
			|| view->singularity_scrolling_tiled) {
		z = Z_SETTLED;
	}
	if (server.input_mode == LAB_INPUT_STATE_MOVE && server.grabbed_view == view) {
		z += Z_DRAG;
	}
	return z;
}

static void
handle_elevation_tick(struct motion_ticker *ticker, int64_t now)
{
	struct atmosphere_view *state = wl_container_of(ticker, state, ticker);
	double t = (double)(now - state->start_ns) / (ELEVATION_MS * 1000000.0);
	if (t >= 1.0 || !motion_enabled()) {
		state->z = state->z_to;
		motion_ticker_remove(ticker);
	} else {
		double eased = motion_ease(MOTION_CURVE_STANDARD, t < 0.0 ? 0.0 : t);
		state->z = state->z_from + (state->z_to - state->z_from) * eased;
	}
	apply_view(state);
}

static void
handle_fade_tick(struct motion_ticker *ticker, int64_t now)
{
	bool running = false;
	struct atmosphere_output *out;
	wl_list_for_each(out, &atmo.outputs, link) {
		if (!out->fading) {
			continue;
		}
		if (fade_progress(out, now) >= 1.0) {
			out->from = out->to;
			out->fading = false;
		} else {
			running = true;
		}
		refresh_output(out);
	}
	if (!running) {
		motion_ticker_remove(ticker);
	}
}

static struct wlr_scene_shadow *
create_shadow(struct wlr_scene_tree *tree)
{
	const float black[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	struct wlr_scene_shadow *shadow = wlr_scene_shadow_create(tree, 1, 1, 0, 1.0f, black);
	wlr_scene_node_set_enabled(&shadow->node, false);
	return shadow;
}

static struct atmosphere_view *
view_state(struct view *view)
{
	if (view->atmosphere) {
		return view->atmosphere;
	}
	if (!view->scene_tree) {
		return NULL;
	}
	struct atmosphere_view *state = znew(*state);
	state->view = view;
	state->tree = lab_wlr_scene_tree_create(view->scene_tree);
	wlr_scene_node_lower_to_bottom(&state->tree->node);
	for (int i = DIRECTIONAL - 1; i >= 0; i--) {
		state->glow[i] = create_shadow(state->tree);
	}
	for (int i = DIRECTIONAL - 1; i >= 0; i--) {
		state->directional[i] = create_shadow(state->tree);
	}
	state->overhead = create_shadow(state->tree);
	state->contact = create_shadow(state->tree);
	state->rim = create_shadow(state->tree);
	state->active = server.active_view == view;
	state->z = state->z_from = state->z_to = target_elevation(state);
	state->ticker.tick = handle_elevation_tick;
	wl_list_init(&state->ticker.link);
	wl_list_insert(&atmo.views, &state->link);
	view->atmosphere = state;
	return state;
}

static bool measures_body(struct view *view);

static bool
view_shape(struct view *view, struct wlr_box *shape, int *radius)
{
	struct border margin = ssd_get_margin(view->ssd);
	bool square = view->maximized == VIEW_AXIS_BOTH || view->tiled
		|| view->singularity_scrolling_tiled;
	if (margin.top || margin.left || margin.right || margin.bottom) {
		*shape = (struct wlr_box) {
			.x = -margin.left,
			.y = -margin.top,
			.width = view->current.width + margin.left + margin.right,
			.height = view->current.height + margin.top + margin.bottom,
		};
		*radius = square ? 0 : rc.corner_radius;
	} else {
		struct atmosphere_view *state = view->atmosphere;
		bool measured = state && state->measure && measures_body(view);
		if (measured && (!state->body_known || !state->body_visible)) {
			return false;
		}
		struct border inset = measured ? state->body : (struct border){0};
		*shape = (struct wlr_box) {
			.x = inset.left,
			.y = inset.top,
			.width = view->current.width - inset.left - inset.right,
			.height = view->current.height - inset.top - inset.bottom,
		};
		*radius = atmosphere_view_corner_radius(view);
	}
	return shape->width > 0 && shape->height > 0;
}

static void
place_layer(struct wlr_scene_shadow *shadow, const struct wlr_box *shape, int radius,
		double offset_x, double offset_y, double sigma, const float rgb[3], double alpha)
{
	if (alpha <= 0.002) {
		wlr_scene_node_set_enabled(&shadow->node, false);
		return;
	}
	int s = (int)ceil(sigma);
	int ox = (int)lround(offset_x);
	int oy = (int)lround(offset_y);
	wlr_scene_node_set_position(&shadow->node, shape->x + ox - s, shape->y + oy - s);
	wlr_scene_shadow_set_size(shadow, shape->width + 2 * s, shape->height + 2 * s);
	wlr_scene_shadow_set_blur_sigma(shadow, s);
	wlr_scene_shadow_set_corner_radius(shadow, radius);
	const float color[4] = { rgb[0], rgb[1], rgb[2], (float)fmin(alpha, 0.9) };
	wlr_scene_shadow_set_color(shadow, color);
	struct clipped_region cut = {
		.area = {
			.x = s - ox,
			.y = s - oy,
			.width = shape->width,
			.height = shape->height,
		},
		.corners = corner_radii_all(radius),
	};
	wlr_scene_shadow_set_clipped_region(shadow, cut);
	wlr_scene_node_set_enabled(&shadow->node, true);
}

static void
place_shadow(struct wlr_scene_shadow *shadow, const struct wlr_box *shape, int radius,
		double offset_x, double offset_y, double sigma, double alpha)
{
	static const float black[3] = { 0.0f, 0.0f, 0.0f };
	place_layer(shadow, shape, radius, offset_x, offset_y, sigma, black, alpha);
}

/*
 * How much of the halo around frame falls on the wallpaper, from one when no
 * other window lies below it to zero. A halo over another window would read
 * as a pale shadow, so it fades out well before it is fully covered.
 */
static double
wallpaper_behind(struct view *view, const struct wlr_box *frame, double reach)
{
	struct wlr_box halo = {
		.x = frame->x - (int)reach,
		.y = frame->y - (int)reach,
		.width = frame->width + 2 * (int)reach,
		.height = frame->height + 2 * (int)reach,
	};
	double ring = (double)halo.width * halo.height
		- (double)frame->width * frame->height;
	double covered = 0.0;
	bool below = false;
	struct view *other;
	wl_list_for_each(other, &server.views, link) {
		if (other == view) {
			below = true;
			continue;
		}
		if (!below || !other->mapped || other->minimized
				|| other->workspace != view->workspace) {
			continue;
		}
		struct wlr_box part, hidden;
		if (!wlr_box_intersection(&part, &halo, &other->current)) {
			continue;
		}
		covered += (double)part.width * part.height;
		if (wlr_box_intersection(&hidden, frame, &other->current)) {
			covered -= (double)hidden.width * hidden.height;
		}
	}
	return ring > 0.0 ? fmax(1.0 - 4.0 * covered / ring, 0.0) : 0.0;
}

/*
 * The wallpaper behind the window catches its light: a soft halo in the
 * light colour, pushed toward the source and stronger the closer the window
 * sits to it. It stays outside the window shape.
 */
static void
place_glow(struct wlr_scene_shadow *glow, const struct wlr_box *shape, int radius,
		const struct wlr_box *frame, const struct placed_light *light, double z,
		double strength)
{
	double nx = fmax(frame->x, fmin(light->x, frame->x + frame->width));
	double ny = fmax(frame->y, fmin(light->y, frame->y + frame->height));
	double dx = light->x - nx;
	double dy = light->y - ny;
	double distance = hypot(dx, dy);
	double proximity = exp(-(distance * distance)
		/ (2.0 * light->spread * light->spread));
	double alpha = strength * 0.22 * proximity * light->confidence
		* fmin(light->weight, 1.0);
	double cx = frame->x + frame->width / 2.0;
	double cy = frame->y + frame->height / 2.0;
	double toward_x = light->x - cx;
	double toward_y = light->y - cy;
	double length = hypot(toward_x, toward_y);
	double push = fmin(0.35 * z, length);
	double offset_x = length > 1.0 ? toward_x / length * push : 0.0;
	double offset_y = length > 1.0 ? toward_y / length * push : 0.0;
	float peak = fmaxf(light->color[0], fmaxf(light->color[1], light->color[2]));
	float rgb[3];
	for (int c = 0; c < 3; c++) {
		rgb[c] = powf(fminf(light->color[c] / fmaxf(peak, 1e-4f), 1.0f), 1.0f / 2.2f);
	}
	place_layer(glow, shape, radius, offset_x, offset_y, 10.0 + 1.2 * z, rgb, alpha);
}

static void
apply_view(struct atmosphere_view *state)
{
	struct view *view = state->view;
	bool visible = atmo.enabled && view->mapped && !view->minimized && !view->fullscreen
		&& view->scene_tree && output_is_usable(view->output);
	struct wlr_box shape = {0};
	int radius = 0;
	if (visible) {
		visible = view_shape(view, &shape, &radius);
	}
	wlr_scene_node_set_enabled(&state->tree->node, visible);
	if (!visible) {
		return;
	}
	wlr_scene_node_lower_to_bottom(&state->tree->node);

	struct atmosphere_output *out = output_state(view->output, true);
	struct placed_light lights[DIRECTIONAL];
	float ambient[3];
	int count = placed_lights(out, lights, ambient);
	double strength = rc.atmosphere.strength;
	double z = state->z;

	double cx = view->current.x + shape.x + shape.width / 2.0;
	double cy = view->current.y + shape.y + shape.height / 2.0;

	double confidence = 0.0;
	double weight_sum = 0.0;
	for (int i = 0; i < count; i++) {
		confidence += lights[i].confidence * lights[i].weight;
		weight_sum += lights[i].weight;
	}
	confidence = weight_sum > 0.0 ? confidence / weight_sum : 0.0;

	place_shadow(state->contact, &shape, radius, 0.0, 1.0, 1.5 + 0.05 * z,
		strength * 0.30 * fmax(1.0 - z / 80.0, 0.4));
	place_shadow(state->overhead, &shape, radius, 0.0, 0.3 * z, 6.0 + 0.75 * z,
		strength * (0.22 + 0.12 * (1.0 - confidence)));

	struct wlr_scene_atmosphere_light rim_lights[WLR_SCENE_ATMOSPHERE_LIGHTS];
	int rim_count = 0;
	double wallpaper = 0.0;
	for (int i = 0; i < DIRECTIONAL; i++) {
		if (i >= count) {
			wlr_scene_node_set_enabled(&state->directional[i]->node, false);
			wlr_scene_node_set_enabled(&state->glow[i]->node, false);
			continue;
		}
		const struct placed_light *light = &lights[i];
		struct wlr_box frame = {
			view->current.x + shape.x, view->current.y + shape.y,
			shape.width, shape.height,
		};
		if (i == 0) {
			wallpaper = wallpaper_behind(view, &frame, 10.0 + 1.2 * z);
		}
		place_glow(state->glow[i], &shape, radius, &frame, light, z,
			strength * wallpaper);
		double lx = light->x - cx;
		double ly = light->y - cy;
		double lz = fmax(light->height - z, 1.0);
		double offset_x = -lx / lz * z * SHADOW_THROW;
		double offset_y = -ly / lz * z * SHADOW_THROW;
		double length = hypot(offset_x, offset_y);
		double limit = 1.1 * z;
		if (length > limit) {
			offset_x *= limit / length;
			offset_y *= limit / length;
		}
		double sigma = fmin(fmax(4.0 + z * (0.45 + 1.2 * light->radius), 4.0), 40.0);
		double share = light->weight * (0.35 + 0.65 * light->confidence);
		place_shadow(state->directional[i], &shape, radius, offset_x, offset_y,
			sigma, strength * 0.55 * share);

		if (rim_count < WLR_SCENE_ATMOSPHERE_LIGHTS) {
			struct wlr_scene_atmosphere_light *rim = &rim_lights[rim_count++];
			rim->x = light->x;
			rim->y = light->y;
			rim->z = lz;
			rim->radius = light->spread;
			float peak = fmaxf(light->color[0],
				fmaxf(light->color[1], light->color[2]));
			for (int c = 0; c < 3; c++) {
				double tint = light->color[c] / fmaxf(peak, 1e-4f);
				rim->color[c] = (1.0 - RIM_TINT + RIM_TINT * tint)
					* share * strength;
			}
		}
	}

	double rim_width = rc.atmosphere.rim_width;
	if (rim_width <= 0.0) {
		wlr_scene_node_set_enabled(&state->rim->node, false);
		return;
	}
	int w = (int)ceil(rim_width) + 1;
	double ambient_luma = fmax(0.2126 * ambient[0] + 0.7152 * ambient[1]
		+ 0.0722 * ambient[2], 1e-4);
	float rim_ambient[3];
	for (int c = 0; c < 3; c++) {
		rim_ambient[c] = fmin(ambient[c] / ambient_luma, 2.0) * 0.06 * strength;
	}
	wlr_scene_node_set_position(&state->rim->node, shape.x - w, shape.y - w);
	wlr_scene_shadow_set_size(state->rim, shape.width + 2 * w, shape.height + 2 * w);
	wlr_scene_shadow_set_corner_radius(state->rim, radius);
	struct wlr_box rim_shape = { w, w, shape.width, shape.height };
	struct wlr_scene_atmosphere_light layout_lights[WLR_SCENE_ATMOSPHERE_LIGHTS];
	for (int i = 0; i < rim_count; i++) {
		layout_lights[i] = rim_lights[i];
	}
	wlr_scene_shadow_set_rim(state->rim, &rim_shape, rim_width, rim_ambient,
		layout_lights, rim_count);
	wlr_scene_node_set_enabled(&state->rim->node, true);
}

static void
refresh_output(struct atmosphere_output *out)
{
	struct atmosphere_view *state;
	wl_list_for_each(state, &atmo.views, link) {
		if (state->view->output == out->output) {
			apply_view(state);
		}
	}
	update_diagnostics(out);
}

static void
refresh_all(void)
{
	struct atmosphere_view *state;
	wl_list_for_each(state, &atmo.views, link) {
		apply_view(state);
	}
	struct atmosphere_output *out;
	wl_list_for_each(out, &atmo.outputs, link) {
		update_diagnostics(out);
	}
}

/* The windows whose halo may now fall on view, or no longer does */
static void
refresh_neighbours(struct view *view)
{
	struct atmosphere_view *state;
	wl_list_for_each(state, &atmo.views, link) {
		if (state->view != view && state->view->mapped
				&& state->view->output == view->output
				&& state->view->workspace == view->workspace) {
			apply_view(state);
		}
	}
}

void
atmosphere_view_update(struct view *view)
{
	if (!atmo.initialized) {
		return;
	}
	struct atmosphere_view *state = view_state(view);
	if (!state) {
		return;
	}
	state->active = server.active_view == view;
	double target = target_elevation(state);
	if (target != state->z_to) {
		state->z_from = state->z;
		state->z_to = target;
		state->start_ns = motion_now_ns();
		if (motion_enabled() && view->mapped) {
			motion_ticker_add(&state->ticker);
		} else {
			state->z = target;
		}
	}
	apply_view(state);
	refresh_neighbours(view);
}

void
atmosphere_view_set_active(struct view *view, bool active)
{
	if (!atmo.initialized) {
		return;
	}
	struct atmosphere_view *state = view_state(view);
	if (!state) {
		return;
	}
	state->active = active;
	double target = target_elevation(state);
	if (target != state->z_to) {
		state->z_from = state->z;
		state->z_to = target;
		state->start_ns = motion_now_ns();
		if (motion_enabled() && view->mapped) {
			motion_ticker_add(&state->ticker);
		} else {
			state->z = target;
		}
	}
	apply_view(state);
	refresh_neighbours(view);
}

void
atmosphere_view_destroy(struct view *view)
{
	struct atmosphere_view *state = view->atmosphere;
	if (!state) {
		return;
	}
	motion_ticker_remove(&state->ticker);
	wl_list_remove(&state->link);
	if (state->measure) {
		wl_event_source_remove(state->measure);
	}
	if (view->scene_tree) {
		wlr_scene_node_destroy(&state->tree->node);
	}
	view->atmosphere = NULL;
	free(state);
}

bool
atmosphere_clips_view(struct view *view)
{
	if (!atmo.initialized || !atmo.enabled || view->fullscreen
			|| view->type != LAB_XDG_SHELL_VIEW || !view->surface) {
		return false;
	}
	struct border margin = ssd_get_margin(view->ssd);
	if (margin.top || margin.left || margin.right || margin.bottom) {
		return false;
	}
	struct wlr_xdg_surface *xdg = xdg_surface_from_view(view);
	struct wlr_box geometry = xdg->geometry;
	if (wlr_box_empty(&geometry)) {
		return false;
	}
	return geometry.x > 0 || geometry.y > 0
		|| geometry.width < view->surface->current.width
		|| geometry.height < view->surface->current.height;
}

int
atmosphere_view_corner_radius(struct view *view)
{
	if (view->atmosphere && view->atmosphere->radius_known) {
		return view->atmosphere->client_radius;
	}
	bool square = view->maximized == VIEW_AXIS_BOTH || view->tiled
		|| view->singularity_scrolling_tiled;
	return square ? 0 : rc.blur.window_radius;
}

/*
 * A client-side decorated window rounds its own corners, and only the
 * client knows the radius. Read it back from the alpha of the top-left
 * corner of the window geometry: the 50% coverage contour crosses the
 * diagonal at r * (1 - 1/sqrt(2)) from the corner.
 */
#define CORNER_PROBE 48

static bool
measure_client_radius(struct view *view, struct border inset, int *radius)
{
	struct wlr_surface *surface = view->surface;
	struct wlr_xdg_surface *xdg = xdg_surface_from_view(view);
	if (!surface || !xdg || surface->current.transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		return false;
	}
	struct wlr_texture *texture = wlr_surface_get_texture(surface);
	if (!texture) {
		return false;
	}
	int scale = surface->current.scale > 0 ? surface->current.scale : 1;
	struct wlr_box geometry = xdg->geometry;
	geometry.x += inset.left;
	geometry.y += inset.top;
	geometry.width -= inset.left + inset.right;
	geometry.height -= inset.top + inset.bottom;
	int size = CORNER_PROBE;
	size = MIN(size, geometry.width * scale / 2);
	size = MIN(size, geometry.height * scale / 2);
	struct wlr_box probe = {
		.x = geometry.x * scale,
		.y = geometry.y * scale,
		.width = size,
		.height = size,
	};
	if (size < 2 || probe.x + size > (int)texture->width
			|| probe.y + size > (int)texture->height) {
		return false;
	}
	uint32_t format = wlr_texture_preferred_read_format(texture);
	if (format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_XBGR8888) {
		*radius = 0;
		return true;
	}
	if (format != DRM_FORMAT_ARGB8888) {
		format = DRM_FORMAT_ABGR8888;
	}
	uint8_t pixels[CORNER_PROBE * CORNER_PROBE * 4];
	bool read = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options) {
		.data = pixels,
		.format = format,
		.stride = size * 4,
		.src_box = probe,
	});
	if (!read) {
		return false;
	}
	double previous = 0.0;
	for (int t = 0; t < size; t++) {
		double alpha = pixels[(t * size + t) * 4 + 3] / 255.0;
		if (alpha < 0.5) {
			previous = alpha;
			continue;
		}
		if (t == 0) {
			*radius = 0;
			return true;
		}
		double crossing = t - 0.5 + (0.5 - previous) / fmax(alpha - previous, 1e-3);
		double pixels_radius = crossing / (1.0 - M_SQRT1_2);
		*radius = (int)lround(pixels_radius / scale);
		return true;
	}
	return false;
}

/*
 * A window without decorations may leave a transparent margin around the
 * card it paints, or paint nothing at all. The geometry covers the margin
 * too, so the alpha along the middle of each side tells where the card
 * starts. The threshold follows the alpha of the card, which is
 * translucent when the client asks for a background effect.
 */
#define BODY_PROBE 96

static bool
measures_body(struct view *view)
{
	if (view->type != LAB_XDG_SHELL_VIEW || !view->surface) {
		return false;
	}
	struct border margin = ssd_get_margin(view->ssd);
	return !margin.top && !margin.left && !margin.right && !margin.bottom
		&& !atmosphere_clips_view(view);
}

static int
card_start(const uint8_t *alpha, int count)
{
	int peak = 0;
	for (int i = 0; i < count; i++) {
		peak = MAX(peak, alpha[i]);
	}
	if (peak < 26) {
		return -1;
	}
	for (int i = 0; i < count; i++) {
		if (alpha[i] * 2 >= peak) {
			return i;
		}
	}
	return -1;
}

static bool
measure_body(struct view *view, struct border *body, bool *visible)
{
	struct wlr_surface *surface = view->surface;
	*body = (struct border){0};
	*visible = true;
	if (surface->current.transform != WL_OUTPUT_TRANSFORM_NORMAL) {
		return true;
	}
	struct wlr_texture *texture = wlr_surface_get_texture(surface);
	if (!texture) {
		return false;
	}
	uint32_t format = wlr_texture_preferred_read_format(texture);
	if (format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_XBGR8888) {
		return true;
	}
	if (format != DRM_FORMAT_ARGB8888) {
		format = DRM_FORMAT_ABGR8888;
	}
	if (surface->current.width < 1 || surface->current.height < 1) {
		return false;
	}
	double scale_x = (double)texture->width / surface->current.width;
	double scale_y = (double)texture->height / surface->current.height;
	int across = MIN(BODY_PROBE, (int)texture->width / 2);
	int down = MIN(BODY_PROBE, (int)texture->height / 2);
	if (across < 1 || down < 1) {
		return true;
	}
	int middle_x = texture->width / 2;
	int middle_y = texture->height / 2;
	const struct wlr_box strips[4] = {
		{ 0, middle_y, across, 1 },
		{ (int)texture->width - across, middle_y, across, 1 },
		{ middle_x, 0, 1, down },
		{ middle_x, (int)texture->height - down, 1, down },
	};
	int starts[4];
	for (int side = 0; side < 4; side++) {
		uint8_t pixels[BODY_PROBE * 4];
		uint8_t alpha[BODY_PROBE];
		int count = side < 2 ? across : down;
		bool read = wlr_texture_read_pixels(texture,
			&(struct wlr_texture_read_pixels_options) {
				.data = pixels,
				.format = format,
				.stride = strips[side].width * 4,
				.src_box = strips[side],
			});
		if (!read) {
			return true;
		}
		for (int i = 0; i < count; i++) {
			int from = side % 2 ? count - 1 - i : i;
			alpha[i] = pixels[from * 4 + 3];
		}
		starts[side] = card_start(alpha, count);
	}
	if (starts[0] < 0 || starts[1] < 0 || starts[2] < 0 || starts[3] < 0) {
		*visible = !wl_list_empty(&surface->current.subsurfaces_above)
			|| !wl_list_empty(&surface->current.subsurfaces_below);
		return true;
	}
	body->left = (int)lround(starts[0] / scale_x);
	body->right = (int)lround(starts[1] / scale_x);
	body->top = (int)lround(starts[2] / scale_y);
	body->bottom = (int)lround(starts[3] / scale_y);
	return true;
}

/* A card may still be sliding in at the first look, so look again. */
static const int measure_delays[] = { 60, 400, 900 };

static void
measure_next(struct atmosphere_view *state)
{
	if (state->measure_pass + 1 >= (int)ARRAY_SIZE(measure_delays)) {
		return;
	}
	state->measure_pass++;
	state->measure_armed = true;
	wl_event_source_timer_update(state->measure, measure_delays[state->measure_pass]);
}

static int
handle_body(struct atmosphere_view *state)
{
	struct view *view = state->view;
	struct border body;
	bool visible;
	if (!measure_body(view, &body, &visible)) {
		measure_next(state);
		return 0;
	}
	int radius = 0;
	bool inset = body.left || body.top || body.right || body.bottom;
	bool rounded = visible && inset && measure_client_radius(view, body, &radius);
	bool changed = !state->body_known || state->body_visible != visible
		|| memcmp(&state->body, &body, sizeof(body))
		|| state->radius_known != rounded || state->client_radius != radius;
	state->body = body;
	state->body_visible = visible;
	state->body_known = true;
	state->radius_known = rounded;
	state->client_radius = radius;
	if (changed) {
		wlr_log(WLR_INFO, "atmosphere: %s body inset %d %d %d %d radius %d%s",
			view->app_id ? view->app_id : "window", body.left, body.top,
			body.right, body.bottom, radius, visible ? "" : " transparent");
		apply_view(state);
	}
	measure_next(state);
	return 0;
}

static int
handle_measure(void *data)
{
	struct atmosphere_view *state = data;
	struct view *view = state->view;
	int radius;
	state->measure_armed = false;
	if (!view->mapped) {
		return 0;
	}
	if (measures_body(view)) {
		return handle_body(state);
	}
	if (!measure_client_radius(view, (struct border){0}, &radius)) {
		return 0;
	}
	bool changed = !state->radius_known || state->client_radius != radius;
	state->client_radius = radius;
	state->radius_known = true;
	if (changed) {
		wlr_log(WLR_INFO, "atmosphere: %s corner radius %d",
			view->app_id ? view->app_id : "window", radius);
		view_update_scrolling_clip(view);
		apply_view(state);
	}
	return 0;
}

void
atmosphere_view_commit(struct view *view)
{
	bool body = atmo.initialized && atmo.enabled && !view->fullscreen && measures_body(view);
	if (!atmo.initialized || (!body && !atmosphere_clips_view(view))) {
		return;
	}
	struct atmosphere_view *state = view_state(view);
	if (!state || !(view->surface->current.committed & WLR_SURFACE_STATE_BUFFER)) {
		return;
	}
	struct wlr_box geometry = xdg_surface_from_view(view)->geometry;
	if (body) {
		geometry.width = view->surface->current.width;
		geometry.height = view->surface->current.height;
	}
	bool same = geometry.width == state->measured_width
		&& geometry.height == state->measured_height;
	bool settled = body ? state->body_known || state->measure_armed : state->radius_known;
	if (same && settled) {
		return;
	}
	state->measured_width = geometry.width;
	state->measured_height = geometry.height;
	state->measure_pass = 0;
	if (!state->measure) {
		state->measure = wl_event_loop_add_timer(server.wl_event_loop,
			handle_measure, state);
	}
	state->measure_armed = true;
	wl_event_source_timer_update(state->measure, measure_delays[0]);
}

/* Analysis: readback on the main thread, the rest on a worker */

static void *
analysis_worker(void *data)
{
	struct analysis_job *job = data;
	if (job->opaque) {
		size_t bytes = (size_t)job->stride * job->height;
		for (size_t i = 3; i < bytes; i += 4) {
			job->pixels[i] = 255;
		}
	}
	atmosphere_analyze(job->pixels, job->width, job->height, job->stride, job->bgra,
		&job->environment, job->weights, NULL);
	free(job->pixels);
	job->pixels = NULL;
	ssize_t written = write(atmo.pipe[1], &job, sizeof(job));
	if (written != sizeof(job)) {
		free(job);
	}
	return NULL;
}

static bool
environment_close(const struct atmosphere_environment *a,
		const struct atmosphere_environment *b)
{
	if (a->count != b->count) {
		return false;
	}
	for (int i = 0; i < a->count; i++) {
		const struct atmosphere_light *x = &a->lights[i];
		const struct atmosphere_light *y = &b->lights[i];
		if (fabsf(x->u - y->u) > 0.01f || fabsf(x->v - y->v) > 0.01f
				|| fabsf(x->energy - y->energy) > 0.02f
				|| fabsf(x->color[0] - y->color[0]) > 0.02f
				|| fabsf(x->color[2] - y->color[2]) > 0.02f) {
			return false;
		}
	}
	return true;
}

static void start_analysis(struct atmosphere_output *out);

static int
handle_job_done(int fd, uint32_t mask, void *data)
{
	struct analysis_job *job;
	while (read(fd, &job, sizeof(job)) == sizeof(job)) {
		struct atmosphere_output *out = job->target;
		if (!output_alive(out) || job->generation != atmo.generation) {
			free(job);
			continue;
		}
		out->job_running = false;
		memcpy(out->weights, job->weights, sizeof(out->weights));
		out->has_weights = true;
		bool changed = !out->has_environment
			|| !environment_close(&out->to, &job->environment);
		if (changed) {
			job->environment.version = ++atmo.version;
		}
		if (!out->has_environment) {
			out->from = out->to = job->environment;
			out->has_environment = true;
			out->fading = false;
		} else if (changed) {
			struct placed_light unused[DIRECTIONAL];
			float ambient[3];
			placed_lights(out, unused, ambient);
			if (out->fading && fade_progress(out, motion_now_ns()) < 0.5) {
				out->to = job->environment;
			} else {
				out->from = out->to;
				out->to = job->environment;
			}
			out->fading = true;
			out->fade_start_ns = motion_now_ns();
			motion_ticker_add(&atmo.fade_ticker);
		}
		struct atmosphere_light *main = &job->environment.lights[0];
		wlr_log(changed ? WLR_INFO : WLR_DEBUG, "atmosphere: %s: %d lights, main at %.2f,%.2f energy %.2f "
			"confidence %.2f", out->output->wlr_output->name,
			job->environment.count, main->u, main->v, main->energy,
			main->confidence);
		free(job);
		if (changed) {
			refresh_output(out);
		}
		if (out->job_again) {
			out->job_again = false;
			start_analysis(out);
		}
	}
	return 0;
}

static void
start_analysis(struct atmosphere_output *out)
{
	if (out->job_running) {
		out->job_again = true;
		return;
	}
	if (!out->background) {
		return;
	}
	struct wlr_texture *texture = wlr_surface_get_texture(out->background);
	if (!texture) {
		return;
	}
	uint32_t format = wlr_texture_preferred_read_format(texture);
	bool bgra = true;
	bool opaque = false;
	switch (format) {
	case DRM_FORMAT_ARGB8888:
		break;
	case DRM_FORMAT_XRGB8888:
		opaque = true;
		break;
	case DRM_FORMAT_XBGR8888:
		opaque = true;
		bgra = false;
		break;
	default:
		format = DRM_FORMAT_ABGR8888;
		bgra = false;
		break;
	}
	struct analysis_job *job = znew(*job);
	job->target = out;
	job->generation = atmo.generation;
	job->width = texture->width;
	job->height = texture->height;
	job->stride = texture->width * 4;
	job->bgra = bgra;
	job->opaque = opaque;
	job->pixels = malloc((size_t)job->stride * job->height);
	if (!job->pixels) {
		free(job);
		return;
	}
	bool read = wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options) {
		.data = job->pixels,
		.format = format,
		.stride = job->stride,
	});
	if (!read) {
		wlr_log(WLR_ERROR, "atmosphere: cannot read the wallpaper of %s",
			out->output->wlr_output->name);
		free(job->pixels);
		free(job);
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, analysis_worker, job) != 0) {
		free(job->pixels);
		free(job);
		return;
	}
	pthread_detach(thread);
	out->job_running = true;
	out->last_analysis_ns = motion_now_ns();
}

static int
handle_debounce(void *data)
{
	struct atmosphere_output *out = data;
	int64_t since = (motion_now_ns() - out->last_analysis_ns) / 1000000;
	if (out->last_analysis_ns && since < MIN_INTERVAL_MS) {
		wl_event_source_timer_update(out->debounce, MIN_INTERVAL_MS - (int)since);
		return 0;
	}
	start_analysis(out);
	return 0;
}

static void
handle_background_destroy(struct wl_listener *listener, void *data)
{
	struct atmosphere_output *out = wl_container_of(listener, out, background_destroy);
	wl_list_remove(&out->background_destroy.link);
	wl_list_init(&out->background_destroy.link);
	out->background = NULL;
	out->background_tree = NULL;
}

void
atmosphere_background_commit(struct output *output, struct wlr_surface *surface,
		struct wlr_scene_tree *tree)
{
	if (!atmo.initialized || !output || !surface->mapped) {
		return;
	}
	bool new_buffer = surface->current.committed & WLR_SURFACE_STATE_BUFFER;
	struct atmosphere_output *out = output_state(output, true);
	if (out->background != surface) {
		wl_list_remove(&out->background_destroy.link);
		out->background = surface;
		out->background_destroy.notify = handle_background_destroy;
		wl_signal_add(&surface->events.destroy, &out->background_destroy);
		new_buffer = true;
	}
	out->background_tree = tree;
	if (!new_buffer) {
		return;
	}
	if (!out->debounce) {
		out->debounce = wl_event_loop_add_timer(server.wl_event_loop,
			handle_debounce, out);
	}
	wl_event_source_timer_update(out->debounce, DEBOUNCE_MS);
}

void
atmosphere_background_unmap(struct output *output, struct wlr_surface *surface)
{
	struct atmosphere_output *out = output ? output_state(output, false) : NULL;
	if (!out || out->background != surface) {
		return;
	}
	wl_list_remove(&out->background_destroy.link);
	wl_list_init(&out->background_destroy.link);
	out->background = NULL;
	out->background_tree = NULL;
}

void
atmosphere_output_destroy(struct output *output)
{
	struct atmosphere_output *out = output_state(output, false);
	if (!out) {
		return;
	}
	wl_list_remove(&out->background_destroy.link);
	if (out->debounce) {
		wl_event_source_remove(out->debounce);
	}
	if (out->diagnostics) {
		wlr_scene_node_destroy(&out->diagnostics->node);
	}
	wl_list_remove(&out->link);
	free(out);
}

bool
atmosphere_output_environment(struct output *output,
		struct atmosphere_environment *environment)
{
	struct atmosphere_output *out = output_state(output, false);
	if (!out || !out->has_environment) {
		return false;
	}
	*environment = fade_progress(out, motion_now_ns()) >= 0.5 ? out->to : out->from;
	return true;
}

/* Diagnostics: weight heatmap, light positions and spreads per output */

static void
update_diagnostics(struct atmosphere_output *out)
{
	if (out->diagnostics) {
		wlr_scene_node_destroy(&out->diagnostics->node);
		out->diagnostics = NULL;
	}
	if (!atmo.diagnostics || !atmo.enabled || !output_is_usable(out->output)) {
		return;
	}
	struct wlr_box box;
	wlr_output_layout_get_box(server.output_layout, out->output->wlr_output, &box);
	out->diagnostics = lab_wlr_scene_tree_create(atmo.diagnostics_tree);
	wlr_scene_node_set_position(&out->diagnostics->node, box.x, box.y);
	wlr_scene_node_raise_to_top(&atmo.diagnostics_tree->node);

	if (out->has_weights) {
		float peak = 0.0f;
		for (int i = 0; i < ATMOSPHERE_GRID * ATMOSPHERE_GRID; i++) {
			peak = fmaxf(peak, out->weights[i]);
		}
		struct lab_data_buffer *heat = buffer_create_cairo(ATMOSPHERE_GRID,
			ATMOSPHERE_GRID, 1.0f);
		if (heat && peak > 0.0f) {
			cairo_surface_flush(heat->surface);
			unsigned char *data = cairo_image_surface_get_data(heat->surface);
			int stride = cairo_image_surface_get_stride(heat->surface);
			for (int y = 0; y < ATMOSPHERE_GRID; y++) {
				uint32_t *row = (uint32_t *)(data + (size_t)y * stride);
				for (int x = 0; x < ATMOSPHERE_GRID; x++) {
					float v = out->weights[y * ATMOSPHERE_GRID + x] / peak;
					uint32_t a = (uint32_t)(v * 170.0f);
					uint32_t r = a;
					uint32_t g = (uint32_t)(a * 0.35f);
					row[x] = a << 24 | r << 16 | g << 8;
				}
			}
			cairo_surface_mark_dirty(heat->surface);
			struct wlr_scene_buffer *node = wlr_scene_buffer_create(out->diagnostics,
				&heat->base);
			wlr_scene_buffer_set_dest_size(node, box.width, box.height);
		}
		if (heat) {
			wlr_buffer_drop(&heat->base);
		}
	}

	struct placed_light lights[DIRECTIONAL];
	float ambient[3];
	int count = placed_lights(out, lights, ambient);
	double diagonal = hypot(box.width, box.height);
	for (int i = 0; i < count; i++) {
		const struct placed_light *light = &lights[i];
		int size = (int)fmax(light->radius * diagonal * 2.0, 12.0);
		float tint = fminf(1.0f, fmaxf(light->color[0], fmaxf(light->color[1],
			light->color[2])));
		float color[4] = {
			light->color[0] / tint * 0.3f,
			light->color[1] / tint * 0.3f,
			light->color[2] / tint * 0.3f,
			0.3f,
		};
		struct wlr_scene_rect *spread = wlr_scene_rect_create(out->diagnostics,
			size, size, color);
		wlr_scene_rect_set_corner_radius(spread, size / 2);
		wlr_scene_node_set_position(&spread->node,
			(int)(light->x - box.x) - size / 2, (int)(light->y - box.y) - size / 2);
		const float dot[4] = { 0.0f, 0.9f, 0.9f, 0.9f };
		int dot_size = 10 + (int)(light->weight * 14.0);
		struct wlr_scene_rect *centre = wlr_scene_rect_create(out->diagnostics,
			dot_size, dot_size, dot);
		wlr_scene_rect_set_corner_radius(centre, dot_size / 2);
		wlr_scene_node_set_position(&centre->node,
			(int)(light->x - box.x) - dot_size / 2,
			(int)(light->y - box.y) - dot_size / 2);
	}
}

/* Lifecycle and toggles */

void
atmosphere_init(void)
{
	if (atmo.initialized) {
		return;
	}
	wl_list_init(&atmo.views);
	wl_list_init(&atmo.outputs);
	wl_list_init(&atmo.fade_ticker.link);
	atmo.fade_ticker.tick = handle_fade_tick;
	if (pipe2(atmo.pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
		wlr_log_errno(WLR_ERROR, "atmosphere: cannot create the result pipe");
		return;
	}
	atmo.pipe_source = wl_event_loop_add_fd(server.wl_event_loop, atmo.pipe[0],
		WL_EVENT_READABLE, handle_job_done, NULL);
	atmo.diagnostics_tree = lab_wlr_scene_tree_create(&server.scene->tree);
	atmo.enabled = rc.atmosphere.enabled;
	atmo.initialized = true;
}

void
atmosphere_finish(void)
{
	if (!atmo.initialized) {
		return;
	}
	atmo.generation++;
	motion_ticker_remove(&atmo.fade_ticker);
	struct atmosphere_view *state, *next_state;
	wl_list_for_each_safe(state, next_state, &atmo.views, link) {
		atmosphere_view_destroy(state->view);
	}
	struct atmosphere_output *out, *next_out;
	wl_list_for_each_safe(out, next_out, &atmo.outputs, link) {
		atmosphere_output_destroy(out->output);
	}
	if (atmo.pipe_source) {
		wl_event_source_remove(atmo.pipe_source);
	}
	atmo.initialized = false;
}

void
atmosphere_reconfigure(void)
{
	if (!atmo.initialized) {
		return;
	}
	atmo.enabled = rc.atmosphere.enabled;
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		view_update_scrolling_clip(view);
	}
	refresh_all();
}

bool
atmosphere_enabled(void)
{
	return atmo.initialized && atmo.enabled;
}

void
atmosphere_toggle(void)
{
	if (!atmo.initialized) {
		return;
	}
	atmo.enabled = !atmo.enabled;
	wlr_log(WLR_INFO, "atmosphere: %s", atmo.enabled ? "on" : "off");
	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		view_update_scrolling_clip(view);
	}
	refresh_all();
}

void
atmosphere_toggle_diagnostics(void)
{
	if (!atmo.initialized) {
		return;
	}
	atmo.diagnostics = !atmo.diagnostics;
	struct atmosphere_output *out;
	wl_list_for_each(out, &atmo.outputs, link) {
		update_diagnostics(out);
	}
}
