/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * consent.c - may this program use this camera? The hook for
 * nextbsd/nextbsd#658.
 *
 * Every stream comes here before its camera turns on. consent_request()
 * decides, now or later, and calls consent_answer() on g_main_q with the
 * client's and the stream's ids (not pointers: the program may close the
 * stream or quit while the user is being asked). While no answer has come
 * the stream is PENDING, and its program has been told so.
 *
 * #658 makes this ask: remembered per-program answers (keyed like
 * WindowServer's screen-capture consent, on the executable path in
 * client->path, which camerad takes from the kernel rather than from the
 * program), a prompt from a consent agent for programs it doesn't know
 * yet, and the indicator while any camera runs (camera_start/camera_stop
 * in camera.c are where a camera turns on and off). Until then every
 * program may use every camera.
 */

#include <errno.h>

#include "camerad.h"

void
consent_request(struct client *c, struct camera *cam, struct stream *s)
{
	(void)cam;
	/* #658: look up the remembered answer, else ask and return here. */
	consent_answer(c->id, s->id, true);
}

void
consent_answer(uint32_t client_id, uint32_t stream_id, bool allowed)
{
	struct client *c;
	struct stream *s;
	int err;

	c = client_lookup_id(client_id);
	if (c == NULL)
		return;
	s = stream_lookup(c, stream_id);
	if (s == NULL || s->state != CAMERAD_STREAM_PENDING)
		return;
	if (!allowed) {
		stream_end(s, CAMERAD_STREAM_DENIED, EPERM);
		return;
	}
	if (s->camera == NULL) {
		stream_end(s, CAMERAD_STREAM_STOPPED, ENODEV);
		return;
	}
	err = camera_attach(s->camera, s);
	if (err != 0)
		stream_end(s, CAMERAD_STREAM_STOPPED, err);
}
