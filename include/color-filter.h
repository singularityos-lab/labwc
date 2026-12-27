/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_COLOR_FILTER_H
#define LABWC_COLOR_FILTER_H

#include <pixman.h>
#include <stdbool.h>

struct output;
struct wlr_box;
struct wlr_buffer;
struct wlr_output_state;

/* Row-major 3x3 matrix with a trailing offset per row */
extern const float color_filter_invert[12];
extern const float color_filter_invert_lightness[12];

void color_filter_reconfigure(void);
void color_filter_apply(struct wlr_buffer *buffer, const struct wlr_box *box,
	const float matrix[static 12]);
/*
 * Applies the filter in use and the color profile of the output to the part of
 * the new frame that was drawn. False when there is nothing to apply.
 */
bool color_filter_draw(struct output *output,
	const struct wlr_output_state *state, const pixman_region32_t *region);
bool color_filter_on_gpu(void);
void color_filter_update_direct_scanout(void);

#endif /* LABWC_COLOR_FILTER_H */
