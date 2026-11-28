// SPDX-License-Identifier: GPL-2.0-only
#include "protocols/singularity-projection.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <time.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_touch.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "common/mem.h"
#include "labwc.h"
#include "output.h"
#include "output-virtual.h"
#include "singularity-projection-unstable-v1-protocol.h"

#define PROJECTION_MAX_SIDE 7680
#define PROJECTION_MAX_TOUCH 8

struct projection {
	struct wl_list link;
	struct wl_resource *resource;
	struct wlr_output *wlr_output;
	struct wl_listener output_destroy;
	char *name;
	int width;
	int height;
	int refresh;
	char *touch[PROJECTION_MAX_TOUCH];
	int touch_count;
	struct wlr_touch remote_touch;
	struct wlr_keyboard remote_keys;
	bool remote;
};

static const struct wlr_touch_impl remote_touch_impl = {
	.name = "sinty-projection-touch",
};

static const struct wlr_keyboard_impl remote_keys_impl = {
	.name = "sinty-projection-keys",
};

static uint32_t
now_msec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static struct {
	struct wl_global *global;
	struct wl_list projections;
} state;

static struct projection *
projection_from_resource(struct wl_resource *resource)
{
	return wl_resource_get_user_data(resource);
}

static struct projection *
projection_by_output(struct wlr_output *wlr_output)
{
	struct projection *projection;
	wl_list_for_each(projection, &state.projections, link) {
		if (projection->wlr_output == wlr_output) {
			return projection;
		}
	}
	return NULL;
}

bool
singularity_projection_mode(struct wlr_output *wlr_output, int *width, int *height, int *refresh)
{
	struct projection *projection = projection_by_output(wlr_output);
	if (!projection) {
		return false;
	}
	*width = projection->width;
	*height = projection->height;
	*refresh = projection->refresh;
	return true;
}

bool
singularity_projection_is_output(struct wlr_output *wlr_output)
{
	return projection_by_output(wlr_output) != NULL;
}

const char *
singularity_projection_touch_output(const char *device_name)
{
	if (!device_name || !state.projections.next) {
		return NULL;
	}
	struct projection *projection;
	wl_list_for_each(projection, &state.projections, link) {
		if (!projection->wlr_output) {
			continue;
		}
		for (int i = 0; i < projection->touch_count; i++) {
			if (!strcmp(projection->touch[i], device_name)) {
				return projection->wlr_output->name;
			}
		}
	}
	return NULL;
}

static bool
valid_mode(int width, int height, int refresh)
{
	return width > 0 && height > 0 && width <= PROJECTION_MAX_SIDE
		&& height <= PROJECTION_MAX_SIDE && refresh >= 0;
}

static void
apply_mode(struct projection *projection)
{
	struct wlr_output *wlr_output = projection->wlr_output;
	struct wlr_output_state pending;
	wlr_output_state_init(&pending);
	wlr_output_state_set_custom_mode(&pending, projection->width,
		projection->height, projection->refresh);
	if (!wlr_output_commit_state(wlr_output, &pending)) {
		wlr_log(WLR_ERROR, "projection %s: mode %dx%d rejected",
			projection->name, projection->width, projection->height);
	}
	wlr_output_state_finish(&pending);
}

static void
release_output(struct projection *projection)
{
	if (!projection->wlr_output) {
		return;
	}
	wl_list_remove(&projection->output_destroy.link);
	struct wlr_output *wlr_output = projection->wlr_output;
	projection->wlr_output = NULL;
	wlr_output_destroy(wlr_output);
}

static void
handle_output_destroy(struct wl_listener *listener, void *data)
{
	struct projection *projection = wl_container_of(listener, projection, output_destroy);
	wl_list_remove(&projection->output_destroy.link);
	projection->wlr_output = NULL;
	seat_output_layout_changed(&server.seat);
}

static void
remote_input_add(struct projection *projection)
{
	char name[96];
	snprintf(name, sizeof(name), "sinty-projection-touch-%s", projection->name);
	projection->touch[projection->touch_count++] = xstrdup(name);
	wlr_touch_init(&projection->remote_touch, &remote_touch_impl, name);
	snprintf(name, sizeof(name), "sinty-projection-keys-%s", projection->name);
	wlr_keyboard_init(&projection->remote_keys, &remote_keys_impl, name);
	projection->remote = true;
	seat_add_input_device(&server.seat, &projection->remote_touch.base);
	seat_add_input_device(&server.seat, &projection->remote_keys.base);
}

static void
remote_input_remove(struct projection *projection)
{
	if (!projection->remote) {
		return;
	}
	projection->remote = false;
	wlr_touch_finish(&projection->remote_touch);
	wlr_keyboard_finish(&projection->remote_keys);
}

static void
projection_free(struct projection *projection)
{
	remote_input_remove(projection);
	release_output(projection);
	wl_list_remove(&projection->link);
	for (int i = 0; i < projection->touch_count; i++) {
		free(projection->touch[i]);
	}
	free(projection->name);
	free(projection);
	seat_output_layout_changed(&server.seat);
}

static void
handle_resource_destroy(struct wl_resource *resource)
{
	struct projection *projection = projection_from_resource(resource);
	if (projection) {
		projection_free(projection);
	}
}

static void
handle_map_touch(struct wl_client *client, struct wl_resource *resource, const char *device_name)
{
	struct projection *projection = projection_from_resource(resource);
	if (!projection || !device_name || !*device_name) {
		return;
	}
	for (int i = 0; i < projection->touch_count; i++) {
		if (!strcmp(projection->touch[i], device_name)) {
			return;
		}
	}
	if (projection->touch_count == PROJECTION_MAX_TOUCH) {
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_NO_MEMORY,
			"too many touch devices for one projection");
		return;
	}
	projection->touch[projection->touch_count++] = xstrdup(device_name);
	seat_output_layout_changed(&server.seat);
}

static void
handle_set_mode(struct wl_client *client, struct wl_resource *resource,
		int32_t width, int32_t height, int32_t refresh)
{
	struct projection *projection = projection_from_resource(resource);
	if (!projection || !projection->wlr_output) {
		return;
	}
	if (!valid_mode(width, height, refresh)) {
		zsingularity_projection_output_v1_send_failed(resource,
			ZSINGULARITY_PROJECTION_OUTPUT_V1_FAILURE_REASON_INVALID_MODE);
		return;
	}
	projection->width = width;
	projection->height = height;
	projection->refresh = refresh;
	apply_mode(projection);
	zsingularity_projection_output_v1_send_ready(resource,
		projection->wlr_output->name, projection->wlr_output->width,
		projection->wlr_output->height);
}

static void
handle_touch(struct wl_client *client, struct wl_resource *resource,
		uint32_t action, int32_t id, int32_t x, int32_t y)
{
	struct projection *projection = projection_from_resource(resource);
	if (!projection || !projection->remote || !projection->wlr_output) {
		return;
	}
	struct wlr_touch *touch = &projection->remote_touch;
	int width = projection->wlr_output->width;
	int height = projection->wlr_output->height;
	double nx = width > 0 ? (double)x / width : 0;
	double ny = height > 0 ? (double)y / height : 0;
	nx = nx < 0 ? 0 : nx > 1 ? 1 : nx;
	ny = ny < 0 ? 0 : ny > 1 ? 1 : ny;
	uint32_t time = now_msec();
	switch (action) {
	case ZSINGULARITY_PROJECTION_OUTPUT_V1_TOUCH_ACTION_DOWN: {
		struct wlr_touch_down_event event = {
			.touch = touch, .time_msec = time, .touch_id = id, .x = nx, .y = ny,
		};
		wl_signal_emit_mutable(&touch->events.down, &event);
		break;
	}
	case ZSINGULARITY_PROJECTION_OUTPUT_V1_TOUCH_ACTION_MOTION: {
		struct wlr_touch_motion_event event = {
			.touch = touch, .time_msec = time, .touch_id = id, .x = nx, .y = ny,
		};
		wl_signal_emit_mutable(&touch->events.motion, &event);
		break;
	}
	case ZSINGULARITY_PROJECTION_OUTPUT_V1_TOUCH_ACTION_UP: {
		struct wlr_touch_up_event event = {
			.touch = touch, .time_msec = time, .touch_id = id,
		};
		wl_signal_emit_mutable(&touch->events.up, &event);
		break;
	}
	case ZSINGULARITY_PROJECTION_OUTPUT_V1_TOUCH_ACTION_CANCEL: {
		struct wlr_touch_cancel_event event = {
			.touch = touch, .time_msec = time, .touch_id = id,
		};
		wl_signal_emit_mutable(&touch->events.cancel, &event);
		break;
	}
	default:
		wl_resource_post_error(resource, WL_DISPLAY_ERROR_INVALID_METHOD,
			"unknown touch action %u", action);
	}
}

static void
handle_touch_frame(struct wl_client *client, struct wl_resource *resource)
{
	struct projection *projection = projection_from_resource(resource);
	if (projection && projection->remote) {
		wl_signal_emit_mutable(&projection->remote_touch.events.frame, NULL);
	}
}

static void
handle_key(struct wl_client *client, struct wl_resource *resource,
		uint32_t key, uint32_t pressed)
{
	struct projection *projection = projection_from_resource(resource);
	if (!projection || !projection->remote) {
		return;
	}
	struct wlr_keyboard_key_event event = {
		.time_msec = now_msec(),
		.keycode = key,
		.update_state = true,
		.state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
	};
	wlr_keyboard_notify_key(&projection->remote_keys, &event);
}

static void
handle_output_destroy_request(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct zsingularity_projection_output_v1_interface output_impl = {
	.map_touch = handle_map_touch,
	.set_mode = handle_set_mode,
	.touch = handle_touch,
	.touch_frame = handle_touch_frame,
	.key = handle_key,
	.destroy = handle_output_destroy_request,
};

static bool
name_taken(const char *name)
{
	struct projection *projection;
	wl_list_for_each(projection, &state.projections, link) {
		if (!strcmp(projection->name, name)) {
			return true;
		}
	}
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (!strcmp(output->wlr_output->name, name)) {
			return true;
		}
	}
	return false;
}

static void
handle_create_output(struct wl_client *client, struct wl_resource *manager,
		uint32_t id, const char *name, int32_t width, int32_t height, int32_t refresh,
		const char *form_factor)
{
	struct wl_resource *resource = wl_resource_create(client,
		&zsingularity_projection_output_v1_interface,
		wl_resource_get_version(manager), id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &output_impl, NULL, handle_resource_destroy);

	if (!valid_mode(width, height, refresh) || !name || !*name) {
		zsingularity_projection_output_v1_send_failed(resource,
			ZSINGULARITY_PROJECTION_OUTPUT_V1_FAILURE_REASON_INVALID_MODE);
		return;
	}
	if (name_taken(name)) {
		zsingularity_projection_output_v1_send_failed(resource,
			ZSINGULARITY_PROJECTION_OUTPUT_V1_FAILURE_REASON_NAME_TAKEN);
		return;
	}
	if (!server.headless.backend) {
		zsingularity_projection_output_v1_send_failed(resource,
			ZSINGULARITY_PROJECTION_OUTPUT_V1_FAILURE_REASON_BACKEND);
		return;
	}

	struct projection *projection = znew(*projection);
	projection->resource = resource;
	projection->name = xstrdup(name);
	projection->width = width;
	projection->height = height;
	projection->refresh = refresh;
	wl_list_insert(&state.projections, &projection->link);
	wl_resource_set_user_data(resource, projection);

	output_virtual_add(name, &projection->wlr_output);
	if (!projection->wlr_output) {
		zsingularity_projection_output_v1_send_failed(resource,
			ZSINGULARITY_PROJECTION_OUTPUT_V1_FAILURE_REASON_BACKEND);
		wl_resource_set_user_data(resource, NULL);
		projection_free(projection);
		return;
	}
	char description[128];
	snprintf(description, sizeof(description), "sinty-projection:%s",
		form_factor && *form_factor ? form_factor : "desktop");
	wlr_output_set_description(projection->wlr_output, description);
	projection->output_destroy.notify = handle_output_destroy;
	wl_signal_add(&projection->wlr_output->events.destroy, &projection->output_destroy);

	if (projection->wlr_output->width != width || projection->wlr_output->height != height) {
		apply_mode(projection);
	}
	remote_input_add(projection);
	wlr_log(WLR_INFO, "projection output %s %dx%d", name,
		projection->wlr_output->width, projection->wlr_output->height);
	zsingularity_projection_output_v1_send_ready(resource, projection->wlr_output->name,
		projection->wlr_output->width, projection->wlr_output->height);
}

static void
handle_manager_destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct zsingularity_projection_manager_v1_interface manager_impl = {
	.create_output = handle_create_output,
	.destroy = handle_manager_destroy,
};

static void
bind_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
	struct wl_resource *resource = wl_resource_create(client,
		&zsingularity_projection_manager_v1_interface, version, id);
	if (!resource) {
		wl_client_post_no_memory(client);
		return;
	}
	wl_resource_set_implementation(resource, &manager_impl, NULL, NULL);
}

void
singularity_projection_init(void)
{
	wl_list_init(&state.projections);
	state.global = wl_global_create(server.wl_display,
		&zsingularity_projection_manager_v1_interface, 1, NULL, bind_manager);
}

void
singularity_projection_finish(void)
{
	struct projection *projection, *next;
	wl_list_for_each_safe(projection, next, &state.projections, link) {
		wl_resource_set_user_data(projection->resource, NULL);
		projection_free(projection);
	}
	if (state.global) {
		wl_global_destroy(state.global);
		state.global = NULL;
	}
}
