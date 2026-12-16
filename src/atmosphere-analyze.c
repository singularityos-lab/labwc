// SPDX-License-Identifier: GPL-2.0-only
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "atmosphere.h"

#define GRID ATMOSPHERE_GRID
#define CELLS (GRID * GRID)
#define MAX_REGIONS 512

struct region {
	double area;
	double energy;
	double sx, sy, sxx, syy, sxy;
	double red, green, blue;
	bool used;
};

static float linear_table[256];
static bool linear_ready;

static void
build_linear_table(void)
{
	if (linear_ready) {
		return;
	}
	for (int code = 0; code < 256; code++) {
		double value = code / 255.0;
		linear_table[code] = value <= 0.04045 ? value / 12.92
			: pow((value + 0.055) / 1.055, 2.4);
	}
	linear_ready = true;
}

static double
luminance(double red, double green, double blue)
{
	return 0.2126 * red + 0.7152 * green + 0.0722 * blue;
}

static int
unpremultiply(int channel, int alpha)
{
	if (alpha <= 0 || alpha >= 255) {
		return channel;
	}
	int value = (channel * 255 + alpha / 2) / alpha;
	return value > 255 ? 255 : value;
}

/* Area filter of the frame onto the GRID x GRID map, in linear light */
static void
downsample(const unsigned char *pixels, int width, int height, int stride, bool bgra,
		float *red, float *green, float *blue)
{
	double scale_x = (double)width / GRID;
	double scale_y = (double)height / GRID;
	double *rows = calloc((size_t)GRID * height * 3, sizeof(double));
	if (!rows) {
		return;
	}
	for (int y = 0; y < height; y++) {
		const unsigned char *line = pixels + (size_t)y * stride;
		for (int target = 0; target < GRID; target++) {
			double start = target * scale_x;
			double end = start + scale_x;
			double sum[3] = {0};
			for (int x = (int)floor(start); x < width && x < end; x++) {
				double left = fmax(start, x);
				double right = fmin(end, x + 1.0);
				if (right <= left) {
					continue;
				}
				double weight = (right - left) / scale_x;
				const unsigned char *pixel = line + (size_t)x * 4;
				int alpha = pixel[3];
				int r = bgra ? pixel[2] : pixel[0];
				int g = pixel[1];
				int b = bgra ? pixel[0] : pixel[2];
				sum[0] += weight * linear_table[unpremultiply(r, alpha)];
				sum[1] += weight * linear_table[unpremultiply(g, alpha)];
				sum[2] += weight * linear_table[unpremultiply(b, alpha)];
			}
			double *cell = rows + ((size_t)y * GRID + target) * 3;
			cell[0] = sum[0];
			cell[1] = sum[1];
			cell[2] = sum[2];
		}
	}
	for (int column = 0; column < GRID; column++) {
		for (int target = 0; target < GRID; target++) {
			double start = target * scale_y;
			double end = start + scale_y;
			double sum[3] = {0};
			for (int y = (int)floor(start); y < height && y < end; y++) {
				double top = fmax(start, y);
				double bottom = fmin(end, y + 1.0);
				if (bottom <= top) {
					continue;
				}
				double weight = (bottom - top) / scale_y;
				const double *cell = rows + ((size_t)y * GRID + column) * 3;
				sum[0] += weight * cell[0];
				sum[1] += weight * cell[1];
				sum[2] += weight * cell[2];
			}
			int at = target * GRID + column;
			red[at] = sum[0];
			green[at] = sum[1];
			blue[at] = sum[2];
		}
	}
	free(rows);
}

static int
compare_float(const void *a, const void *b)
{
	float left = *(const float *)a;
	float right = *(const float *)b;
	return (left > right) - (left < right);
}

static double
percentile(const float *values, double fraction)
{
	float *sorted = malloc(sizeof(float) * CELLS);
	if (!sorted) {
		return 0.0;
	}
	memcpy(sorted, values, sizeof(float) * CELLS);
	qsort(sorted, CELLS, sizeof(float), compare_float);
	double value = sorted[(int)lround(fraction * (CELLS - 1))];
	free(sorted);
	return value;
}

static void
gaussian_blur(const float *source, float *result, double sigma)
{
	int radius = 3 * (int)floor(sigma + 0.5);
	double kernel[64];
	double total = 0.0;
	for (int offset = -radius; offset <= radius; offset++) {
		kernel[offset + radius] = exp(-(offset * offset) / (2.0 * sigma * sigma));
		total += kernel[offset + radius];
	}
	float *across = malloc(sizeof(float) * CELLS);
	if (!across) {
		memcpy(result, source, sizeof(float) * CELLS);
		return;
	}
	for (int y = 0; y < GRID; y++) {
		for (int x = 0; x < GRID; x++) {
			double sum = 0.0;
			for (int offset = -radius; offset <= radius; offset++) {
				int sample = x + offset;
				sample = sample < 0 ? 0 : sample >= GRID ? GRID - 1 : sample;
				sum += kernel[offset + radius] / total * source[y * GRID + sample];
			}
			across[y * GRID + x] = sum;
		}
	}
	for (int y = 0; y < GRID; y++) {
		for (int x = 0; x < GRID; x++) {
			double sum = 0.0;
			for (int offset = -radius; offset <= radius; offset++) {
				int sample = y + offset;
				sample = sample < 0 ? 0 : sample >= GRID ? GRID - 1 : sample;
				sum += kernel[offset + radius] / total * across[sample * GRID + x];
			}
			result[y * GRID + x] = sum;
		}
	}
	free(across);
}

static void
flood(const float *weights, int *labels, int *stack, const float *red,
		const float *green, const float *blue, int start, int label,
		struct region *region)
{
	memset(region, 0, sizeof(*region));
	int depth = 0;
	stack[depth++] = start;
	labels[start] = label;
	while (depth > 0) {
		int cell = stack[--depth];
		int x = cell % GRID;
		int y = cell / GRID;
		double weight = weights[cell];
		double px = x + 0.5;
		double py = y + 0.5;
		region->area += 1.0;
		region->energy += weight;
		region->sx += weight * px;
		region->sy += weight * py;
		region->sxx += weight * px * px;
		region->syy += weight * py * py;
		region->sxy += weight * px * py;
		region->red += weight * red[cell];
		region->green += weight * green[cell];
		region->blue += weight * blue[cell];
		for (int dy = -1; dy <= 1; dy++) {
			for (int dx = -1; dx <= 1; dx++) {
				int nx = x + dx;
				int ny = y + dy;
				if (nx < 0 || ny < 0 || nx >= GRID || ny >= GRID) {
					continue;
				}
				int next = ny * GRID + nx;
				if (labels[next] == 0 && weights[next] > 0.0f) {
					labels[next] = label;
					stack[depth++] = next;
				}
			}
		}
	}
}

static void
centroid(const struct region *region, double *x, double *y)
{
	*x = region->sx / region->energy;
	*y = region->sy / region->energy;
}

/* Square root of the larger eigenvalue of the weighted covariance */
static double
spread(const struct region *region)
{
	double cx, cy;
	centroid(region, &cx, &cy);
	double xx = region->sxx / region->energy - cx * cx;
	double yy = region->syy / region->energy - cy * cy;
	double xy = region->sxy / region->energy - cx * cy;
	double half = (xx + yy) / 2.0;
	double split = sqrt(fmax((xx - yy) * (xx - yy) / 4.0 + xy * xy, 0.0));
	return sqrt(fmax(half + split, 0.0));
}

static void
chroma(const struct region *region, double out[3])
{
	double r = region->red / region->energy;
	double g = region->green / region->energy;
	double b = region->blue / region->energy;
	double l = fmax(luminance(r, g, b), 1e-6);
	out[0] = r / l;
	out[1] = g / l;
	out[2] = b / l;
}

static bool
belong_together(const struct region *a, const struct region *b)
{
	double ax, ay, bx, by;
	centroid(a, &ax, &ay);
	centroid(b, &bx, &by);
	double distance = hypot(ax - bx, ay - by);
	if (distance > spread(a) + spread(b) + 2.0) {
		return false;
	}
	double ca[3], cb[3];
	chroma(a, ca);
	chroma(b, cb);
	return fabs(ca[0] - cb[0]) + fabs(ca[1] - cb[1]) + fabs(ca[2] - cb[2]) < 0.3;
}

static void
merge_into(struct region *into, const struct region *from)
{
	into->area += from->area;
	into->energy += from->energy;
	into->sx += from->sx;
	into->sy += from->sy;
	into->sxx += from->sxx;
	into->syy += from->syy;
	into->sxy += from->sxy;
	into->red += from->red;
	into->green += from->green;
	into->blue += from->blue;
}

static double
smoothstep(double low, double high, double value)
{
	double t = (value - low) / (high - low);
	t = t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
	return t * t * (3.0 - 2.0 * t);
}

static void
neutral_light(struct atmosphere_light *light)
{
	*light = (struct atmosphere_light) {
		.u = 0.5f,
		.v = 0.0f,
		.color = { 1.0f, 1.0f, 1.0f },
		.energy = 1.0f,
		.radius = 1.0f,
		.confidence = 0.0f,
	};
}

void
atmosphere_analyze(const unsigned char *pixels, int width, int height, int stride,
		bool bgra, struct atmosphere_environment *env, float *weights_out,
		int *labels_out)
{
	build_linear_table();
	memset(env, 0, sizeof(*env));
	float *red = calloc(CELLS, sizeof(float));
	float *green = calloc(CELLS, sizeof(float));
	float *blue = calloc(CELLS, sizeof(float));
	float *lum = calloc(CELLS, sizeof(float));
	float *blurred = calloc(CELLS, sizeof(float));
	float *weights = calloc(CELLS, sizeof(float));
	int *labels = calloc(CELLS, sizeof(int));
	int *stack = calloc(CELLS, sizeof(int));
	struct region *regions = calloc(MAX_REGIONS, sizeof(struct region));
	if (!red || !green || !blue || !lum || !blurred || !weights || !labels
			|| !stack || !regions || width <= 0 || height <= 0) {
		neutral_light(&env->lights[0]);
		env->count = 1;
		goto out;
	}

	downsample(pixels, width, height, stride, bgra, red, green, blue);
	double ambient[3] = {0};
	for (int i = 0; i < CELLS; i++) {
		lum[i] = luminance(red[i], green[i], blue[i]);
		ambient[0] += red[i];
		ambient[1] += green[i];
		ambient[2] += blue[i];
	}
	env->ambient[0] = ambient[0] / CELLS;
	env->ambient[1] = ambient[1] / CELLS;
	env->ambient[2] = ambient[2] / CELLS;
	double median = percentile(lum, 0.5);
	double high = percentile(lum, 0.85);
	env->exposure = median;
	double contrast = (high - median) / fmax(high, 1e-6);
	contrast = contrast < 0.0 ? 0.0 : contrast > 1.0 ? 1.0 : contrast;

	gaussian_blur(lum, blurred, 2.0);
	for (int i = 0; i < CELLS; i++) {
		weights[i] = fmax(blurred[i] - high, 0.0);
	}

	int count = 0;
	int label = 1;
	for (int i = 0; i < CELLS && count < MAX_REGIONS; i++) {
		if (labels[i] == 0 && weights[i] > 0.0f) {
			flood(weights, labels, stack, red, green, blue, i, label++,
				&regions[count++]);
		}
	}

	bool merged = true;
	while (merged) {
		merged = false;
		for (int a = 0; a < count; a++) {
			if (regions[a].used || regions[a].energy <= 0.0) {
				continue;
			}
			for (int b = a + 1; b < count; b++) {
				if (regions[b].used || regions[b].energy <= 0.0) {
					continue;
				}
				if (belong_together(&regions[a], &regions[b])) {
					merge_into(&regions[a], &regions[b]);
					regions[b].used = true;
					merged = true;
				}
			}
		}
	}

	double minimum_area = CELLS * 0.002;
	double total_area = 0.0;
	for (int i = 0; i < count; i++) {
		if (!regions[i].used) {
			total_area += regions[i].area;
		}
	}
	double spread_penalty = 1.0 - smoothstep(0.35, 0.7, total_area / CELLS);

	int chosen[ATMOSPHERE_MAX_LIGHTS];
	int chosen_count = 0;
	double budget = 0.0;
	while (chosen_count < ATMOSPHERE_MAX_LIGHTS) {
		int best = -1;
		for (int i = 0; i < count; i++) {
			if (regions[i].used || regions[i].area < minimum_area) {
				continue;
			}
			if (best < 0 || regions[i].energy > regions[best].energy) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		regions[best].used = true;
		budget += regions[best].energy;
		chosen[chosen_count++] = best;
	}

	for (int i = 0; i < chosen_count; i++) {
		const struct region *region = &regions[chosen[i]];
		double confidence = contrast
			* smoothstep(minimum_area, minimum_area * 4.0, region->area)
			* spread_penalty;
		double cx, cy, rgb[3];
		centroid(region, &cx, &cy);
		chroma(region, rgb);
		struct atmosphere_light *light = &env->lights[i];
		light->u = cx / GRID;
		light->v = cy / GRID;
		for (int c = 0; c < 3; c++) {
			light->color[c] = 1.0 + (rgb[c] - 1.0) * confidence;
		}
		light->energy = region->energy / budget;
		light->radius = fmax(spread(region) / GRID, 0.05);
		light->confidence = confidence;
	}
	env->count = chosen_count;
	if (env->count == 0) {
		neutral_light(&env->lights[0]);
		env->count = 1;
	}

out:
	if (weights_out && weights) {
		memcpy(weights_out, weights, sizeof(float) * CELLS);
	}
	if (labels_out && labels) {
		memcpy(labels_out, labels, sizeof(int) * CELLS);
	}
	free(red);
	free(green);
	free(blue);
	free(lum);
	free(blurred);
	free(weights);
	free(labels);
	free(stack);
	free(regions);
}
