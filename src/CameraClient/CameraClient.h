/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * CameraClient.h - cameras through camerad (nextbsd/nextbsd#657).
 *
 * camerad owns every camera; programs never open a device. A program
 * connects, reads the camera list (kept up to date as cameras are plugged
 * in and out), opens a stream on a camera in one of its modes, and gets
 * frames in shared memory until it closes the stream. Several programs may
 * watch one camera at once; it runs in one mode at a time, and it is off
 * while nobody watches.
 *
 * Threads: a connection is not thread safe. Use it from one thread, or
 * lock around it. Poll camera_connection_fd() and call camera_dispatch()
 * when it is readable; events are handed to the callback from there.
 *
 *   camera_connection_t *c = camera_connect("MyApp", 0);
 *   const camera_info_t *cam = camera_at(c, 0);
 *   camera_mode_t m = { CAMERA_FORMAT_YUYV, 640, 480, 333333 };
 *   uint32_t s = camera_open(c, cam->id, &m);
 *   ... poll(camera_connection_fd(c)) ; camera_dispatch(c, cb, ctx) ...
 *       in cb, for CAMERA_EVENT_FRAME:
 *           const void *p = camera_frame_data(c, &ev->frame);
 *           ... use ev->frame.size bytes at p ...
 *           camera_frame_release(c, &ev->frame);
 *   camera_close(c, s);
 *   camera_disconnect(c);
 */
#ifndef _CAMERACLIENT_CAMERACLIENT_H_
#define _CAMERACLIENT_CAMERACLIENT_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Pixel formats, as FourCCs (the bytes in memory order). */
#define	CAMERA_FOURCC(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
	 ((uint32_t)(d) << 24))
#define	CAMERA_FORMAT_YUYV	CAMERA_FOURCC('Y', 'U', 'Y', 'V') /* GStreamer YUY2 */
#define	CAMERA_FORMAT_MJPEG	CAMERA_FOURCC('M', 'J', 'P', 'G') /* image/jpeg */
#define	CAMERA_FORMAT_UYVY	CAMERA_FOURCC('U', 'Y', 'V', 'Y')
#define	CAMERA_FORMAT_NV12	CAMERA_FOURCC('N', 'V', '1', '2')
#define	CAMERA_FORMAT_GREY	CAMERA_FOURCC('G', 'R', 'E', 'Y') /* GRAY8 */
#define	CAMERA_FORMAT_H264	CAMERA_FOURCC('H', '2', '6', '4')

/* Frame intervals are in 100 ns units, as UVC counts them. */
#define	CAMERA_INTERVAL_PER_SECOND 10000000u
#define	CAMERA_INTERVAL_FPS(fps) (CAMERA_INTERVAL_PER_SECOND / (fps))

#define	CAMERA_MAX_INTERVALS	16

/* A mode to open a camera in. All zero: whatever it runs, or its default. */
typedef struct camera_mode {
	uint32_t	format;		/* CAMERA_FORMAT_* */
	uint32_t	width;
	uint32_t	height;
	uint32_t	interval;	/* 100 ns units; 0 = the mode's default */
} camera_mode_t;

/* A mode a camera offers: one format and size, at these rates. */
typedef struct camera_format {
	uint32_t	format;
	uint32_t	width;
	uint32_t	height;
	uint32_t	max_frame_size;	/* bytes */
	uint32_t	default_interval;
	uint32_t	interval_count;
	uint32_t	intervals[CAMERA_MAX_INTERVALS]; /* fastest first */
} camera_format_t;

typedef struct camera_info {
	uint32_t	id;		/* camerad's, stable while plugged in */
	uint16_t	vendor_id;	/* USB */
	uint16_t	product_id;
	uint64_t	registry_id;	/* the IOUSBHostDevice registry entry */
	const char	*name;		/* "Brio 100" */
	const char	*manufacturer;
	const char	*serial;	/* "" if none */
	const char	*location;	/* "ugen1.5" */
	size_t		format_count;
	const camera_format_t *formats;
} camera_info_t;

typedef enum {
	CAMERA_STREAM_PENDING = 1,	/* the user is being asked */
	CAMERA_STREAM_RUNNING,		/* frames come; `mode` is the camera's */
	CAMERA_STREAM_STOPPED,		/* ended; `error` says why (0: closed,
					   ENODEV: unplugged, ECANCELED:
					   revoked, EBUSY: the camera runs in
					   another mode, EIO) */
	CAMERA_STREAM_DENIED,		/* the user said no */
} camera_stream_state_t;

typedef struct camera_frame {
	uint32_t	stream;
	uint32_t	index;		/* the buffer slot */
	uint32_t	size;		/* bytes of image data */
	uint32_t	format;
	uint32_t	width;
	uint32_t	height;
	uint64_t	sequence;	/* the camera's frame count */
	uint64_t	timestamp_ns;	/* CLOCK_MONOTONIC, on arrival */
	uint32_t	dropped;	/* frames missed since the last one */
} camera_frame_t;

typedef enum {
	CAMERA_EVENT_ADDED = 1,		/* camera_id: in the list now */
	CAMERA_EVENT_REMOVED,		/* camera_id: gone from the list */
	CAMERA_EVENT_STREAM,		/* stream state */
	CAMERA_EVENT_FRAME,		/* a frame: release it when done */
} camera_event_type_t;

typedef struct camera_event {
	camera_event_type_t type;
	uint32_t	camera_id;
	struct {
		uint32_t		stream;
		camera_stream_state_t	state;
		int			error;
		camera_mode_t		mode;
	} stream;
	camera_frame_t	frame;
} camera_event_t;

typedef struct camera_connection camera_connection_t;
typedef void (*camera_event_fn)(camera_connection_t *, const camera_event_t *,
    void *ctx);

/*
 * Connect to camerad. `name` names the program to the user (the consent
 * prompt, #658). Returns NULL with errno set: ENOENT (camerad isn't
 * running), ETIMEDOUT, EPROTO. The camera list is there on return.
 */
camera_connection_t *camera_connect(const char *name, uint32_t flags);
void	camera_disconnect(camera_connection_t *);

/* Poll it for POLLIN; then call camera_dispatch(). */
int	camera_connection_fd(camera_connection_t *);

/*
 * Read what's there without blocking and hand each event to `fn`. Returns
 * how many events it handled, or -1 with errno (EPIPE: camerad went away).
 */
int	camera_dispatch(camera_connection_t *, camera_event_fn fn, void *ctx);

/* The cameras now: valid until the next camera_dispatch(). */
size_t	camera_count(camera_connection_t *);
const camera_info_t *camera_at(camera_connection_t *, size_t index);
const camera_info_t *camera_find(camera_connection_t *, uint32_t camera_id);

/*
 * Whether a camera runs now, for this program or any other, and in what
 * mode: 1 with *mode filled in, 0 when it is off, -1 with errno ENOENT for
 * no such camera. As of the last camera_dispatch() (or camera_connect()):
 * a program that wants to share a running camera opens it in this mode.
 * camerad from before this call never says, so the camera looks off.
 */
int	camera_running_mode(camera_connection_t *, uint32_t camera_id,
	    camera_mode_t *mode);

/*
 * Start a stream. Returns its id, or 0 with errno: ENOENT (no such camera),
 * EINVAL (the camera has no such mode), EBUSY (it runs in another mode for
 * someone else), EPERM (not allowed). Frames follow once a
 * CAMERA_EVENT_STREAM says RUNNING.
 */
uint32_t camera_open(camera_connection_t *, uint32_t camera_id,
	    const camera_mode_t *mode);
int	camera_close(camera_connection_t *, uint32_t stream);

/*
 * A frame's bytes, valid until camera_frame_release(). Release every frame
 * soon: a stream has a few buffers, and while the program holds them all
 * it misses frames.
 */
const void *camera_frame_data(camera_connection_t *, const camera_frame_t *);
void	camera_frame_release(camera_connection_t *, const camera_frame_t *);

/* "YUYV", "MJPG": the FourCC as text, in `buf` (at least 5 bytes). */
const char *camera_format_name(uint32_t format, char *buf);

#ifdef __cplusplus
}
#endif

#endif /* _CAMERACLIENT_CAMERACLIENT_H_ */
