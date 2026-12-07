/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_SINGULARITY_PULSE_H
#define LABWC_SINGULARITY_PULSE_H

#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

struct wlr_input_device;

void singularity_pulse_init(void);
bool singularity_pulse_drawing(void);
bool singularity_pulse_motion(struct wlr_input_device *device,
	double dx, double dy);
bool singularity_pulse_motion_absolute(struct wlr_input_device *device,
	double lx, double ly);
bool singularity_pulse_button(uint32_t button, bool pressed);
void singularity_pulse_hold_begin(void);
void singularity_pulse_hold_end(bool cancelled);
bool singularity_pulse_key(const xkb_keysym_t *syms, int nr_syms,
	bool pressed);
void singularity_pulse_cancel(void);

#endif /* LABWC_SINGULARITY_PULSE_H */
