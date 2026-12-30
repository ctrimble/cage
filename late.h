#ifndef CG_LATE_H
#define CG_LATE_H

#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>

#include "server.h"

/* Starting without the screen, and taking it over later. */
struct cg_late {
	int width, height;
	bool taking;
	struct wlr_output *pretend; /* until the real one is there */
	struct wlr_output *screen;  /* the real one, once it is on */

	struct cg_server *server;
	struct wl_listener session_active;
	bool waiting; /* for the session */

	/* What the screen showed before, in front of the windows until it has faded out. */
	struct wlr_scene_buffer *cover;
	struct wl_event_source *hold;
	int64_t fading_since; /* in ms, or 0 */
};

/* size is like 1280x400. NULL if it isn't. */
struct cg_late *late_create(const char *size);
void late_destroy(struct cg_late *late);

struct wlr_backend *late_backend_create(struct cg_late *late, struct wl_event_loop *loop);

/* Whoever has the screen has to have let go of it, and still have its picture up. */
void late_take_screen(struct cg_server *server);

/* Before each frame is drawn: carries the fade on. */
void late_handle_frame(struct cg_server *server, struct wlr_output *wlr_output);

#endif
