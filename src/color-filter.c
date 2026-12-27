// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"
#include "color-filter.h"
#include <drm_fourcc.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/util/box.h>
#include <wlr/util/log.h>
#include "common/scene-helpers.h"
#include "config/rcxml.h"
#include "labwc.h"
#include "magnifier.h"
#include "output.h"

#if HAVE_GLES2
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <wlr/render/egl.h>
#include <wlr/render/gles2.h>
#endif

const float color_filter_invert[12] = {
	-1, 0, 0, 1,
	0, -1, 0, 1,
	0, 0, -1, 1,
};

const float color_filter_invert_lightness[12] = {
	0.574f, -1.430f, -0.144f, 1,
	-0.426f, -0.430f, -0.144f, 1,
	-0.426f, -1.430f, 0.856f, 1,
};

static const float grayscale[12] = {
	0.2126f, 0.7152f, 0.0722f, 0,
	0.2126f, 0.7152f, 0.0722f, 0,
	0.2126f, 0.7152f, 0.0722f, 0,
};

static const float rgb_to_lms[9] = {
	17.8824f, 43.5161f, 4.11935f,
	3.45565f, 27.1554f, 3.86714f,
	0.0299566f, 0.184309f, 1.46709f,
};

static const float lms_to_rgb[9] = {
	0.0809444479f, -0.130504409f, 0.116721066f,
	-0.0102485335f, 0.0540193266f, -0.113614708f,
	-0.000365296938f, -0.00412161469f, 0.693511405f,
};

static const float protanopia[9] = {
	0, 2.02344f, -2.52581f,
	0, 1, 0,
	0, 0, 1,
};

static const float deuteranopia[9] = {
	1, 0, 0,
	0.494207f, 0, 1.24827f,
	0, 0, 1,
};

static const float tritanopia[9] = {
	1, 0, 0,
	0, 1, 0,
	-0.395913f, 0.801109f, 0,
};

static const float error_shift[9] = {
	0, 0, 0,
	0.7f, 1, 0,
	0.7f, 0, 1,
};

static float active_matrix[12];
static bool active;

static void
multiply(float out[static 9], const float a[static 9], const float b[static 9])
{
	float result[9];
	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) {
			result[row * 3 + col] = a[row * 3] * b[col]
				+ a[row * 3 + 1] * b[3 + col]
				+ a[row * 3 + 2] * b[6 + col];
		}
	}
	memcpy(out, result, sizeof(result));
}

static void
build_correction(float out[static 12], const float simulation[static 9])
{
	float sim[9];
	multiply(sim, simulation, rgb_to_lms);
	multiply(sim, lms_to_rgb, sim);

	float error[9];
	for (int i = 0; i < 9; i++) {
		error[i] = (i % 4 == 0 ? 1.0f : 0.0f) - sim[i];
	}
	float shift[9];
	multiply(shift, error_shift, error);

	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) {
			out[row * 4 + col] = (row == col ? 1.0f : 0.0f)
				+ shift[row * 3 + col];
		}
		out[row * 4 + 3] = 0;
	}
}

static void
damage_all_outputs(void)
{
	struct output *output;
	wl_list_for_each(output, &server.outputs, link) {
		if (output->scene_output) {
			lab_wlr_scene_output_damage_whole(output->scene_output);
			wlr_output_schedule_frame(output->wlr_output);
		}
	}
}

/* Runs when the filter, a color profile or the magnifier turns on or off */
void
color_filter_update_direct_scanout(void)
{
	bool colors_change = active || output_color_any_profile();
	server.scene->WLR_PRIVATE.direct_scanout = server.direct_scanout_enabled
		&& !colors_change && !magnifier_is_enabled();
	if (colors_change) {
		damage_all_outputs();
	}
}

void
color_filter_reconfigure(void)
{
	static enum a11y_color_filter current = LAB_A11Y_COLOR_FILTER_NONE;
	if (current == rc.color_filter) {
		return;
	}
	current = rc.color_filter;
	active = true;
	switch (rc.color_filter) {
	case LAB_A11Y_COLOR_FILTER_INVERT:
		memcpy(active_matrix, color_filter_invert, sizeof(active_matrix));
		break;
	case LAB_A11Y_COLOR_FILTER_GRAYSCALE:
		memcpy(active_matrix, grayscale, sizeof(active_matrix));
		break;
	case LAB_A11Y_COLOR_FILTER_PROTANOPIA:
		build_correction(active_matrix, protanopia);
		break;
	case LAB_A11Y_COLOR_FILTER_DEUTERANOPIA:
		build_correction(active_matrix, deuteranopia);
		break;
	case LAB_A11Y_COLOR_FILTER_TRITANOPIA:
		build_correction(active_matrix, tritanopia);
		break;
	default:
		active = false;
		break;
	}
	color_filter_update_direct_scanout();
	damage_all_outputs();
}

static bool
format_is_8888(uint32_t format, bool *swap_rb)
{
	switch (format) {
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		*swap_rb = true;
		return true;
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XBGR8888:
		*swap_rb = false;
		return true;
	default:
		return false;
	}
}

static uint8_t
clamp_channel(float value)
{
	if (value <= 0.0f) {
		return 0;
	}
	if (value >= 1.0f) {
		return 255;
	}
	return (uint8_t)(value * 255.0f + 0.5f);
}

static void
apply_cpu(struct wlr_buffer *buffer, const struct wlr_box *box,
		const float m[static 12])
{
	struct wlr_texture *source = wlr_texture_from_buffer(server.renderer, buffer);
	if (!source) {
		return;
	}
	uint32_t format = wlr_texture_preferred_read_format(source);
	bool swap_rb;
	if (!format_is_8888(format, &swap_rb)) {
		wlr_log(WLR_ERROR, "color filter: unsupported read format 0x%08x",
			format);
		wlr_texture_destroy(source);
		return;
	}

	uint32_t stride = box->width * 4;
	uint8_t *data = malloc((size_t)stride * box->height);
	if (!data) {
		wlr_texture_destroy(source);
		return;
	}
	bool ok = wlr_texture_read_pixels(source,
		&(struct wlr_texture_read_pixels_options){
			.data = data,
			.format = format,
			.stride = stride,
			.src_box = *box,
		});
	wlr_texture_destroy(source);
	if (!ok) {
		free(data);
		return;
	}

	int r_index = swap_rb ? 2 : 0;
	int b_index = swap_rb ? 0 : 2;
	size_t pixels = (size_t)box->width * box->height;
	for (size_t i = 0; i < pixels; i++) {
		uint8_t *px = data + i * 4;
		float r = px[r_index] / 255.0f;
		float g = px[1] / 255.0f;
		float b = px[b_index] / 255.0f;
		px[r_index] = clamp_channel(m[0] * r + m[1] * g + m[2] * b + m[3]);
		px[1] = clamp_channel(m[4] * r + m[5] * g + m[6] * b + m[7]);
		px[b_index] = clamp_channel(m[8] * r + m[9] * g + m[10] * b + m[11]);
	}

	struct wlr_texture *filtered = wlr_texture_from_pixels(server.renderer,
		format, stride, box->width, box->height, data);
	free(data);
	if (!filtered) {
		return;
	}
	struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(
		server.renderer, buffer, NULL);
	if (pass) {
		wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
			.texture = filtered,
			.dst_box = *box,
			.blend_mode = WLR_RENDER_BLEND_MODE_NONE,
		});
		wlr_render_pass_submit(pass);
	}
	wlr_texture_destroy(filtered);
}

#if HAVE_GLES2
#define TEXT_OF(value) #value
#define TEXT(value) TEXT_OF(value)

static const char vertex_source[] =
	"attribute vec2 pos;\n"
	"uniform vec2 scale;\n"
	"varying vec2 uv;\n"
	"void main() {\n"
	"	uv = pos * scale;\n"
	"	gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

static const char fragment_source[] =
	"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
	"precision highp float;\n"
	"#else\n"
	"precision mediump float;\n"
	"#endif\n"
	"uniform sampler2D tex;\n"
	"uniform mat3 matrix;\n"
	"uniform vec3 offset;\n"
	"varying vec2 uv;\n"
	"#ifdef PROFILE\n"
	"#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
	"uniform highp sampler2D lut_high;\n"
	"uniform highp sampler2D lut_low;\n"
	"#else\n"
	"uniform mediump sampler2D lut_high;\n"
	"uniform mediump sampler2D lut_low;\n"
	"#endif\n"
	"const float size = " TEXT(OUTPUT_COLOR_LUT_SIZE) ".0;\n"
	"vec3 grid(vec2 at) {\n"
	"	return texture2D(lut_high, at).rgb * (65280.0 / 65535.0)\n"
	"		+ texture2D(lut_low, at).rgb * (255.0 / 65535.0);\n"
	"}\n"
	"vec3 profile(vec3 color) {\n"
	"	vec3 at = color * (size - 1.0);\n"
	"	float slice = min(floor(at.b), size - 2.0);\n"
	"	vec2 place = vec2((slice * size + at.r + 0.5) / (size * size),\n"
	"		(at.g + 0.5) / size);\n"
	"	return mix(grid(place), grid(place + vec2(1.0 / size, 0.0)), at.b - slice);\n"
	"}\n"
	"#endif\n"
	"void main() {\n"
	"	vec3 color = clamp(matrix * texture2D(tex, uv).rgb + offset, 0.0, 1.0);\n"
	"#ifdef PROFILE\n"
	"	color = profile(color);\n"
	"#endif\n"
	"	gl_FragColor = vec4(color, 1.0);\n"
	"}\n";

struct filter_program {
	GLuint id;
	GLint pos;
	GLint scale;
	GLint tex;
	GLint matrix;
	GLint offset;
	GLint lut_high;
	GLint lut_low;
};

static struct {
	bool failed;
	bool software;
	struct filter_program plain;
	struct filter_program profile;
	GLuint texture;
	int width;
	int height;
	GLuint lut[2];
	uint32_t lut_serial;
} gl;

static struct wlr_egl *
renderer_egl(void)
{
	if (fx_renderer_is(server.renderer)) {
		return fx_renderer_get_egl(server.renderer);
	}
	if (wlr_renderer_is_gles2(server.renderer)) {
		return wlr_gles2_renderer_get_egl(server.renderer);
	}
	return NULL;
}

static GLuint
buffer_fbo(struct wlr_buffer *buffer)
{
	return fx_renderer_is(server.renderer)
		? fx_renderer_get_buffer_fbo(server.renderer, buffer)
		: wlr_gles2_renderer_get_buffer_fbo(server.renderer, buffer);
}

static GLuint
compile_shader(GLenum type, const char *prefix, const char *source)
{
	GLuint shader = glCreateShader(type);
	const char *sources[] = { prefix, source };
	glShaderSource(shader, 2, sources, NULL);
	glCompileShader(shader);
	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512] = "";
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		wlr_log(WLR_ERROR, "color filter: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

static bool
link_program(struct filter_program *program, const char *prefix)
{
	if (program->id) {
		return true;
	}
	GLuint vs = compile_shader(GL_VERTEX_SHADER, "", vertex_source);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, prefix, fragment_source);
	if (!vs || !fs) {
		glDeleteShader(vs);
		glDeleteShader(fs);
		return false;
	}
	GLuint id = glCreateProgram();
	glAttachShader(id, vs);
	glAttachShader(id, fs);
	glLinkProgram(id);
	glDeleteShader(vs);
	glDeleteShader(fs);
	GLint ok = GL_FALSE;
	glGetProgramiv(id, GL_LINK_STATUS, &ok);
	if (!ok) {
		glDeleteProgram(id);
		return false;
	}
	program->id = id;
	program->pos = glGetAttribLocation(id, "pos");
	program->scale = glGetUniformLocation(id, "scale");
	program->tex = glGetUniformLocation(id, "tex");
	program->matrix = glGetUniformLocation(id, "matrix");
	program->offset = glGetUniformLocation(id, "offset");
	program->lut_high = glGetUniformLocation(id, "lut_high");
	program->lut_low = glGetUniformLocation(id, "lut_low");
	return true;
}

static void
texture_parameters(GLint filter)
{
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static bool
gl_setup(void)
{
	if (gl.texture) {
		return true;
	}
	if (!link_program(&gl.plain, "")
			|| !link_program(&gl.profile, "#define PROFILE\n")) {
		return false;
	}
	const char *name = (const char *)glGetString(GL_RENDERER);
	gl.software = name && (strstr(name, "llvmpipe") || strstr(name, "softpipe"));
	glGenTextures(1, &gl.texture);
	glGenTextures(2, gl.lut);
	return true;
}

static void
load_lut(const uint8_t *lut, uint32_t serial)
{
	const int size = OUTPUT_COLOR_LUT_SIZE;
	GLint alignment = 4;
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
	for (int half = 0; half < 2; half++) {
		glActiveTexture(GL_TEXTURE1 + half);
		glBindTexture(GL_TEXTURE_2D, gl.lut[half]);
		if (gl.lut_serial == serial) {
			continue;
		}
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, size * size, size, 0,
			GL_RGB, GL_UNSIGNED_BYTE, lut + half * size * size * size * 3);
		texture_parameters(GL_LINEAR);
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
	gl.lut_serial = serial;
}

static bool
apply_gl(struct wlr_buffer *buffer, const pixman_region32_t *region,
		const float m[static 12], const uint8_t *lut, uint32_t lut_serial,
		bool must_finish)
{
	struct wlr_egl *egl = gl.failed ? NULL : renderer_egl();
	if (!egl) {
		return false;
	}
	GLuint fbo = buffer_fbo(buffer);
	if (!fbo) {
		return false;
	}

	EGLDisplay display = wlr_egl_get_display(egl);
	EGLDisplay prev_display = eglGetCurrentDisplay();
	EGLContext prev_context = eglGetCurrentContext();
	EGLSurface prev_draw = eglGetCurrentSurface(EGL_DRAW);
	EGLSurface prev_read = eglGetCurrentSurface(EGL_READ);
	if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			wlr_egl_get_context(egl))) {
		return false;
	}

	bool done = false;
	while (glGetError() != GL_NO_ERROR) {
	}
	if (!gl_setup()) {
		wlr_log(WLR_ERROR, "color filter: shader setup failed");
		gl.failed = true;
		goto restore;
	}

	GLboolean blend = glIsEnabled(GL_BLEND);
	GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
	GLboolean stencil = glIsEnabled(GL_STENCIL_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);

	if (lut) {
		load_lut(lut, lut_serial);
	}
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, gl.texture);
	if (gl.width < buffer->width || gl.height < buffer->height) {
		gl.width = buffer->width > gl.width ? buffer->width : gl.width;
		gl.height = buffer->height > gl.height ? buffer->height : gl.height;
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, gl.width, gl.height,
			0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
		texture_parameters(GL_NEAREST);
	}

	int count = 0;
	const pixman_box32_t *rects = pixman_region32_rectangles(region, &count);
	pixman_box32_t extents = *pixman_region32_extents(region);
	if (count > 32) {
		/* One copy is cheaper than many small ones */
		glCopyTexSubImage2D(GL_TEXTURE_2D, 0, extents.x1, extents.y1,
			extents.x1, extents.y1, extents.x2 - extents.x1,
			extents.y2 - extents.y1);
	} else {
		for (int i = 0; i < count; i++) {
			glCopyTexSubImage2D(GL_TEXTURE_2D, 0, rects[i].x1, rects[i].y1,
				rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1,
				rects[i].y2 - rects[i].y1);
		}
	}

	const GLfloat matrix[9] = {
		m[0], m[4], m[8],
		m[1], m[5], m[9],
		m[2], m[6], m[10],
	};
	static const GLfloat quad[8] = { 0, 0, 1, 0, 0, 1, 1, 1 };

	const struct filter_program *program = lut ? &gl.profile : &gl.plain;
	glViewport(0, 0, buffer->width, buffer->height);
	glUseProgram(program->id);
	glUniform1i(program->tex, 0);
	glUniform2f(program->scale, (float)buffer->width / gl.width,
		(float)buffer->height / gl.height);
	glUniformMatrix3fv(program->matrix, 1, GL_FALSE, matrix);
	glUniform3f(program->offset, m[3], m[7], m[11]);
	if (lut) {
		glUniform1i(program->lut_high, 1);
		glUniform1i(program->lut_low, 2);
	}
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glVertexAttribPointer(program->pos, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(program->pos);
	glEnable(GL_SCISSOR_TEST);
	for (int i = 0; i < count; i++) {
		glScissor(rects[i].x1, rects[i].y1, rects[i].x2 - rects[i].x1,
			rects[i].y2 - rects[i].y1);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	}
	glDisableVertexAttribArray(program->pos);
	glUseProgram(0);
	for (int unit = lut ? 2 : 0; unit >= 0; unit--) {
		glActiveTexture(GL_TEXTURE0 + unit);
		glBindTexture(GL_TEXTURE_2D, 0);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (blend) {
		glEnable(GL_BLEND);
	}
	if (stencil) {
		glEnable(GL_STENCIL_TEST);
	}
	if (!scissor) {
		glDisable(GL_SCISSOR_TEST);
	}
	/* The fence of the frame was taken before this pass */
	if (must_finish || gl.software) {
		glFinish();
	} else {
		glFlush();
	}
	if (glGetError() != GL_NO_ERROR) {
		wlr_log(WLR_ERROR, "color filter: GL error, using the CPU path");
		gl.failed = true;
	}
	done = true;

restore:
	if (prev_context != EGL_NO_CONTEXT) {
		eglMakeCurrent(prev_display, prev_draw, prev_read, prev_context);
	} else {
		eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			EGL_NO_CONTEXT);
	}
	return done;
}

bool
color_filter_on_gpu(void)
{
	return !gl.failed && renderer_egl();
}
#else
bool
color_filter_on_gpu(void)
{
	return false;
}
#endif

static void
apply_region(struct wlr_buffer *buffer, const pixman_region32_t *region,
		const float matrix[static 12], const uint8_t *lut,
		uint32_t lut_serial, bool must_finish)
{
	pixman_region32_t clipped;
	pixman_region32_init(&clipped);
	pixman_region32_intersect_rect(&clipped, region, 0, 0,
		buffer->width, buffer->height);
	if (!pixman_region32_not_empty(&clipped)) {
		goto out;
	}
#if HAVE_GLES2
	if (apply_gl(buffer, &clipped, matrix, lut, lut_serial, must_finish)) {
		goto out;
	}
#endif
	int count = 0;
	const pixman_box32_t *rects = pixman_region32_rectangles(&clipped, &count);
	for (int i = 0; i < count; i++) {
		apply_cpu(buffer, &(struct wlr_box){
			.x = rects[i].x1,
			.y = rects[i].y1,
			.width = rects[i].x2 - rects[i].x1,
			.height = rects[i].y2 - rects[i].y1,
		}, matrix);
	}
out:
	pixman_region32_fini(&clipped);
}

void
color_filter_apply(struct wlr_buffer *buffer, const struct wlr_box *box,
		const float matrix[static 12])
{
	pixman_region32_t region;
	pixman_region32_init_rect(&region, box->x, box->y, box->width, box->height);
	apply_region(buffer, &region, matrix, NULL, 0, true);
	pixman_region32_fini(&region);
}

bool
color_filter_draw(struct output *output, const struct wlr_output_state *state,
		const pixman_region32_t *region)
{
	static const float identity[12] = {
		1, 0, 0, 0,
		0, 1, 0, 0,
		0, 0, 1, 0,
	};
	const uint8_t *lut = output_color_lut(output);
	if (!active && !lut) {
		return false;
	}
	apply_region(state->buffer, region, active ? active_matrix : identity,
		lut, lut ? output->icc_lut_serial : 0,
		state->committed & WLR_OUTPUT_STATE_WAIT_TIMELINE);
	return true;
}
