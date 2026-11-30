/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * camerad.h - camerad's insides.
 *
 * Threads: everything below runs on one serial dispatch queue, g_main_q,
 * except three helpers that only hand work to it:
 *   - the Mach receive thread (mach.c), which queues each request;
 *   - libusb's event thread (camera.c), which completes USB transfers;
 *   - libuvc's frame thread, one per running camera, which copies each
 *     finished frame and queues it (camera.c).
 * IOKit notifications are delivered on g_main_q itself.
 */
#ifndef _CAMERAD_H_
#define _CAMERAD_H_

#include <sys/types.h>
#include <sys/queue.h>

#include <stdbool.h>
#include <stdint.h>

#include <dispatch/dispatch.h>
#include <mach/mach.h>

#include "CameraProtocol.h"

extern dispatch_queue_t g_main_q;
extern int g_debug;

void	cam_log(const char *fmt, ...) __printflike(1, 2);
void	cam_debug(const char *fmt, ...) __printflike(1, 2);

struct camera;
struct client;

/* A client's stream on a camera. */
struct stream {
	TAILQ_ENTRY(stream) c_link;	/* client's streams */
	TAILQ_ENTRY(stream) cam_link;	/* camera's watchers, while attached */
	struct client	*client;
	struct camera	*camera;	/* NULL once the camera is gone */
	uint32_t	id;
	uint32_t	state;		/* CAMERAD_STREAM_* */
	camerad_mode_t	want;		/* what the client asked for */
	bool		attached;	/* on camera->watchers */

	/* frame buffers: one memfd, CAMERAD_STREAM_SLOTS slots */
	int		memfd;
	uint8_t		*base;
	uint64_t	slot_size;
	bool		held[CAMERAD_STREAM_SLOTS];	/* by the client */
	uint32_t	dropped;	/* since the last frame it got */
	uint64_t	frames;		/* sent, for the log */
};

/* A connected program. */
struct client {
	TAILQ_ENTRY(client) link;
	uint32_t	id;
	uint64_t	token;
	pid_t		pid;		/* from the HELLO's audit trailer */
	uid_t		euid;
	char		name[CAMERAD_MAX_NAME];	/* what it calls itself */
	char		path[1024];	/* its executable, for consent */

	int		sock;		/* -1 until it authenticates */
	dispatch_source_t rd;
	dispatch_source_t wr;
	bool		wr_active;
	int		nsources;	/* socket sources not yet cancelled */
	bool		dead;
	bool		failed;		/* a send failed: it goes soon */

	/* events waiting to go out */
	STAILQ_HEAD(, outmsg) outq;
	size_t		out_bytes;

	TAILQ_HEAD(, stream) streams;
};

/* A UVC camera. */
struct camera {
	TAILQ_ENTRY(camera) link;
	uint32_t	id;
	uint64_t	registry_id;	/* IOUSBHostDevice */
	char		location[64];	/* "ugen1.5" */
	int		bus, addr;
	uint16_t	vendor_id, product_id;
	char		name[CAMERAD_MAX_NAME];
	char		manufacturer[CAMERAD_MAX_NAME];
	char		serial[64];
	camerad_wire_mode_t *modes;
	uint32_t	nmodes;
	bool		gone;		/* unplugged */

	/* while it runs */
	void		*uvc_dev;	/* uvc_device_t * */
	void		*uvc_devh;	/* uvc_device_handle_t * */
	void		*uvc_strm;	/* uvc_stream_handle_t * */
	bool		running;
	camerad_mode_t	mode;		/* what it runs */
	uint32_t	max_frame;	/* bytes, negotiated */
	uint64_t	sequence;
	struct camera_run *run;	/* shared with libuvc's frame thread */
	TAILQ_HEAD(, stream) watchers;
	uint64_t	frames_in;	/* for the log */
};

TAILQ_HEAD(camera_list, camera);
extern struct camera_list g_cameras;

/* camera.c */
int	cameras_init(void);
void	cameras_shutdown(void);
void	camera_arrived(uint64_t registry_id, const char *location,
	    uint16_t vid, uint16_t pid, const char *product,
	    const char *vendor, const char *serial);
void	camera_departed(uint64_t registry_id);
struct camera *camera_by_id(uint32_t id);
int	camera_mode_resolve(struct camera *, const camerad_mode_t *want,
	    camerad_mode_t *out);
int	camera_attach(struct camera *, struct stream *);
void	camera_detach(struct stream *);

const char *fourcc_str(uint32_t fourcc, char *buf);

/* client.c */
int	clients_init(void);
struct client *client_new(pid_t pid, uid_t euid, const char *name);
struct client *client_lookup(uint32_t id, uint64_t token);
struct client *client_lookup_id(uint32_t id);
void	client_kill(struct client *);
void	client_send(struct client *, const void *ev, size_t size, int fd);
void	client_send_camera(struct client *, const struct camera *);
void	clients_camera_added(const struct camera *);
void	clients_camera_removed(const struct camera *);
void	clients_camera_mode(const struct camera *);
void	stream_send_state(struct stream *, uint32_t state, int error);
bool	client_backlogged(const struct client *);
struct stream *stream_new(struct client *, struct camera *,
	    const camerad_mode_t *want);
void	stream_end(struct stream *, uint32_t state, int error);
struct stream *stream_lookup(struct client *, uint32_t id);
int	stream_buffers_make(struct stream *, size_t frame_size);

/* mach.c */
int	mach_start(const char *service);

/* consent.c */
void	consent_request(struct client *, struct camera *, struct stream *);
/* The answer, on g_main_q, any time later (the stream may be gone). */
void	consent_answer(uint32_t client_id, uint32_t stream_id, bool allowed);

/* iokit_watch.c */
int	iokit_watch_start(void);

#endif /* _CAMERAD_H_ */
