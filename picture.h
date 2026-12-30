#ifndef CG_PICTURE_H
#define CG_PICTURE_H

#include <stdbool.h>
#include <stdint.h>
#include <wlr/types/wlr_buffer.h>

#include "server.h"

/* Puts a picture (binary PPM, P6) at the top left of the scene, behind every window. */
bool picture_show(struct cg_server *server, const char *path);

/* The same as a buffer, or NULL. Drop it when it is in the scene. */
struct wlr_buffer *picture_read(const char *path);

/* Makes a buffer of XRGB8888 pixels, and owns them from then on. */
struct wlr_buffer *picture_create(uint32_t *pixels, int width, int height);

#endif
