/*
 * Cage: A Wayland kiosk.
 *
 * A picture behind every window, which is there from the very first frame.
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/util/log.h>

#include "picture.h"
#include "server.h"

#define MAX_SIDE 8192

struct cg_picture {
	struct wlr_buffer base;
	uint32_t *pixels;
	size_t stride;
};

static void
picture_destroy(struct wlr_buffer *wlr_buffer)
{
	struct cg_picture *picture = wl_container_of(wlr_buffer, picture, base);
	wlr_buffer_finish(wlr_buffer);
	free(picture->pixels);
	free(picture);
}

static bool
picture_begin_data_ptr_access(struct wlr_buffer *wlr_buffer, uint32_t flags, void **data, uint32_t *format,
			      size_t *stride)
{
	struct cg_picture *picture = wl_container_of(wlr_buffer, picture, base);
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}
	*data = picture->pixels;
	*format = DRM_FORMAT_XRGB8888;
	*stride = picture->stride;
	return true;
}

static void
picture_end_data_ptr_access(struct wlr_buffer *wlr_buffer)
{
	/* Nothing to do. */
}

static const struct wlr_buffer_impl picture_impl = {
	.destroy = picture_destroy,
	.begin_data_ptr_access = picture_begin_data_ptr_access,
	.end_data_ptr_access = picture_end_data_ptr_access,
};

static uint32_t *
read_ppm(FILE *file, int *width, int *height)
{
	int max = 0;
	if (fscanf(file, "P6 %d %d %d", width, height, &max) != 3 || max != 255 || *width < 1 || *height < 1 ||
	    *width > MAX_SIDE || *height > MAX_SIDE || fgetc(file) == EOF) {
		return NULL;
	}

	size_t count = (size_t)*width * (size_t)*height;
	uint32_t *pixels = calloc(count, sizeof(*pixels));
	if (!pixels) {
		return NULL;
	}
	for (size_t i = 0; i < count; i++) {
		uint8_t rgb[3];
		if (fread(rgb, sizeof(rgb), 1, file) != 1) {
			free(pixels);
			return NULL;
		}
		pixels[i] = 0xff000000u | (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
	}
	return pixels;
}

struct wlr_buffer *
picture_create(uint32_t *pixels, int width, int height)
{
	struct cg_picture *picture = calloc(1, sizeof(*picture));
	if (!picture) {
		free(pixels);
		return NULL;
	}
	picture->pixels = pixels;
	picture->stride = (size_t)width * sizeof(*pixels);
	wlr_buffer_init(&picture->base, &picture_impl, width, height);
	return &picture->base;
}

struct wlr_buffer *
picture_read(const char *path)
{
	FILE *file = fopen(path, "rb");
	if (!file) {
		wlr_log_errno(WLR_ERROR, "Unable to open the picture %s", path);
		return NULL;
	}
	int width = 0, height = 0;
	uint32_t *pixels = read_ppm(file, &width, &height);
	fclose(file);
	if (!pixels) {
		wlr_log(WLR_ERROR, "Unable to read %s: it has to be a binary PPM (P6) with 8 bits a colour", path);
		return NULL;
	}
	return picture_create(pixels, width, height);
}

bool
picture_show(struct cg_server *server, const char *path)
{
	struct wlr_buffer *picture = picture_read(path);
	if (!picture) {
		return false;
	}

	/* Windows are added to the scene later, so they are in front of this. */
	struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_create(&server->scene->tree, picture);
	wlr_buffer_drop(picture);
	return scene_buffer != NULL;
}
