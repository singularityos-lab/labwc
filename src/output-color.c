// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include "config.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if HAVE_LCMS2
#include <lcms2.h>
#endif
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include "color-filter.h"
#include "common/mem.h"
#include "common/scene-helpers.h"
#include "labwc.h"
#include "output.h"
#include "output-config.h"

#define LUT_SIZE OUTPUT_COLOR_LUT_SIZE
#define LUT_BYTES (LUT_SIZE * LUT_SIZE * LUT_SIZE * 3)

static bool
read_file(const char *path, void **data, size_t *size)
{
	/* The path comes from the session, which may name a pipe */
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
	if (fd < 0) {
		return false;
	}
	struct stat st;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)
			|| st.st_size <= 128 || st.st_size >= 16 * 1024 * 1024) {
		close(fd);
		return false;
	}
	uint8_t *bytes = xmalloc(st.st_size);
	size_t done = 0;
	while (done < (size_t)st.st_size) {
		ssize_t got = read(fd, bytes + done, st.st_size - done);
		if (got <= 0) {
			break;
		}
		done += got;
	}
	close(fd);
	if (done != (size_t)st.st_size) {
		free(bytes);
		return false;
	}
	*data = bytes;
	*size = done;
	return true;
}

#if HAVE_LCMS2
/*
 * Samples the way from sRGB to the display on a grid. Every value has sixteen
 * bits, the high bytes in the first half and the low bytes in the second.
 */
static uint8_t *
create_lut(const void *data, size_t size)
{
	uint8_t *lut = NULL;
	cmsHTRANSFORM transform = NULL;
	cmsContext context = cmsCreateContext(NULL, NULL);
	if (!context) {
		return NULL;
	}
	cmsHPROFILE display = cmsOpenProfileFromMemTHR(context, data, size);
	cmsHPROFILE srgb = cmsCreate_sRGBProfileTHR(context);
	if (!display || !srgb || cmsGetColorSpace(display) != cmsSigRgbData
			|| (cmsGetDeviceClass(display) != cmsSigDisplayClass
			&& cmsGetDeviceClass(display) != cmsSigColorSpaceClass)) {
		goto out;
	}
	transform = cmsCreateTransformTHR(context, srgb, TYPE_RGB_FLT,
		display, TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC,
		cmsFLAGS_BLACKPOINTCOMPENSATION | cmsFLAGS_NOCACHE);
	if (!transform) {
		goto out;
	}

	cmsToneCurve **calibration = cmsReadTag(display, cmsSigVcgtTag);
	lut = xmalloc(LUT_BYTES * 2);
	size_t at = 0;
	for (int g = 0; g < LUT_SIZE; g++) {
		for (int b = 0; b < LUT_SIZE; b++) {
			for (int r = 0; r < LUT_SIZE; r++) {
				float in[3] = {
					r / (float)(LUT_SIZE - 1),
					g / (float)(LUT_SIZE - 1),
					b / (float)(LUT_SIZE - 1),
				};
				float out[3];
				cmsDoTransform(transform, in, out, 1);
				for (int i = 0; i < 3; i++) {
					float value = out[i];
					if (calibration && calibration[i]) {
						value = cmsEvalToneCurveFloat(
							calibration[i], value);
					}
					value = value >= 1.0f ? 1.0f
						: value > 0.0f ? value : 0.0f;
					uint16_t wide = value * 65535.0f + 0.5f;
					lut[at] = wide >> 8;
					lut[LUT_BYTES + at] = wide & 0xff;
					at++;
				}
			}
		}
	}

out:
	if (transform) {
		cmsDeleteTransform(transform);
	}
	if (srgb) {
		cmsCloseProfile(srgb);
	}
	if (display) {
		cmsCloseProfile(display);
	}
	cmsDeleteContext(context);
	return lut;
}
#else
static uint8_t *
create_lut(const void *data, size_t size)
{
	return NULL;
}
#endif

static bool
profiles_supported(void)
{
	return HAVE_LCMS2 && color_filter_on_gpu();
}

void
output_color_release(struct output *output)
{
	zfree(output->icc_lut);
	output->icc_lut_serial = 0;
	zfree(output->icc_path);
	output->icc_error = NULL;
}

void
output_color_load_profile(struct output *output)
{
	static uint32_t serial;
	const struct output_config *config =
		output_config_find(output->wlr_output->name);
	const char *path = config ? config->icc_profile : NULL;
	if (path && output->icc_path && !strcmp(path, output->icc_path)
			&& (output->icc_lut || output->icc_error)) {
		return;
	}
	output_color_release(output);
	if (!path) {
		return;
	}
	output->icc_path = xstrdup(path);
	if (!profiles_supported()) {
		output->icc_error = "renderer does not support color profiles";
		wlr_log(WLR_INFO, "Cannot apply color profile on output %s: %s",
			output->wlr_output->name, output->icc_error);
		return;
	}
	void *data = NULL;
	size_t size = 0;
	if (!read_file(path, &data, &size)) {
		output->icc_error = "profile file cannot be read";
		wlr_log(WLR_ERROR, "Cannot read color profile %s", path);
		return;
	}
	output->icc_lut = create_lut(data, size);
	free(data);
	if (!output->icc_lut) {
		output->icc_error = "profile is not a valid display profile";
		wlr_log(WLR_ERROR, "Invalid color profile %s", path);
		return;
	}
	output->icc_lut_serial = ++serial;
	wlr_log(WLR_INFO, "Applied color profile %s on output %s",
		path, output->wlr_output->name);
}

const uint8_t *
output_color_lut(struct output *output)
{
	if (!output || !output->icc_lut) {
		return NULL;
	}
	if (output->pending.committed & WLR_OUTPUT_STATE_IMAGE_DESCRIPTION) {
		if (output->pending.image_description) {
			return NULL;
		}
	} else if (output->wlr_output->image_description) {
		return NULL;
	}
	return output->icc_lut;
}

bool
output_color_any_profile(void)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (output->icc_lut) {
			return true;
		}
	}
	return false;
}

void
output_color_reconfigure(void)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (!output->wlr_output->enabled) {
			continue;
		}
		uint32_t before = output->icc_lut_serial;
		output_color_load_profile(output);
		output_state_setup_hdr(output, false);
		if (output->icc_lut_serial != before && output->scene_output) {
			lab_wlr_scene_output_damage_whole(output->scene_output);
		}
		wlr_output_schedule_frame(output->wlr_output);
	}
	color_filter_update_direct_scanout();
	output_color_write_state();
}

static const char *
yes_no(bool value)
{
	return value ? "true" : "false";
}

void
output_color_write_state(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	const char *socket = getenv("WAYLAND_DISPLAY");
	if (!runtime || !socket || strchr(socket, '/')) {
		return;
	}
	char path[4096], tmp[4200];
	snprintf(path, sizeof(path), "%s/labwc-color-%s.ini", runtime, socket);
	snprintf(tmp, sizeof(tmp), "%s.%d", path, (int)getpid());
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return;
	}
	bool icc_capable = profiles_supported();
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		const struct output_config *config =
			output_config_find(output->wlr_output->name);
		fprintf(f, "[%s]\n", output->wlr_output->name);
		fprintf(f, "HdrSupported=%s\n", yes_no(output->hdr_supported));
		fprintf(f, "HdrReason=%s\n", output->hdr_unsupported_reason
			? output->hdr_unsupported_reason : "");
		fprintf(f, "HdrActive=%s\n", yes_no(output->hdr_active));
		fprintf(f, "SdrBrightnessSupported=false\n");
		fprintf(f, "SdrBrightness=%d\n",
			config && config->sdr_brightness ? config->sdr_brightness : 203);
		fprintf(f, "IccSupported=%s\n", yes_no(icc_capable));
		fprintf(f, "IccProfile=%s\n", output->icc_path ? output->icc_path : "");
		fprintf(f, "IccActive=%s\n", yes_no(output->icc_lut != NULL));
		fprintf(f, "IccError=%s\n\n", output->icc_error ? output->icc_error : "");
	}
	fclose(f);
	if (rename(tmp, path) != 0) {
		unlink(tmp);
	}
}
