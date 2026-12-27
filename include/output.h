/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_OUTPUT_H
#define LABWC_OUTPUT_H

#include <wlr/types/wlr_output.h>
#include "common/edge.h"

struct workspace;
struct wlr_ext_workspace_group_handle_v1;

#define LAB_NR_LAYERS (4)

struct output {
	struct wl_list link; /* server.outputs */
	struct wlr_output *wlr_output;
	struct wlr_output_state pending;
	struct wlr_scene_output *scene_output;
	struct wlr_scene_tree *layer_tree[LAB_NR_LAYERS];
	struct wlr_scene_tree *layer_popup_tree;
	struct wlr_scene_tree *cycle_osd_tree;
	struct wlr_scene_tree *session_lock_tree;
	struct wlr_scene_buffer *workspace_osd;

	struct workspace *workspace_current;
	struct workspace *workspace_last;
	struct wlr_ext_workspace_group_handle_v1 *workspace_group;

	/* In output-relative scene coordinates */
	struct wlr_box usable_area;

	struct wl_list regions;  /* struct region.link */

	struct wl_listener destroy;
	struct wl_listener frame;
	struct wl_listener request_state;

	/*
	 * Unique power-of-two ID used in bitsets such as view->outputs.
	 * (This assumes there are never more than 64 outputs connected
	 * at once; wlr_scene_output has a similar limitation.)
	 *
	 * There's currently no attempt to maintain the same ID if the
	 * same physical output is disconnected and reconnected.
	 * However, IDs do get reused eventually if enough outputs are
	 * disconnected and connected again.
	 */
	uint64_t id_bit;

	bool hdr_supported;
	bool hdr_active;
	const char *hdr_unsupported_reason;
	uint8_t *icc_lut;
	uint32_t icc_lut_serial;
	char *icc_path;
	const char *icc_error;

	float software_brightness;
	bool gamma_refused;
	struct wlr_scene_buffer *brightness_veil;

	uint32_t pacing_rate;
	struct wl_resource *pacing_owner;
	int64_t pacing_last;
	struct wl_event_source *pacing_timer;

	bool head_sent;
	bool head_enabled;
};

#undef LAB_NR_LAYERS

void output_init(void);
void output_finish(void);
struct output *output_from_wlr_output(struct wlr_output *wlr_output);
struct output *output_from_name(const char *name);
struct output *output_nearest_to(int lx, int ly);
struct output *output_nearest_to_cursor(void);

/**
 * output_get_adjacent() - get next output, in a given direction,
 * from a given output
 *
 * @output: reference output
 * @edge: direction in which to look for the nearest output
 * @wrap: if true, wrap around at layout edge
 *
 * Note: if output is NULL, the output nearest the cursor will be used as the
 * reference instead.
 */
struct output *output_get_adjacent(struct output *output,
	enum lab_edge edge, bool wrap);

bool output_is_usable(struct output *output);
void output_update_usable_area(struct output *output);
void output_update_all_usable_areas(bool layout_changed);
bool output_get_tearing_allowance(struct output *output);
struct wlr_box output_usable_area_in_layout_coords(struct output *output);
void handle_output_power_manager_set_mode(struct wl_listener *listener,
	void *data);
void output_enable_adaptive_sync(struct output *output, bool enabled);
void output_enable_hdr(struct output *output, struct wlr_output_state *os,
	bool enabled, bool silent);
void output_state_setup_hdr(struct output *output, bool silent);
void output_color_load_profile(struct output *output);

/* Points per side of the grid a color profile is sampled on */
#define OUTPUT_COLOR_LUT_SIZE 33

/* The grid of the profile in use, or NULL */
const uint8_t *output_color_lut(struct output *output);
bool output_color_any_profile(void);
void output_color_release(struct output *output);
void output_color_reconfigure(void);
void output_color_write_state(void);

/**
 * Notifies whether a fullscreen view is displayed on the given output.
 * Depending on user config, this may enable/disable adaptive sync.
 *
 * Does nothing if output is NULL or disabled.
 */
void output_set_has_fullscreen_view(struct output *output,
	bool has_fullscreen_view);

#endif // LABWC_OUTPUT_H
