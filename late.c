/*
 * Cage: A Wayland kiosk.
 *
 * Starts on a pretend screen, so that the windows are ready before Cage has the real one. Then
 * takes the real one, and fades from what it shows into the windows.
 *
 * See the LICENSE file accompanying this file.
 */

#define _POSIX_C_SOURCE 200809L

#include <drm_fourcc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/libinput.h>
#include <wlr/backend/multi.h>
#include <wlr/backend/session.h>
#include <wlr/util/log.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "late.h"
#include "picture.h"

#define MAX_SIDE 8192
#define HOLD_MS 400  /* the windows get to know their new screen, and nothing moves yet */
#define FADE_MS 1000

static int64_t
now_ms(void)
{
	struct timespec now = {0};
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

struct cg_late *
late_create(const char *size)
{
	int width = 0, height = 0;
	char rest = 0;
	if (sscanf(size, "%dx%d%c", &width, &height, &rest) != 2 || width < 1 || height < 1 || width > MAX_SIDE ||
	    height > MAX_SIDE) {
		return NULL;
	}
	struct cg_late *late = calloc(1, sizeof(*late));
	if (late) {
		late->width = width;
		late->height = height;
	}
	return late;
}

void
late_destroy(struct cg_late *late)
{
	if (late && late->hold) {
		wl_event_source_remove(late->hold);
	}
	if (late && late->waiting) {
		wl_list_remove(&late->session_active.link);
	}
	free(late);
}

struct wlr_backend *
late_backend_create(struct cg_late *late, struct wl_event_loop *loop)
{
	struct wlr_backend *multi = wlr_multi_backend_create(loop);
	struct wlr_backend *headless = wlr_headless_backend_create(loop);
	if (!multi || !headless || !wlr_multi_backend_add(multi, headless)) {
		return NULL;
	}
	late->pretend = wlr_headless_add_output(headless, late->width, late->height);
	return late->pretend ? multi : NULL;
}

/* What the screen shows now. Only its owner may read that. */
static struct wlr_buffer *
copy_screen(int fd)
{
	drmModeRes *resources = drmModeGetResources(fd);
	if (!resources) {
		wlr_log_errno(WLR_ERROR, "Unable to find what is on the screen");
		return NULL;
	}
	uint32_t shown = 0;
	for (int i = 0; i < resources->count_crtcs && !shown; i++) {
		drmModeCrtc *crtc = drmModeGetCrtc(fd, resources->crtcs[i]);
		if (crtc) {
			shown = crtc->buffer_id;
			drmModeFreeCrtc(crtc);
		}
	}
	drmModeFreeResources(resources);

	drmModeFB2 *fb = shown ? drmModeGetFB2(fd, shown) : NULL;
	if (!fb) {
		wlr_log(WLR_ERROR, "There is nothing on the screen to copy");
		return NULL;
	}

	struct wlr_buffer *copy = NULL;
	bool linear = !(fb->flags & DRM_MODE_FB_MODIFIERS) || fb->modifier == DRM_FORMAT_MOD_LINEAR;
	bool known = fb->pixel_format == DRM_FORMAT_XRGB8888 || fb->pixel_format == DRM_FORMAT_ARGB8888;
	if (!fb->handles[0] || !linear || !known || fb->width > MAX_SIDE || fb->height > MAX_SIDE ||
	    fb->pitches[0] < fb->width * 4) {
		wlr_log(WLR_ERROR, "Unable to copy the screen: format 0x%08x, modifier 0x%llx, %s", fb->pixel_format,
			(unsigned long long)fb->modifier, fb->handles[0] ? "readable" : "not readable");
		goto out;
	}

	struct drm_mode_map_dumb map = {.handle = fb->handles[0]};
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) != 0) {
		wlr_log_errno(WLR_ERROR, "Unable to read the screen");
		goto out;
	}
	size_t size = fb->offsets[0] + (size_t)fb->pitches[0] * fb->height;
	uint8_t *screen = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, (off_t)map.offset);
	if (screen == MAP_FAILED) {
		wlr_log_errno(WLR_ERROR, "Unable to read the screen");
		goto out;
	}
	uint32_t *pixels = calloc((size_t)fb->width * fb->height, sizeof(*pixels));
	if (pixels) {
		for (uint32_t y = 0; y < fb->height; y++) {
			memcpy(pixels + (size_t)y * fb->width, screen + fb->offsets[0] + (size_t)y * fb->pitches[0],
			       (size_t)fb->width * sizeof(*pixels));
		}
		copy = picture_create(pixels, (int)fb->width, (int)fb->height);
	}
	munmap(screen, size);
	if (copy) {
		wlr_log(WLR_INFO, "Copied what is on the screen: %ux%u", fb->width, fb->height);
	}

out:
	if (fb->handles[0]) {
		drmCloseBufferHandle(fd, fb->handles[0]);
	}
	drmModeFreeFB2(fb);
	return copy;
}

static void
cover_with(struct cg_late *late, struct wlr_buffer *picture)
{
	if (!picture && late->server->picture) {
		picture = picture_read(late->server->picture);
	}
	if (!picture) {
		wlr_log(WLR_ERROR, "Nothing to fade from");
		return;
	}
	/* The newest is in front. */
	late->cover = wlr_scene_buffer_create(&late->server->scene->tree, picture);
	wlr_buffer_drop(picture);
	if (late->cover) {
		/* Not quite solid, or the windows would count as hidden and stop drawing. */
		wlr_scene_buffer_set_opacity(late->cover, 0.999f);
	}
}

static int
handle_hold_over(void *data)
{
	struct cg_late *late = data;
	late->fading_since = now_ms();
	if (late->cover) {
		wlr_log(WLR_INFO, "Fading into the windows");
		wlr_scene_buffer_set_opacity(late->cover, 0.998f); /* a change, so that there is a next frame */
	}
	return 0;
}

void
late_handle_frame(struct cg_server *server, struct wlr_output *wlr_output)
{
	struct cg_late *late = server->late;
	if (!late->cover || !late->fading_since || wlr_output != late->screen) {
		return;
	}
	float x = (float)(now_ms() - late->fading_since) / FADE_MS;
	if (x >= 1) {
		wlr_scene_node_destroy(&late->cover->node);
		late->cover = NULL;
		wlr_log(WLR_INFO, "Only the windows are left");
		return;
	}
	wlr_scene_buffer_set_opacity(late->cover, 0.998f * (1 - x * x * (3 - 2 * x)));
}

/* Adds the real screen, takes the pretend one away. */
static bool
move_to(struct cg_late *late, struct wlr_backend *backend)
{
	struct cg_server *server = late->server;
	if (!wlr_multi_backend_add(server->backend, backend) || !wlr_backend_start(backend) || !late->screen) {
		wlr_log(WLR_ERROR, "Unable to start the real screen");
		return false;
	}
	struct wlr_output *pretend = late->pretend;
	late->pretend = NULL;
	wlr_output_destroy(pretend);
	wlr_log(WLR_INFO, "Took the screen %s", late->screen->name);

	struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
	late->hold = wl_event_loop_add_timer(loop, handle_hold_over, late);
	if (!late->hold || wl_event_source_timer_update(late->hold, HOLD_MS) != 0) {
		handle_hold_over(late);
	}
	return true;
}

static void
session_ready(struct cg_late *late)
{
	struct cg_server *server = late->server;
	struct wlr_device *card = NULL;
	if (wlr_session_find_gpus(server->session, 1, &card) < 1 || !card) {
		wlr_log(WLR_ERROR, "Found no screen to take");
		server_terminate(server);
		return;
	}
	struct wlr_backend *drm = wlr_drm_backend_create(server->session, card, NULL);
	if (!drm) {
		server_terminate(server);
		return;
	}
	cover_with(late, copy_screen(card->fd));
	if (!move_to(late, drm)) {
		server_terminate(server);
		return;
	}

	struct wlr_backend *input = wlr_libinput_backend_create(server->session);
	if (!input || !wlr_multi_backend_add(server->backend, input) || !wlr_backend_start(input)) {
		wlr_log(WLR_ERROR, "Unable to start the input devices");
		server_terminate(server);
	}
}

static void
handle_session_active(struct wl_listener *listener, void *data)
{
	struct cg_late *late = wl_container_of(listener, late, session_active);
	if (late->server->session->active) {
		late->waiting = false;
		wl_list_remove(&late->session_active.link);
		session_ready(late);
	}
}

void
late_take_screen(struct cg_server *server)
{
	struct cg_late *late = server->late;
	if (late->taking) {
		return;
	}
	late->taking = true;
	late->server = server;

	/* For tests: the real screen is another pretend one. */
	const char *backends = getenv("WLR_BACKENDS");
	if (backends && strcmp(backends, "headless") == 0) {
		struct wlr_backend *other = wlr_headless_backend_create(wl_display_get_event_loop(server->wl_display));
		cover_with(late, NULL);
		if (!other || !wlr_headless_add_output(other, late->width, late->height) || !move_to(late, other)) {
			server_terminate(server);
		}
		return;
	}

	server->session = wlr_session_create(wl_display_get_event_loop(server->wl_display));
	if (!server->session) {
		wlr_log(WLR_ERROR, "Unable to start a session, so there is no way to the screen");
		server_terminate(server);
		return;
	}
	if (server->session->active) {
		session_ready(late);
		return;
	}
	late->waiting = true;
	late->session_active.notify = handle_session_active;
	wl_signal_add(&server->session->events.active, &late->session_active);
}
