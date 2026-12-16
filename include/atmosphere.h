/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_ATMOSPHERE_H
#define LABWC_ATMOSPHERE_H

#include <stdbool.h>

struct output;
struct view;
struct wlr_surface;
struct wlr_scene_tree;

#define ATMOSPHERE_MAX_LIGHTS 4

/*
 * A virtual light inferred from the wallpaper of one output. u and v are
 * normalized to the output, color is a linear chromaticity whose Rec.709
 * luminance is one, energy shares a budget of one across the lights.
 */
struct atmosphere_light {
	float u, v;
	float color[3];
	float energy;
	float radius;
	float confidence;
};

struct atmosphere_environment {
	struct atmosphere_light lights[ATMOSPHERE_MAX_LIGHTS];
	int count;
	float ambient[3];
	float exposure;
	unsigned long version;
};

void atmosphere_init(void);
void atmosphere_finish(void);
void atmosphere_reconfigure(void);

void atmosphere_toggle(void);
void atmosphere_toggle_diagnostics(void);
bool atmosphere_enabled(void);

/* Called from view_moved(), view_set_activated() and state changes */
void atmosphere_view_update(struct view *view);
void atmosphere_view_destroy(struct view *view);
void atmosphere_view_set_active(struct view *view, bool active);
void atmosphere_view_commit(struct view *view);
int atmosphere_view_corner_radius(struct view *view);
/* Whether the view's client-side decorations are clipped to its geometry */
bool atmosphere_clips_view(struct view *view);

void atmosphere_background_commit(struct output *output, struct wlr_surface *surface,
	struct wlr_scene_tree *tree);
void atmosphere_background_unmap(struct output *output, struct wlr_surface *surface);
void atmosphere_output_destroy(struct output *output);

/* The environment currently used for output (after any crossfade) */
bool atmosphere_output_environment(struct output *output,
	struct atmosphere_environment *environment);

/*
 * Pure analysis of a wallpaper frame: pixels are 8-bit, bgra selects B,G,R,A
 * byte order over R,G,B,A, premultiplied alpha is undone before analysis.
 */
void atmosphere_analyze(const unsigned char *pixels, int width, int height, int stride,
	bool bgra, struct atmosphere_environment *environment, float *weights,
	int *labels);

#define ATMOSPHERE_GRID 128

#endif /* LABWC_ATMOSPHERE_H */
