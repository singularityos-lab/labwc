// SPDX-License-Identifier: GPL-2.0-only
#include "protocols/singularity-pulse.h"
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/config.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>
#include "input/keyboard.h"
#include "labwc.h"
#include "protocols/singularity-key-hold.h"
#include "session-lock.h"
#include "singularity-pulse-unstable-v1-protocol.h"

#if WLR_HAS_LIBINPUT_BACKEND
	#include <wlr/backend/libinput.h>
#else
	#define wlr_input_device_is_libinput(device) (false)
#endif

#define PULSE_START_DISTANCE 6.0
#define PULSE_LIFT_MS 450

struct pulse_client {
	struct wl_resource *resource;
	bool enabled;
	uint32_t trigger;
	uint32_t sources;
	struct wl_list link;
};

static struct {
	struct wl_global *global;
	struct wl_list clients;
	struct wl_event_source *lift_timer;
	bool drawing;
	uint32_t source;
	bool finger_still;
	bool swallow_release;
	double pending_dx, pending_dy;
	bool have_absolute;
	double last_lx, last_ly;
} pulse;

static struct pulse_client *
active_client(void)
{
	struct pulse_client *client;
	wl_list_for_each(client, &pulse.clients, link) {
		if (client->enabled) {
			return client;
		}
	}
	return NULL;
}

static uint32_t
trigger_mask(uint32_t trigger)
{
	if (trigger == ZSINGULARITY_PULSE_MANAGER_V1_TRIGGER_ALT) {
		return WLR_MODIFIER_ALT;
	}
	return WLR_MODIFIER_LOGO;
}

static bool
is_trigger_sym(uint32_t trigger, xkb_keysym_t sym)
{
	if (trigger == ZSINGULARITY_PULSE_MANAGER_V1_TRIGGER_ALT) {
		return sym == XKB_KEY_Alt_L || sym == XKB_KEY_Alt_R
			|| sym == XKB_KEY_Meta_L || sym == XKB_KEY_Meta_R;
	}
	return sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R;
}

static bool
can_begin(uint32_t source)
{
	struct pulse_client *client = active_client();
	if (!client || pulse.drawing || !(client->sources & (1u << source))) {
		return false;
	}
	if (server.session_lock_manager->locked
			|| server.input_mode != LAB_INPUT_STATE_PASSTHROUGH) {
		return false;
	}
	uint32_t mods = keyboard_get_all_modifiers(&server.seat)
		& ~(WLR_MODIFIER_CAPS | WLR_MODIFIER_MOD2);
	return mods == trigger_mask(client->trigger);
}

static bool
is_touchpad(struct wlr_input_device *device)
{
	if (!device || device->type != WLR_INPUT_DEVICE_POINTER) {
		return false;
	}
#if WLR_HAS_LIBINPUT_BACKEND
	if (wlr_input_device_is_libinput(device)) {
		struct libinput_device *handle =
			wlr_libinput_get_device_handle(device);
		return libinput_device_config_tap_get_finger_count(handle) > 0;
	}
#endif
	return true;
}

static void
arm_lift(bool armed)
{
	if (pulse.lift_timer) {
		wl_event_source_timer_update(pulse.lift_timer,
			armed ? PULSE_LIFT_MS : 0);
	}
}

static void
send_motion(double dx, double dy)
{
	struct pulse_client *client;
	wl_list_for_each(client, &pulse.clients, link) {
		if (client->enabled) {
			zsingularity_pulse_manager_v1_send_motion(client->resource,
				wl_fixed_from_double(dx), wl_fixed_from_double(dy));
		}
	}
}

static void
begin(uint32_t source)
{
	pulse.drawing = true;
	pulse.source = source;
	pulse.finger_still = false;
	pulse.swallow_release = true;
	singularity_key_hold_cancel();
	wlr_log(WLR_DEBUG, "pulse stroke started");
	struct pulse_client *client;
	wl_list_for_each(client, &pulse.clients, link) {
		if (client->enabled) {
			zsingularity_pulse_manager_v1_send_begin(client->resource,
				source, 1);
		}
	}
}

static void
finish(uint32_t reason)
{
	if (!pulse.drawing) {
		return;
	}
	pulse.drawing = false;
	pulse.pending_dx = 0;
	pulse.pending_dy = 0;
	arm_lift(false);
	struct pulse_client *client;
	wl_list_for_each(client, &pulse.clients, link) {
		if (client->enabled) {
			zsingularity_pulse_manager_v1_send_end(client->resource,
				reason);
		}
	}
}

static int
handle_lift_timer(void *data)
{
	if (pulse.drawing && !pulse.finger_still
			&& pulse.source == ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD) {
		finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_LIFTED);
	}
	return 0;
}

static void
handle_destroy(struct wl_client *wl_client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static void
handle_set_enabled(struct wl_client *wl_client, struct wl_resource *resource,
		uint32_t enabled)
{
	struct pulse_client *client = wl_resource_get_user_data(resource);
	if (!client) {
		return;
	}
	client->enabled = enabled != 0;
	if (!client->enabled && !active_client()) {
		finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_CANCELLED);
	}
}

static void
handle_set_sources(struct wl_client *wl_client, struct wl_resource *resource,
		uint32_t sources)
{
	struct pulse_client *client = wl_resource_get_user_data(resource);
	if (client) {
		client->sources = sources;
	}
}

static void
handle_set_trigger(struct wl_client *wl_client, struct wl_resource *resource,
		uint32_t trigger)
{
	struct pulse_client *client = wl_resource_get_user_data(resource);
	if (client && trigger <= ZSINGULARITY_PULSE_MANAGER_V1_TRIGGER_ALT) {
		client->trigger = trigger;
	}
}

static const struct zsingularity_pulse_manager_v1_interface manager_impl = {
	.destroy = handle_destroy,
	.set_enabled = handle_set_enabled,
	.set_sources = handle_set_sources,
	.set_trigger = handle_set_trigger,
};

static void
resource_destroy(struct wl_resource *resource)
{
	struct pulse_client *client = wl_resource_get_user_data(resource);
	if (!client) {
		return;
	}
	wl_list_remove(&client->link);
	free(client);
	if (!active_client()) {
		pulse.drawing = false;
		arm_lift(false);
	}
}

static void
bind_manager(struct wl_client *wl_client, void *data, uint32_t version,
		uint32_t id)
{
	struct wl_resource *resource = wl_resource_create(wl_client,
		&zsingularity_pulse_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(wl_client);
		return;
	}
	struct pulse_client *client = calloc(1, sizeof(*client));
	if (!client) {
		wl_resource_destroy(resource);
		wl_client_post_no_memory(wl_client);
		return;
	}
	client->resource = resource;
	client->sources = (1u << ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD)
		| (1u << ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_MOUSE);
	wl_list_insert(&pulse.clients, &client->link);
	wl_resource_set_implementation(resource, &manager_impl, client,
		resource_destroy);
}

void
singularity_pulse_init(void)
{
	wl_list_init(&pulse.clients);
	pulse.lift_timer = wl_event_loop_add_timer(server.wl_event_loop,
		handle_lift_timer, NULL);
	pulse.global = wl_global_create(server.wl_display,
		&zsingularity_pulse_manager_v1_interface, 1, NULL,
		bind_manager);
}

bool
singularity_pulse_drawing(void)
{
	return pulse.drawing;
}

bool
singularity_pulse_motion(struct wlr_input_device *device, double dx, double dy)
{
	if (pulse.drawing) {
		send_motion(dx, dy);
		if (pulse.source == ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD) {
			pulse.finger_still = false;
			arm_lift(true);
		}
		return true;
	}
	if (!is_touchpad(device)
			|| !can_begin(ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD)) {
		pulse.pending_dx = 0;
		pulse.pending_dy = 0;
		return false;
	}
	pulse.pending_dx += dx;
	pulse.pending_dy += dy;
	if (hypot(pulse.pending_dx, pulse.pending_dy) < PULSE_START_DISTANCE) {
		return true;
	}
	begin(ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD);
	send_motion(pulse.pending_dx, pulse.pending_dy);
	pulse.pending_dx = 0;
	pulse.pending_dy = 0;
	arm_lift(true);
	return true;
}

bool
singularity_pulse_motion_absolute(struct wlr_input_device *device,
		double lx, double ly)
{
	bool had = pulse.have_absolute;
	double dx = lx - pulse.last_lx;
	double dy = ly - pulse.last_ly;
	pulse.last_lx = lx;
	pulse.last_ly = ly;
	pulse.have_absolute = true;
	if (!pulse.drawing
			&& !can_begin(ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD)) {
		return false;
	}
	if (!had) {
		return pulse.drawing;
	}
	return singularity_pulse_motion(device, dx, dy);
}

bool
singularity_pulse_button(uint32_t button, bool pressed)
{
	if (pulse.drawing) {
		if (!pressed && button == BTN_LEFT
				&& pulse.source == ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_MOUSE) {
			finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_LIFTED);
		}
		return true;
	}
	if (!pressed || button != BTN_LEFT
			|| !can_begin(ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_MOUSE)) {
		return false;
	}
	pulse.pending_dx = 0;
	pulse.pending_dy = 0;
	begin(ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_MOUSE);
	return true;
}

void
singularity_pulse_hold_begin(void)
{
	if (pulse.drawing
			&& pulse.source == ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD) {
		pulse.finger_still = true;
		arm_lift(false);
	}
}

void
singularity_pulse_hold_end(bool cancelled)
{
	if (!pulse.drawing
			|| pulse.source != ZSINGULARITY_PULSE_MANAGER_V1_SOURCE_TOUCHPAD) {
		return;
	}
	pulse.finger_still = false;
	if (!cancelled) {
		finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_LIFTED);
	}
}

bool
singularity_pulse_key(const xkb_keysym_t *syms, int nr_syms, bool pressed)
{
	struct pulse_client *client = active_client();
	if (!client) {
		pulse.swallow_release = false;
		return false;
	}
	bool trigger = false;
	for (int i = 0; i < nr_syms; i++) {
		if (is_trigger_sym(client->trigger, syms[i])) {
			trigger = true;
		}
	}
	if (pressed) {
		if (!trigger && pulse.drawing) {
			finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_CANCELLED);
			return true;
		}
		if (trigger && !pulse.drawing) {
			pulse.swallow_release = false;
		}
		return false;
	}
	if (!trigger) {
		return false;
	}
	finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_RELEASED);
	bool swallow = pulse.swallow_release;
	pulse.swallow_release = false;
	return swallow;
}

void
singularity_pulse_cancel(void)
{
	finish(ZSINGULARITY_PULSE_MANAGER_V1_END_REASON_CANCELLED);
	pulse.swallow_release = false;
}
