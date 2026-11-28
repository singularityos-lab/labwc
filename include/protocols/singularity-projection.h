/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_SINGULARITY_PROJECTION_H
#define LABWC_SINGULARITY_PROJECTION_H

#include <stdbool.h>

struct wlr_output;

void singularity_projection_init(void);
void singularity_projection_finish(void);
bool singularity_projection_mode(struct wlr_output *wlr_output, int *width, int *height, int *refresh);
bool singularity_projection_is_output(struct wlr_output *wlr_output);
const char *singularity_projection_touch_output(const char *device_name);

#endif
