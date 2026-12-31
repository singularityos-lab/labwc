// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "atmosphere.h"
#include "config.h"
#include <assert.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/multi.h>
#include <wlr/config.h>
#include <wlr/render/allocator.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_color_management_v1.h>
#include <wlr/types/wlr_color_representation_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_drm.h>
#include <wlr/types/wlr_export_dmabuf_v1.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_fixes.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_input_method_v2.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output_power_management_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_presentation_time.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_tablet_v2.h>
#include <wlr/types/wlr_tearing_control_v1.h>
#include <wlr/types/wlr_text_input_v3.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v1.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>

#if HAVE_XWAYLAND
	#include <wlr/xwayland.h>
#endif

#if WLR_HAS_DRM_BACKEND
	#include <wlr/types/wlr_drm_lease_v1.h>
#endif

#include "a11y.h"
#include "action.h"
#include "background-effect.h"
#include "common/buf.h"
#include "output-config.h"
#include "common/macros.h"
#include "common/mem.h"
#include "common/nag.h"
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "config/session.h"
#include "custom-shaders.h"
#include "decorations.h"
#include "desktop-entry.h"
#include "foreign-toplevel/foreign.h"
#include "idle.h"
#include "input/keyboard.h"
#include "labwc.h"
#include "app-pause.h"
#include "background-apps.h"
#include "layers.h"
#include "magnifier.h"
#include "menu/menu.h"
#include "output.h"
#include "output-virtual.h"
#include "protocols/singularity-tiling.h"
#include "protocols/singularity-gesture.h"
#include "protocols/singularity-pip.h"
#include "protocols/singularity-projection.h"
#include "protocols/singularity-motion.h"
#include "protocols/singularity-stage.h"
#include "protocols/singularity-process.h"
#include "regions.h"
#include "resize-indicator.h"
#include "scaled-buffer/scaled-buffer.h"
#include "session-lock.h"
#include "ssd.h"
#include "theme.h"
#include "view.h"
#include "input/tablet-state.h"
#include "protocols/singularity-input-share.h"
#include "protocols/singularity-key-hold.h"
#include "protocols/singularity-pulse.h"
#include "workspaces.h"
#include "xwayland.h"
#include "protocols/singularity-snap.h"

void singularity_preview_init(void);
void singularity_blur_init(void);

#define LAB_EXT_DATA_CONTROL_VERSION 1
#define LAB_EXT_FOREIGN_TOPLEVEL_LIST_VERSION 1
#define LAB_WLR_COMPOSITOR_VERSION 6
#define LAB_WLR_FRACTIONAL_SCALE_V1_VERSION 1
#define LAB_WLR_LINUX_DMABUF_VERSION 4
#define LAB_WLR_PRESENTATION_TIME_VERSION 2

static void
reload_config_and_theme(void)
{
	/* Avoid UAF when dialog client is used during reconfigure */
	action_prompts_destroy();

	/*
	 * Cancel any pending auto-raise before reloading config in case the
	 * raiseOnFocusDelay option was disabled or changed.
	 */
	desktop_cancel_pending_auto_raise();

	scaled_buffer_invalidate_sharing();
	rcxml_finish();
	nag_reset();
	rcxml_read(rc.config_file);
	theme_finish(rc.theme);
	theme_init(rc.theme, rc.theme_name);

#if HAVE_LIBSFDO
	desktop_entry_finish();
	desktop_entry_init();
#endif

	struct view *view;
	wl_list_for_each(view, &server.views, link) {
		view_reload_ssd(view);
		xdg_view_update_translucent_blur(view);
		if (view->singularity_scrolling_tiled) {
			view_notify_tiled(view);
		}
	}

	cycle_finish(/*switch_focus*/ false);
	menu_reconfigure();
	seat_reconfigure();
	background_effect_reconfigure();
	custom_shaders_reconfigure();
	atmosphere_reconfigure();
	a11y_reconfigure();
	regions_reconfigure();
	resize_indicator_reconfigure();
	kde_server_decoration_update_default();
	workspaces_reconfigure();
	output_config_load();
	output_color_reconfigure();
#if HAVE_XWAYLAND
	xwayland_update_scale();
#endif

	wl_event_loop_add_idle(server.wl_event_loop, nag_show_callback, NULL);
}

static int
handle_sighup(int signal, void *data)
{
	keyboard_cancel_all_keybind_repeats(&server.seat);
	session_environment_init();
	reload_config_and_theme();
	output_virtual_update_fallback();
	return 0;
}

static struct wl_event_source *rc_watch_timer;
static const char *session_rc_name;
static const char *access_rc_name;
static bool rc_changed;

static int
handle_rc_watch_timer(void *data)
{
	if (rc_changed) {
		rc_changed = false;
		handle_sighup(SIGHUP, NULL);
	} else {
		output_config_load();
		output_color_reconfigure();
	}
	return 0;
}

static bool
watched_colors(const char *name)
{
	return session_rc_name && !strcmp(name, "output.xml");
}

static bool
watched_rc(const char *name)
{
	if (session_rc_name && (!strcmp(name, session_rc_name)
			|| !strcmp(name, "menu.xml"))) {
		return true;
	}
	return access_rc_name && !strcmp(name, access_rc_name);
}

static int
handle_rc_watch_event(int fd, uint32_t mask, void *data)
{
	char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
	bool hit = false;
	ssize_t len;
	while ((len = read(fd, buf, sizeof(buf))) > 0) {
		for (char *p = buf; p < buf + len;) {
			struct inotify_event *event = (struct inotify_event *)p;
			if (event->len && watched_rc(event->name)) {
				rc_changed = true;
				hit = true;
			} else if (event->len && watched_colors(event->name)) {
				hit = true;
			}
			p += sizeof(*event) + event->len;
		}
	}
	if (hit) {
		wl_event_source_timer_update(rc_watch_timer, 150);
	}
	return 0;
}

/* Watches the directory of the file and returns the name of the file in it. */
static const char *
watch_rc(int fd, const char *path)
{
	if (!path || !*path) {
		return NULL;
	}
	const char *slash = strrchr(path, '/');
	if (!slash || slash == path || !slash[1]) {
		return NULL;
	}
	char *dir = xstrdup(path);
	dir[slash - path] = '\0';
	int watch = inotify_add_watch(fd, dir, IN_CLOSE_WRITE | IN_MOVED_TO
		| IN_MOVED_FROM | IN_DELETE);
	if (watch < 0) {
		wlr_log_errno(WLR_ERROR, "cannot watch %s", dir);
	}
	free(dir);
	return watch < 0 ? NULL : slash + 1;
}

static void
rc_watch_init(void)
{
	int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0) {
		return;
	}
	session_rc_name = watch_rc(fd, getenv("LABWC_SESSION_RC"));
	access_rc_name = watch_rc(fd, getenv("LABWC_ACCESS_RC"));
	if (!session_rc_name && !access_rc_name) {
		close(fd);
		return;
	}
	rc_watch_timer = wl_event_loop_add_timer(server.wl_event_loop,
		handle_rc_watch_timer, NULL);
	wl_event_loop_add_fd(server.wl_event_loop, fd, WL_EVENT_READABLE,
		handle_rc_watch_event, NULL);
}

static int
handle_sigterm(int signal, void *data)
{
	struct wl_display *display = data;

	wl_display_terminate(display);
	return 0;
}

static int
handle_sigusr1(int signal, void *data)
{
	server.restart_requested = true;
	wl_display_terminate(server.wl_display);
	return 0;
}

static int
handle_sigchld(int signal, void *data)
{
	siginfo_t info;
	info.si_pid = 0;

	/*
	 * We may get a single SIGCHILD event although there are
	 * multiple childs terminating so we loop through them.
	 *
	 * A 'while true; labwc --reconfigure; done' loop along
	 * with some config error which causes labnag to re-spawn
	 * constantly is a good test for this handler.
	 */

	/* First call waitid() with NOWAIT which doesn't consume the zombie. */
	while (waitid(P_ALL, /*id*/ 0, &info, WEXITED | WNOHANG | WNOWAIT) != -1) {
		if (info.si_pid == 0) {
			/* No children in waitable state */
			return 0;
		}

	#if HAVE_XWAYLAND
		/* Ensure that we do not break xwayland lazy initialization */
		if (server.xwayland && server.xwayland->server
				&& info.si_pid == server.xwayland->server->pid) {
			/*
			 * We need to completely return here to prevent running
			 * into an endless loop without giving the wlroots internal
			 * xwayland startup handler a chance to use its own waitid().
			 *
			 * Further queued up child process terminatations will be
			 * dealt with on the next SIGCHLD handler invocation and
			 * float around as zombies until that point.
			 */
			return 0;
		}
	#endif

		/* And then do the actual (consuming) lookup again */
		int ret = waitid(P_PID, info.si_pid, &info, WEXITED);
		if (ret == -1) {
			wlr_log(WLR_ERROR, "blocking waitid() for %ld failed: %d",
				(long)info.si_pid, ret);
			goto check_next;
		}

		const char *signame;
		switch (info.si_code) {
		case CLD_EXITED:
			if (!action_check_prompt_result(info.si_pid, info.si_status)
					&& !nag_check_pid(info.si_pid)) {
				wlr_log(info.si_status == 0 ? WLR_DEBUG : WLR_ERROR,
					"spawned child %ld exited with %d",
					(long)info.si_pid, info.si_status);
			}
			break;
		case CLD_KILLED:
		case CLD_DUMPED:
			signame = strsignal(info.si_status);
			wlr_log(WLR_ERROR,
				"spawned child %ld terminated with signal %d (%s)",
					(long)info.si_pid, info.si_status,
					signame ? signame : "unknown");
			/* Allow cleanup of killed prompt */
			action_check_prompt_result(info.si_pid, -info.si_status);
			nag_check_pid(info.si_pid);
			break;
		default:
			wlr_log(WLR_ERROR,
				"spawned child %ld terminated unexpectedly: %d"
				" please report", (long)info.si_pid, info.si_code);
		}

		if (info.si_pid == server.primary_client_pid) {
			wlr_log(WLR_INFO, "primary client %ld exited", (long)info.si_pid);
			wl_display_terminate(server.wl_display);
		}
check_next:
		/*
		 * We need each initial WNOHANG | WNOWAIT call to clearly identify
		 * if there are no more children to wait for so we reset si_pid
		 * as recommended for portability in the waitid man page.
		 *
		 * Note that at least on one of the devs linux system the call
		 * actually returns with -1 in that case, contrary to what is
		 * written in the man page. We do handle both cases.
		 */
		info.si_pid = 0;
	}
	return 0;
}

#if WLR_HAS_DRM_BACKEND
static void
handle_drm_lease_request(struct wl_listener *listener, void *data)
{
	struct wlr_drm_lease_request_v1 *req = data;
	struct wlr_drm_lease_v1 *lease = wlr_drm_lease_request_v1_grant(req);
	if (!lease) {
		wlr_log(WLR_ERROR, "Failed to grant lease request");
		wlr_drm_lease_request_v1_reject(req);
		return;
	}
}
#endif

static bool
allow_for_sandbox(const struct wlr_security_context_v1_state *security_state,
		const struct wl_interface *iface)
{
	if (!strcmp(iface->name, "security_context_manager_v1")) {
		return false;
	}

	/* protocols are split into 3 blocks, from least privileges to highest privileges */
	static const char * const allowed_protocols[] = {
		/* absolute base */
		"wl_shm",
		"wl_compositor",
		"wl_subcompositor",
		"wl_data_device_manager", /* would be great if we could drop this one */
		"wl_seat",
		"xdg_wm_base",
		"wl_fixes",
		/* enhanced */
		"wl_output",
		"wl_drm",
		"zwp_linux_dmabuf_v1",
		"zwp_primary_selection_device_manager_v1",
		"zwp_text_input_manager_v3",
		"zwp_pointer_gestures_v1",
		"wp_cursor_shape_manager_v1",
		"zwp_relative_pointer_manager_v1",
		"xdg_activation_v1",
		"org_kde_kwin_server_decoration_manager",
		"zxdg_decoration_manager_v1",
		"wp_presentation",
		"wp_viewporter",
		"wp_single_pixel_buffer_manager_v1",
		"wp_fractional_scale_manager_v1",
		"wp_tearing_control_manager_v1",
		"ext_background_effect_manager_v1",
		"zwp_tablet_manager_v2",
		"zxdg_importer_v1",
		"zxdg_importer_v2",
		"xdg_toplevel_icon_manager_v1",
		"xdg_wm_dialog_v1",
		/* plus */
		"wp_alpha_modifier_v1",
		"wp_color_manager_v1",
		"wp_color_representation_manager_v1",
		"wp_linux_drm_syncobj_manager_v1",
		"zxdg_exporter_v1",
		"zxdg_exporter_v2",
		"zwp_idle_inhibit_manager_v1",
		"zwp_pointer_constraints_v1",
		"zxdg_output_manager_v1",
	};

	for (size_t i = 0; i < ARRAY_SIZE(allowed_protocols); i++) {
		if (!strcmp(iface->name, allowed_protocols[i])) {
			return true;
		}
	}
	return false;
}

#define DRM_CLASS_DIR "/sys/class/drm"

struct drm_card {
	char name[32];
	bool boot;	/* chosen by the firmware */
	bool nvidia;	/* driven by the nvidia kernel module */
	bool outputs;	/* has at least one connector */
	bool connected;	/* has a display on one of its connectors */
};

static bool
drm_attribute_starts_with(const char *entry, const char *attribute, const char *value)
{
	char path[PATH_MAX];
	char text[32] = {0};
	snprintf(path, sizeof(path), DRM_CLASS_DIR "/%s/%s", entry, attribute);
	FILE *file = fopen(path, "r");
	if (!file) {
		return false;
	}
	bool same = fgets(text, sizeof(text), file)
		&& !strncmp(text, value, strlen(value));
	fclose(file);
	return same;
}

static struct drm_card
drm_card_inspect(const char *name)
{
	struct drm_card card = {0};
	snprintf(card.name, sizeof(card.name), "%s", name);
	card.boot = drm_attribute_starts_with(name, "device/boot_vga", "1");

	char path[PATH_MAX];
	char driver[PATH_MAX] = {0};
	snprintf(path, sizeof(path), DRM_CLASS_DIR "/%s/device/driver", name);
	if (readlink(path, driver, sizeof(driver) - 1) > 0) {
		const char *base = strrchr(driver, '/');
		card.nvidia = !strcmp(base ? base + 1 : driver, "nvidia");
	}

	DIR *dir = opendir(DRM_CLASS_DIR);
	if (!dir) {
		card.outputs = true;
		return card;
	}
	size_t len = strlen(name);
	struct dirent *entry;
	while ((entry = readdir(dir))) {
		if (strncmp(entry->d_name, name, len) || entry->d_name[len] != '-') {
			continue;
		}
		card.outputs = true;
		if (drm_attribute_starts_with(entry->d_name, "status", "connected")) {
			card.connected = true;
		}
	}
	closedir(dir);
	return card;
}

/*
 * The first GPU draws for all of them. That is the one chosen by the
 * firmware, unless it uses the nvidia driver and a display is plugged into
 * another GPU: nvidia cannot draw into buffers that other GPUs can show, so
 * that display would stay black, while nvidia can show what others draw.
 */
static int
drm_primary_card(const struct drm_card *cards, int count)
{
	int primary = 0;
	for (int i = 0; i < count; i++) {
		if (cards[i].boot) {
			primary = i;
			break;
		}
	}
	if (count == 0 || !cards[primary].nvidia) {
		return primary;
	}
	for (int i = 0; i < count; i++) {
		if (!cards[i].nvidia && cards[i].connected) {
			return i;
		}
	}
	return primary;
}

/*
 * A GPU without any display connector (the discrete GPU of most hybrid
 * laptops) can never drive an output, but opening it for the multi-GPU
 * renderer keeps it powered. Leave such GPUs to applications that use
 * them through render offload.
 */
static void
choose_gpus(void)
{
	if (getenv("WLR_DRM_DEVICES")) {
		return;
	}
	DIR *dir = opendir(DRM_CLASS_DIR);
	if (!dir) {
		return;
	}
	struct drm_card cards[8];
	int count = 0;
	int skipped = 0;
	struct dirent *entry;
	while (count < (int)ARRAY_SIZE(cards) && (entry = readdir(dir))) {
		if (strncmp(entry->d_name, "card", 4) || strchr(entry->d_name, '-')) {
			continue;
		}
		struct drm_card card = drm_card_inspect(entry->d_name);
		if (!card.boot && !card.outputs) {
			wlr_log(WLR_INFO, "leaving render-only GPU %s to applications",
				card.name);
			skipped++;
			continue;
		}
		cards[count++] = card;
	}
	closedir(dir);

	int primary = drm_primary_card(cards, count);
	if (!count || (!skipped && (count == 1 || cards[primary].boot))) {
		return;
	}
	if (!cards[primary].boot) {
		wlr_log(WLR_INFO, "drawing on GPU %s", cards[primary].name);
	}
	struct buf devices = BUF_INIT;
	buf_add_fmt(&devices, "/dev/dri/%s", cards[primary].name);
	for (int i = 0; i < count; i++) {
		if (i != primary) {
			buf_add_fmt(&devices, ":/dev/dri/%s", cards[i].name);
		}
	}
	setenv("WLR_DRM_DEVICES", devices.data, true);
	buf_reset(&devices);
}

static bool
client_is_primary_shell(const struct wl_client *client)
{
	/*
	 * A compositor started by the login screen has no primary client: the
	 * desktop attaches to it later, as another user whose processes cannot
	 * be told apart from here. Its unconfined clients are trusted, as they
	 * are for screen capture.
	 */
	if (server.primary_client_pid <= 0) {
		return true;
	}
	pid_t pid = -1;
	wl_client_get_credentials(client, &pid, NULL, NULL);
	if (pid <= 0) {
		return false;
	}
	if (pid == server.primary_client_pid) {
		return true;
	}

	char path[64];
	snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
	FILE *status = fopen(path, "r");
	if (!status) {
		return false;
	}
	long parent = -1;
	char line[128];
	while (fgets(line, sizeof(line), status)) {
		if (sscanf(line, "PPid:\t%ld", &parent) == 1) {
			break;
		}
	}
	fclose(status);
	if (parent != (long)server.primary_client_pid) {
		return false;
	}

	snprintf(path, sizeof(path), "/proc/%ld/exe", (long)pid);
	char executable[PATH_MAX];
	ssize_t length = readlink(path, executable, sizeof(executable) - 1);
	if (length < 0) {
		return false;
	}
	executable[length] = '\0';
	const char *name = strrchr(executable, '/');
	return name && !strcmp(name + 1, "singularity-desktop");
}

static bool
server_global_filter(const struct wl_client *client, const struct wl_global *global, void *data)
{
	const struct wl_interface *iface = wl_global_get_interface(global);
	/* Silence unused var compiler warnings */
	(void)iface;

#if HAVE_XWAYLAND
	struct wl_client *xwayland_client = (server.xwayland && server.xwayland->server)
		? server.xwayland->server->client
		: NULL;

	/*
	 * The interface name `xwayland_shell_v1_interface.name` is hard-coded
	 * here to avoid generating and including `xwayland-shell-v1-protocol.h`
	 */
	if (client != xwayland_client && !strcmp(iface->name, "xwayland_shell_v1")) {
		/* Filter out the xwayland shell for usual clients */
		return false;
	}
	if (!xwayland_scale_filter_global(client, global)) {
		return false;
	}
#endif

	uint32_t iface_id = parse_privileged_interface(iface->name);
	if (iface_id && !(iface_id & rc.allowed_interfaces)) {
		return false;
	}

	/* Do not allow security_context_manager_v1 to clients with a security context attached */
	const struct wlr_security_context_v1_state *security_context =
		wlr_security_context_manager_v1_lookup_client(
			server.security_context_manager_v1, (struct wl_client *)client);
	if (!strcmp(iface->name, "zsingularity_pip_manager_v1")
			|| !strcmp(iface->name, "zsingularity_projection_manager_v1")) {
		return !security_context && client_is_primary_shell(client);
	}
	if (security_context && global == server.security_context_manager_v1->global) {
		return false;
	} else if (security_context) {
		/*
		 * We are using an allow list for sandboxes to not
		 * accidentally leak a new privileged protocol.
		 */
		bool allow = allow_for_sandbox(security_context, iface);
		/*
		 * TODO: The following call is basically useless right now
		 *       and should be replaced with
		 *       assert(allow || iface_id);
		 *       This ensures that our lists are in sync with what
		 *       protocols labwc supports.
		 */
		if (!allow && !iface_id) {
			wlr_log(WLR_ERROR, "Blocking unknown protocol %s", iface->name);
		} else if (!allow) {
			wlr_log(WLR_DEBUG, "Blocking %s for security context %s->%s->%s",
				iface->name, security_context->sandbox_engine,
				security_context->app_id, security_context->instance_id);
		}
		return allow;
	}

	return true;
}

/*
 * This message is intended to help users who are trying labwc on
 * clean/minimalist systems without existing Desktop Environments (possibly
 * through Virtual Managers) where polkit is missing or GPU drivers do not
 * exist, in the hope that it will reduce the time required to get labwc running
 * and prevent some troubleshooting steps.
 */
static const char helpful_seat_error_message[] =
"\n"
"Some friendly trouble-shooting help\n"
"===================================\n"
"\n"
"If a seat could not be created, this may be caused by lack of permission to the\n"
"seat, input and video groups. If you are using a systemd setup, try installing\n"
"polkit (sometimes called policykit-1). For other setups, search your OS/Distro's\n"
"documentation on how to use seatd, elogind or similar. This is likely to involve\n"
"manually adding users to groups.\n"
"\n"
"If the above does not work, try running with `WLR_RENDERER=pixman labwc` in\n"
"order to use the software rendering fallback\n";

static void
get_headless_backend(struct wlr_backend *backend, void *data)
{
	if (wlr_backend_is_headless(backend)) {
		struct wlr_backend **headless = data;
		*headless = backend;
	}
}

static struct wlr_allocator *
create_render_allocator(struct wlr_renderer *renderer)
{
	struct wlr_allocator *allocator =
		wlr_allocator_autocreate(server.headless.backend, renderer);
	if (!allocator) {
		wlr_log(WLR_INFO, "no render-node allocator, offscreen buffers "
			"share the scanout allocator");
	}
	fx_renderer_set_offscreen_allocator(renderer, allocator);
	return allocator;
}

struct wlr_buffer *
server_create_render_buffer(int width, int height,
		const struct wlr_drm_format *format)
{
	if (server.render_allocator) {
		struct wlr_buffer *buffer = wlr_allocator_create_buffer(
			server.render_allocator, width, height, format);
		if (buffer) {
			return buffer;
		}
	}
	return wlr_allocator_create_buffer(server.allocator, width, height, format);
}

static void
handle_renderer_lost(struct wl_listener *listener, void *data)
{
	wlr_log(WLR_INFO, "Re-creating renderer after GPU reset");
	singularity_pip_close();

	struct wlr_renderer *renderer = fx_renderer_create(server.backend);
	if (!renderer) {
		wlr_log(WLR_ERROR, "Unable to create renderer");
		server.render_failed = true;
		wl_display_terminate(server.wl_display);
		return;
	}

	struct wlr_allocator *allocator =
		wlr_allocator_autocreate(server.backend, renderer);
	if (!allocator) {
		wlr_log(WLR_ERROR, "Unable to create allocator");
		wlr_renderer_destroy(renderer);
		return;
	}

	struct wlr_renderer *old_renderer = server.renderer;
	struct wlr_allocator *old_allocator = server.allocator;
	struct wlr_allocator *old_render_allocator = server.render_allocator;
	server.renderer = renderer;
	server.allocator = allocator;
	server.render_allocator = create_render_allocator(renderer);

	wl_list_remove(&server.renderer_lost.link);
	wl_signal_add(&server.renderer->events.lost, &server.renderer_lost);

	wlr_compositor_set_renderer(server.compositor, renderer);

	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		wlr_output_init_render(output->wlr_output,
			server.allocator, server.renderer);
	}

	reload_config_and_theme();

	magnifier_reset();

	wlr_allocator_destroy(old_allocator);
	wlr_renderer_destroy(old_renderer);
	if (old_render_allocator) {
		wlr_allocator_destroy(old_render_allocator);
	}
}

static void
handle_toplevel_capture_source_destroy(struct wl_listener *listener, void *data)
{
	struct view *view = wl_container_of(listener, view, capture.on_capture_source_destroy);
	assert(view->capture.source);
	view->capture.source = NULL;
	wl_list_remove(&listener->link);
	wl_list_init(&listener->link);
}

static void
handle_toplevel_capture_request(struct wl_listener *listener, void *data)
{
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *request = data;
	struct view *view = request->toplevel_handle->data;
	assert(view);
	wlr_log(WLR_INFO, "Capturing toplevel %s", view->app_id);

	if (!view->capture.source) {
		view->capture.source = wlr_ext_image_capture_source_v1_create_with_scene_node(
			&view->capture.scene->tree.node, server.wl_event_loop,
			server.allocator, server.renderer);
		assert(view->capture.source);

		view->capture.on_capture_source_destroy.notify =
			handle_toplevel_capture_source_destroy;
		wl_signal_add(&view->capture.source->events.destroy,
			&view->capture.on_capture_source_destroy);
	}
	wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
		request, view->capture.source);
}

void
server_init(void)
{
	server.primary_client_pid = -1;
	server.wl_display = wl_display_create();
	if (!server.wl_display) {
		wlr_log(WLR_ERROR, "cannot allocate a wayland display");
		exit(EXIT_FAILURE);
	}
	/* Increase max client buffer size to make slow clients less likely to terminate  */
	wl_display_set_default_max_buffer_size(server.wl_display, 1024 * 1024);

	wl_display_set_global_filter(server.wl_display, server_global_filter, NULL);
	server.wl_event_loop = wl_display_get_event_loop(server.wl_display);

	wlr_fixes_create(server.wl_display, 1);

	/* Catch signals */
	server.sighup_source = wl_event_loop_add_signal(
		server.wl_event_loop, SIGHUP, handle_sighup, NULL);
	server.sigint_source = wl_event_loop_add_signal(
		server.wl_event_loop, SIGINT, handle_sigterm, server.wl_display);
	server.sigterm_source = wl_event_loop_add_signal(
		server.wl_event_loop, SIGTERM, handle_sigterm, server.wl_display);
	server.sigchld_source = wl_event_loop_add_signal(
		server.wl_event_loop, SIGCHLD, handle_sigchld, NULL);
	server.sigusr1_source = wl_event_loop_add_signal(
		server.wl_event_loop, SIGUSR1, handle_sigusr1, NULL);
	rc_watch_init();

	/*
	 * Prevent wayland clients that request the X11 clipboard but closing
	 * their read fd prematurely to crash labwc because of the unhandled
	 * SIGPIPE signal. It is caused by wlroots trying to write the X11
	 * clipboard data to the closed fd of the wayland client.
	 * See https://github.com/labwc/labwc/issues/890#issuecomment-1524962995
	 * for a reproducer involving xclip and wl-paste | head -c 1.
	 */
	signal(SIGPIPE, SIG_IGN);

	/*
	 * The backend is a feature which abstracts the underlying input and
	 * output hardware. The autocreate option will choose the most suitable
	 * backend based on the current environment, such as opening an x11
	 * window if an x11 server is running.
	 */
	choose_gpus();
	server.backend = wlr_backend_autocreate(
		server.wl_event_loop, &server.session);
	if (!server.backend) {
		wlr_log(WLR_ERROR, "unable to create backend");
		fprintf(stderr, helpful_seat_error_message);
		exit(EXIT_FAILURE);
	}

	/* Create headless backend to enable adding virtual outputs later on */
	wlr_multi_for_each_backend(server.backend,
		get_headless_backend, &server.headless.backend);

	if (!server.headless.backend) {
		wlr_log(WLR_DEBUG, "manually creating headless backend");
		server.headless.backend = wlr_headless_backend_create(
			server.wl_event_loop);
	} else {
		wlr_log(WLR_DEBUG, "headless backend already exists");
	}

	if (!server.headless.backend) {
		wlr_log(WLR_ERROR, "unable to create headless backend");
		exit(EXIT_FAILURE);
	}
	wlr_multi_backend_add(server.backend, server.headless.backend);

	/*
	 * If we don't populate headless backend with a virtual output (that we
	 * create and immediately destroy), then virtual outputs being added
	 * later do not work properly when overlaid on real output. Content is
	 * drawn on the virtual output, but not drawn on the real output.
	 */
	wlr_output_destroy(wlr_headless_add_output(server.headless.backend, 0, 0));

	/*
	 * Autocreates a renderer, either Pixman, GLES2 or Vulkan for us. The
	 * user can also specify a renderer using the WLR_RENDERER env var.
	 * The renderer is responsible for defining the various pixel formats it
	 * supports for shared memory, this configures that for clients.
	 */
	/*
	 * SceneFX needs its own GLES2 based renderer: the scene-graph
	 * (blur, shadows, rounded corners) renders through it. An
	 * autocreated pixman/vulkan renderer cannot be used.
	 */
	server.renderer = fx_renderer_create(server.backend);
	if (!server.renderer) {
		wlr_log(WLR_ERROR, "unable to create SceneFX fx renderer "
			"(GLES2 + DRM render node required)");
		exit(EXIT_FAILURE);
	}

	server.renderer_lost.notify = handle_renderer_lost;
	wl_signal_add(&server.renderer->events.lost, &server.renderer_lost);

	if (!wlr_renderer_init_wl_shm(server.renderer, server.wl_display)) {
		wlr_log(WLR_ERROR, "Failed to initialize shared memory pool");
		exit(EXIT_FAILURE);
	}

	if (wlr_renderer_get_texture_formats(
			server.renderer, WLR_BUFFER_CAP_DMABUF)) {
		if (wlr_renderer_get_drm_fd(server.renderer) >= 0) {
			wlr_drm_create(server.wl_display, server.renderer);
		}
		server.linux_dmabuf = wlr_linux_dmabuf_v1_create_with_renderer(
			server.wl_display,
			LAB_WLR_LINUX_DMABUF_VERSION,
			server.renderer);
	} else {
		wlr_log(WLR_DEBUG, "unable to initialize dmabuf");
	}

	if (wlr_renderer_get_drm_fd(server.renderer) >= 0 &&
			server.renderer->features.timeline &&
			server.backend->features.timeline) {
		wlr_linux_drm_syncobj_manager_v1_create(server.wl_display, 1,
			wlr_renderer_get_drm_fd(server.renderer));
	}

	/*
	 * Autocreates an allocator for us. The allocator is the bridge between
	 * the renderer and the backend. It handles the buffer creation,
	 * allowing wlroots to render onto the screen
	 */
	server.allocator = wlr_allocator_autocreate(
		server.backend, server.renderer);
	if (!server.allocator) {
		wlr_log(WLR_ERROR, "unable to create allocator");
		exit(EXIT_FAILURE);
	}
	server.render_allocator = create_render_allocator(server.renderer);

	wl_list_init(&server.views);
	wl_list_init(&server.focus_order);
	wl_list_init(&server.unmanaged_surfaces);
	wl_list_init(&server.cycle.views);
	wl_list_init(&server.cycle.osd_outputs);

	server.scene = wlr_scene_create();
	die_if_null(server.scene);

	server.direct_scanout_enabled = server.scene->WLR_PRIVATE.direct_scanout;

	/*
	 * The order in which the scene-trees below are created determines the
	 * z-order for nodes which cover the whole work-area.  For per-output
	 * scene-trees, see handle_new_output() in src/output.c
	 *
	 * | Scene Tree                         | Description
	 * | ---------------------------------- | -------------------------------------
	 * | output->session_lock_tree          | session lock surfaces (e.g. swaylock)
	 * | output->cycle_osd_tree             | window switcher's on-screen display
	 * | server.cycle_preview_tree         | window switcher's previewed window
	 * | server.menu_tree                  | labwc's server-side menus
	 * | output->layer_popup_tree           | xdg popups on layer surfaces
	 * | output->layer_tree[3]              | overlay layer surfaces (e.g. rofi)
	 * | output->layer_tree[2]              | top layer surfaces (e.g. waybar)
	 * | server.unmanaged_tree             | unmanaged X11 surfaces (e.g. dmenu)
	 * | server.xdg_popup_tree             | xdg popups on xdg windows
	 * | server.workspace_tree             |
	 * | + workspace->tree                  |
	 * |   + workspace->view_trees[1]       | always-on-top xdg/X11 windows
	 * |   + workspace->view_trees[0]       | normal xdg/X11 windows (e.g. firefox)
	 * |   + workspace->view_trees[2]       | always-on-bottom xdg/X11 windows
	 * | output->layer_tree[1]              | bottom layer surfaces
	 * | output->layer_tree[0]              | background layer surfaces (e.g. swaybg)
	 */

	if (server.renderer->features.input_color_transform) {
		const enum wp_color_manager_v1_render_intent render_intents[] = {
			WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL,
		};
		size_t transfer_functions_len = 0;
		enum wp_color_manager_v1_transfer_function *transfer_functions =
			wlr_color_manager_v1_transfer_function_list_from_renderer(
				server.renderer, &transfer_functions_len);

		size_t primaries_len = 0;
		enum wp_color_manager_v1_primaries *primaries =
			wlr_color_manager_v1_primaries_list_from_renderer(
				server.renderer, &primaries_len);

		struct wlr_color_manager_v1 *cm = wlr_color_manager_v1_create(
			server.wl_display, 2, &(struct wlr_color_manager_v1_options){
				.features = {
					.parametric = true,
					.set_mastering_display_primaries = true,
				},
				.render_intents = render_intents,
				.render_intents_len = ARRAY_SIZE(render_intents),
				.transfer_functions = transfer_functions,
				.transfer_functions_len = transfer_functions_len,
				.primaries = primaries,
				.primaries_len = primaries_len,
			});

		free(transfer_functions);
		free(primaries);

		if (cm) {
			wlr_scene_set_color_manager_v1(server.scene, cm);
		} else {
			wlr_log(WLR_ERROR, "unable to create color manager");
		}
	}

	wlr_color_representation_manager_v1_create_with_renderer(
		server.wl_display, 1, server.renderer);

	server.workspace_tree = lab_wlr_scene_tree_create(&server.scene->tree);
	server.view_animation_tree = lab_wlr_scene_tree_create(&server.scene->tree);
	server.xdg_popup_tree = lab_wlr_scene_tree_create(&server.scene->tree);
#if HAVE_XWAYLAND
	// Creating/setting this is harmless when xwayland support is built-in
	// but xwayland could not be successfully started.
	server.unmanaged_tree = lab_wlr_scene_tree_create(&server.scene->tree);
#endif
	server.pip_tree = lab_wlr_scene_tree_create(&server.scene->tree);
	server.menu_tree = lab_wlr_scene_tree_create(&server.scene->tree);
	server.cycle_preview_tree = lab_wlr_scene_tree_create(&server.scene->tree);

	workspaces_init();

	output_init();

	/*
	 * Create some hands-off wlroots interfaces. The compositor is
	 * necessary for clients to allocate surfaces and the data device
	 * manager handles the clipboard. Each of these wlroots interfaces has
	 * room for you to dig your fingers in and play with their behavior if
	 * you want.
	 */
	server.compositor = wlr_compositor_create(server.wl_display,
		LAB_WLR_COMPOSITOR_VERSION, server.renderer);
	if (!server.compositor) {
		wlr_log(WLR_ERROR, "unable to create the wlroots compositor");
		exit(EXIT_FAILURE);
	}
	wlr_subcompositor_create(server.wl_display);

	struct wlr_data_device_manager *device_manager = NULL;
	device_manager = wlr_data_device_manager_create(server.wl_display);
	if (!device_manager) {
		wlr_log(WLR_ERROR, "unable to create data device manager");
		exit(EXIT_FAILURE);
	}

	/*
	 * Empirically, primary selection doesn't work with Gtk apps unless the
	 * device manager is one of the earliest globals to be advertised. All
	 * credit to Wayfire for discovering this, though their symptoms
	 * (crash) are not the same as ours (silently does nothing). When adding
	 * more globals above this line it would be as well to check that
	 * middle-button paste still works with any Gtk app of your choice
	 *
	 * https://wayfire.org/2020/08/04/Wayfire-0-5.html
	 */
	if (rc.primary_selection) {
		wlr_primary_selection_v1_device_manager_create(server.wl_display);
	}

	server.input_method_manager = wlr_input_method_manager_v2_create(
		server.wl_display);
	server.text_input_manager = wlr_text_input_manager_v3_create(
		server.wl_display);
	seat_init();
	xdg_shell_init();
	kde_server_decoration_init();
	xdg_server_decoration_init();

	struct wlr_presentation *presentation = wlr_presentation_create(
		server.wl_display, server.backend,
		LAB_WLR_PRESENTATION_TIME_VERSION);
	if (!presentation) {
		wlr_log(WLR_ERROR, "unable to create presentation interface");
		exit(EXIT_FAILURE);
	}
	if (server.linux_dmabuf) {
		wlr_scene_set_linux_dmabuf_v1(server.scene, server.linux_dmabuf);
	}

	wlr_export_dmabuf_manager_v1_create(server.wl_display);
	wlr_screencopy_manager_v1_create(server.wl_display);
	wlr_ext_image_copy_capture_manager_v1_create(server.wl_display, 1);
	wlr_ext_output_image_capture_source_manager_v1_create(server.wl_display, 1);

	server.toplevel_capture.manager =
		wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(
			server.wl_display, 1);
	if (server.toplevel_capture.manager) {
		server.toplevel_capture.on.new_request.notify = handle_toplevel_capture_request;
		wl_signal_add(&server.toplevel_capture.manager->events.new_request,
			&server.toplevel_capture.on.new_request);
	} else {
		/* Allow safe removal on shutdown */
		wl_list_init(&server.toplevel_capture.on.new_request.link);
	}

	wlr_data_control_manager_v1_create(server.wl_display);
	wlr_ext_data_control_manager_v1_create(server.wl_display,
		LAB_EXT_DATA_CONTROL_VERSION);
	server.security_context_manager_v1 =
		wlr_security_context_manager_v1_create(server.wl_display);
	wlr_viewporter_create(server.wl_display);
	wlr_single_pixel_buffer_manager_v1_create(server.wl_display);
	wlr_fractional_scale_manager_v1_create(server.wl_display,
		LAB_WLR_FRACTIONAL_SCALE_V1_VERSION);

	idle_manager_create(server.wl_display);

	server.relative_pointer_manager = wlr_relative_pointer_manager_v1_create(
		server.wl_display);
	server.constraints = wlr_pointer_constraints_v1_create(
		server.wl_display);

	server.new_constraint.notify = create_constraint;
	wl_signal_add(&server.constraints->events.new_constraint,
		&server.new_constraint);

	server.foreign_toplevel_manager =
		wlr_foreign_toplevel_manager_v1_create(server.wl_display);

	server.foreign_toplevel_list =
		wlr_ext_foreign_toplevel_list_v1_create(
			server.wl_display, LAB_EXT_FOREIGN_TOPLEVEL_LIST_VERSION);

	singularity_preview_init();
	singularity_pip_init();
	singularity_projection_init();
	singularity_tiling_init();
	singularity_snap_init();
	singularity_gesture_init();
	singularity_blur_init();
	singularity_key_hold_init();
	singularity_pulse_init();
	singularity_input_share_init();
	singularity_motion_init();
	singularity_stage_init();
	singularity_process_init();
	app_pause_init();
	background_apps_init();

	wlr_alpha_modifier_v1_create(server.wl_display);

	session_lock_init();

	/*
	 * ext-background-effect-v1: advertise blur support so clients can
	 * attach a blur region to their surfaces (see labwc/labwc #3391).
	 * The blur is rendered by SceneFX (wlr_scene_blur nodes); its
	 * parameters are read from the <blur> section of rc.xml.
	 */
	server.background_effect = background_effect_create(
		server.wl_display,
		EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR);
	background_effect_reconfigure();
	custom_shaders_reconfigure();
	atmosphere_init();

#if WLR_HAS_DRM_BACKEND
	server.drm_lease_manager = wlr_drm_lease_v1_manager_create(
		server.wl_display, server.backend);
	if (server.drm_lease_manager) {
		server.drm_lease_request.notify = handle_drm_lease_request;
		wl_signal_add(&server.drm_lease_manager->events.request,
				&server.drm_lease_request);
	} else {
		wlr_log(WLR_DEBUG, "Failed to create wlr_drm_lease_device_v1");
		wlr_log(WLR_INFO, "VR will not be available");
	}
#endif

	server.output_power_manager_v1 =
		wlr_output_power_manager_v1_create(server.wl_display);
	server.output_power_manager_set_mode.notify =
		handle_output_power_manager_set_mode;
	wl_signal_add(&server.output_power_manager_v1->events.set_mode,
		&server.output_power_manager_set_mode);

	server.tearing_control = wlr_tearing_control_manager_v1_create(server.wl_display, 1);
	server.tearing_new_object.notify = handle_tearing_new_object;
	wl_signal_add(&server.tearing_control->events.new_object, &server.tearing_new_object);

	server.tablet_manager = wlr_tablet_v2_create(server.wl_display);

	layers_init();
	a11y_init();

	/* These get cleaned up automatically on display destroy */
	struct wlr_xdg_foreign_registry *registry =
		wlr_xdg_foreign_registry_create(server.wl_display);
	wlr_xdg_foreign_v1_create(server.wl_display, registry);
	wlr_xdg_foreign_v2_create(server.wl_display, registry);

#if HAVE_LIBSFDO
	desktop_entry_init();
#endif

#if HAVE_XWAYLAND
	xwayland_server_init(server.compositor);
#endif
	wl_event_loop_add_idle(server.wl_event_loop, nag_show_callback, NULL);
}

void
server_start(void)
{
	/* Add a Unix socket to the Wayland display. */
	const char *socket = wl_display_add_socket_auto(server.wl_display);
	if (!socket) {
		wlr_log_errno(WLR_ERROR, "unable to open wayland socket");
		exit(EXIT_FAILURE);
	}
	tablet_state_set_socket(socket);

	/*
	 * Start the backend. This will enumerate outputs and inputs, become
	 * the DRM master, etc
	 */
	if (!wlr_backend_start(server.backend)) {
		wlr_log(WLR_ERROR, "unable to start the wlroots backend");
		exit(EXIT_FAILURE);
	}

	/* Potentially set up the initial fallback output */
	output_virtual_update_fallback();
	tablet_state_write(&server.seat);

	if (setenv("WAYLAND_DISPLAY", socket, true) < 0) {
		wlr_log_errno(WLR_ERROR, "unable to set WAYLAND_DISPLAY");
	} else {
		wlr_log(WLR_DEBUG, "WAYLAND_DISPLAY=%s", socket);
	}
	output_color_write_state();
}

void
server_finish(void)
{
	app_pause_finish();
	background_apps_finish();
	tablet_state_remove();
	custom_shaders_finish();
	atmosphere_finish();
#if HAVE_XWAYLAND
	xwayland_server_finish();
#endif
#if HAVE_LIBSFDO
	desktop_entry_finish();
#endif
	wl_event_source_remove(server.sighup_source);
	wl_event_source_remove(server.sigint_source);
	wl_event_source_remove(server.sigterm_source);
	wl_event_source_remove(server.sigchld_source);
	wl_event_source_remove(server.sigusr1_source);

	wl_display_destroy_clients(server.wl_display);
	singularity_pip_finish();
	singularity_projection_finish();

	nag_finish();
	seat_finish();
	a11y_finish();
	output_finish();
	xdg_shell_finish();
	layers_finish();
	kde_server_decoration_finish();
	xdg_server_decoration_finish();
	wl_list_remove(&server.new_constraint.link);
	wl_list_remove(&server.output_power_manager_set_mode.link);
	wl_list_remove(&server.tearing_new_object.link);
	if (server.drm_lease_request.notify) {
		wl_list_remove(&server.drm_lease_request.link);
		server.drm_lease_request.notify = NULL;
	}

	wl_list_remove(&server.toplevel_capture.on.new_request.link);

	wlr_backend_destroy(server.backend);
	wlr_allocator_destroy(server.allocator);

	wl_list_remove(&server.renderer_lost.link);
	wlr_renderer_destroy(server.renderer);
	if (server.render_allocator) {
		wlr_allocator_destroy(server.render_allocator);
	}

	workspaces_destroy();
	wlr_scene_node_destroy(&server.scene->tree.node);

	wl_display_destroy(server.wl_display);
}
