/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * CameraProtocol.h - camerad's wire protocol, version CAMERAD_PROTOCOL_VERSION.
 *
 * Programs use libCameraClient (CameraClient.h), which hides this file. It
 * is shared by camerad and the library and is not installed.
 *
 * The shape is WindowServer's (WSProtocol.h), for the same reason: NextBSD's
 * Mach can't carry file descriptors or shared memory yet, and MIG
 * out-of-line data is broken in this kernel. So there are two channels per
 * client:
 *
 *  1. Mach (requests). The client looks up CAMERAD_SERVICE_NAME through the
 *     bootstrap server and sends requests to it. Every request starts with
 *     camerad_req_header_t. Requests that need an answer carry a send-once
 *     reply port in msgh_local_port and get a camerad_reply_t back; the
 *     others are one-way. camerad reads the sender's pid and euid from the
 *     Mach audit trailer: that is who asks for the camera.
 *
 *  2. A Unix domain stream socket (events and frame buffers). The camera
 *     list, stream state changes and frames come here as camerad_event_t,
 *     which gives clients a plain descriptor to poll. A stream's frame
 *     buffer is a memfd, sealed against resizing, sent with SCM_RIGHTS on
 *     the first byte of its CAMERAD_EV_STREAM_BUFFERS event. Every event
 *     starts with its own size, so readers split the byte stream themselves
 *     (NextBSD's SOCK_SEQPACKET doesn't keep message boundaries).
 *
 * Connection setup:
 *   - Mach CAMERAD_MSG_HELLO -> client_id, a random 64-bit token and the
 *     socket path.
 *   - connect() to the socket and send camerad_sock_auth_t {client_id,
 *     token}. camerad also checks the peer's pid (LOCAL_PEERCRED) against
 *     the pid of the HELLO.
 *   - camerad answers with CAMERAD_EV_WELCOME, then one CAMERAD_EV_CAMERA
 *     per camera, then CAMERAD_EV_CAMERAS_DONE. Later CAMERAD_EV_CAMERA and
 *     CAMERAD_EV_CAMERA_REMOVED events follow cameras being plugged in and
 *     out.
 *
 * Streams: CAMERAD_MSG_OPEN names a camera and a mode and answers with a
 * stream id. Then, on the socket: STREAM_STATE (PENDING while the user is
 * asked, #658), STREAM_BUFFERS (the memfd: `count` slots of `slot_size`
 * bytes), STREAM_STATE RUNNING with the mode the camera runs, and a FRAME
 * per frame naming the slot it is in. The client hands each slot back with
 * CAMERAD_MSG_RELEASE; a client that holds every slot gets no frames until
 * it releases one (they are dropped for it, not queued). STREAM_STATE
 * STOPPED (with an errno: ENODEV unplugged, ECANCELED revoked, EIO) or
 * DENIED ends a stream. CAMERAD_MSG_CLOSE ends it from the client side, and
 * so does closing the socket.
 *
 * One camera, several clients: the camera runs in one mode at a time. The
 * first stream picks it; a later OPEN for the same camera in another mode
 * fails with EBUSY unless it leaves the mode to camerad (all of format,
 * width, height and interval 0), in which case it gets the running mode.
 * The camera stops when its last stream ends.
 *
 * Every client hears when a camera turns on or off and in what mode
 * (CAMERAD_EV_CAMERA_MODE, after the camera's CAMERAD_EV_CAMERA if it is
 * running then), so a program can open it in the mode it runs instead of
 * being refused. Clients that don't know the event skip it.
 */
#ifndef _CAMERACLIENT_CAMERAPROTOCOL_H_
#define _CAMERACLIENT_CAMERAPROTOCOL_H_

#include <stdint.h>
#include <mach/message.h>

#define	CAMERAD_SERVICE_NAME	"org.nextbsd.camerad"
#define	CAMERAD_SERVICE_ENV	"CAMERAD_SERVICE"	/* testing: another name */
#define	CAMERAD_SOCKET_PATH	"/var/run/camerad.sock"
#define	CAMERAD_PROTOCOL_VERSION 1

#define	CAMERAD_MAX_NAME	128
#define	CAMERAD_MAX_SOCKET_PATH	104	/* sizeof(sun_path) */
#define	CAMERAD_MAX_MODES	96
#define	CAMERAD_MAX_INTERVALS	16
#define	CAMERAD_STREAM_SLOTS	4	/* frame buffers per stream */
#define	CAMERAD_MAX_EVENT	(64 * 1024)

/* Mach message ids ('CAM' << 8 | n); replies are the request's + 100. */
#define	CAMERAD_MSG_BASE	0x43414d00
enum {
	CAMERAD_MSG_HELLO = CAMERAD_MSG_BASE + 1,	/* sync */
	CAMERAD_MSG_GOODBYE,				/* one-way */
	CAMERAD_MSG_OPEN,				/* sync */
	CAMERAD_MSG_CLOSE,				/* sync */
	CAMERAD_MSG_RELEASE,				/* one-way */
};

typedef struct camerad_req_header {
	mach_msg_header_t head;
	uint32_t	version;	/* CAMERAD_PROTOCOL_VERSION */
	uint32_t	client_id;	/* 0 for HELLO */
	uint64_t	token;		/* from the HELLO reply */
	uint32_t	seq;		/* echoed in the reply */
	uint32_t	reserved;
} camerad_req_header_t;

typedef struct camerad_req_hello {
	camerad_req_header_t hdr;
	char		name[CAMERAD_MAX_NAME];	/* the program, for people */
} camerad_req_hello_t;

/*
 * A mode: format is a FourCC (CameraClient.h's CAMERA_FORMAT_*), interval
 * is the frame interval in 100 ns units, as UVC counts it (333333 = 30 fps).
 */
typedef struct camerad_mode {
	uint32_t	format;
	uint32_t	width;
	uint32_t	height;
	uint32_t	interval;
} camerad_mode_t;

typedef struct camerad_req_open {
	camerad_req_header_t hdr;
	uint32_t	camera_id;
	uint32_t	flags;		/* none yet */
	camerad_mode_t	mode;		/* all 0: whatever runs, or the default */
} camerad_req_open_t;

typedef struct camerad_req_stream {	/* CLOSE, RELEASE */
	camerad_req_header_t hdr;
	uint32_t	stream;
	uint32_t	index;		/* RELEASE: the slot */
} camerad_req_stream_t;

typedef struct camerad_reply {
	mach_msg_header_t head;
	uint32_t	version;
	uint32_t	seq;
	int32_t		status;		/* 0 or an errno */
	uint32_t	reserved;
	union {
		struct {
			uint32_t client_id;
			uint32_t reserved;
			uint64_t token;
			char	 socket_path[CAMERAD_MAX_SOCKET_PATH];
		} hello;
		struct {
			uint32_t stream;
		} open;
	} u;
} camerad_reply_t;

/* ---- the socket ---- */

typedef struct camerad_sock_auth {	/* client -> camerad, once */
	uint32_t	size;
	uint32_t	type;		/* CAMERAD_SOCK_AUTH */
	uint32_t	client_id;
	uint32_t	version;
	uint64_t	token;
} camerad_sock_auth_t;
#define	CAMERAD_SOCK_AUTH	0x41555448	/* 'AUTH' */

enum {
	CAMERAD_EV_WELCOME = 1,
	CAMERAD_EV_CAMERA,		/* a camera, with its modes */
	CAMERAD_EV_CAMERAS_DONE,	/* the list after WELCOME is complete */
	CAMERAD_EV_CAMERA_REMOVED,
	CAMERAD_EV_STREAM_STATE,
	CAMERAD_EV_STREAM_BUFFERS,	/* carries the memfd */
	CAMERAD_EV_FRAME,
	CAMERAD_EV_CAMERA_MODE,		/* a camera turned on or off */
};

enum {
	CAMERAD_STREAM_PENDING = 1,	/* waiting for consent (#658) */
	CAMERAD_STREAM_RUNNING,
	CAMERAD_STREAM_STOPPED,		/* error says why; 0 = closed */
	CAMERAD_STREAM_DENIED,
};

typedef struct camerad_ev_header {
	uint32_t	size;		/* of the whole event */
	uint32_t	type;
} camerad_ev_header_t;

typedef struct camerad_ev_welcome {
	camerad_ev_header_t hdr;
	uint32_t	client_id;
	uint32_t	protocol_version;
} camerad_ev_welcome_t;

/* A camera's modes: one per format and size, with its frame intervals. */
typedef struct camerad_wire_mode {
	uint32_t	format;
	uint32_t	width;
	uint32_t	height;
	uint32_t	max_frame_size;	/* bytes */
	uint32_t	default_interval;
	uint32_t	interval_count;
	uint32_t	intervals[CAMERAD_MAX_INTERVALS];	/* fastest first */
} camerad_wire_mode_t;

typedef struct camerad_ev_camera {
	camerad_ev_header_t hdr;
	uint32_t	camera_id;	/* stable while it stays plugged in */
	uint16_t	vendor_id;
	uint16_t	product_id;
	uint64_t	registry_id;	/* its IOUSBHostDevice entry */
	char		name[CAMERAD_MAX_NAME];
	char		manufacturer[CAMERAD_MAX_NAME];
	char		serial[64];
	char		location[64];	/* ugen name, e.g. "ugen1.5" */
	uint32_t	mode_count;
	uint32_t	reserved;
	camerad_wire_mode_t modes[];	/* mode_count of them */
} camerad_ev_camera_t;

typedef struct camerad_ev_camera_removed {
	camerad_ev_header_t hdr;
	uint32_t	camera_id;
	uint32_t	reserved;
} camerad_ev_camera_removed_t;

typedef struct camerad_ev_camera_mode {
	camerad_ev_header_t hdr;
	uint32_t	camera_id;
	uint32_t	running;	/* 0: off */
	camerad_mode_t	mode;		/* what it runs, while running */
} camerad_ev_camera_mode_t;

typedef struct camerad_ev_stream_state {
	camerad_ev_header_t hdr;
	uint32_t	stream;
	uint32_t	camera_id;
	uint32_t	state;		/* CAMERAD_STREAM_* */
	int32_t		error;		/* errno, with STOPPED */
	camerad_mode_t	mode;		/* the camera's, with RUNNING */
} camerad_ev_stream_state_t;

typedef struct camerad_ev_stream_buffers {
	camerad_ev_header_t hdr;
	uint32_t	stream;
	uint32_t	count;		/* slots */
	uint64_t	slot_size;	/* bytes, a multiple of the page size */
} camerad_ev_stream_buffers_t;

typedef struct camerad_ev_frame {
	camerad_ev_header_t hdr;
	uint32_t	stream;
	uint32_t	index;		/* the slot; hand it back with RELEASE */
	uint32_t	size;		/* bytes of image data in the slot */
	uint32_t	format;		/* CAMERA_FORMAT_* */
	uint32_t	width;
	uint32_t	height;
	uint64_t	sequence;	/* the camera's frame count */
	uint64_t	timestamp_ns;	/* CLOCK_MONOTONIC, when it arrived */
	uint32_t	dropped;	/* frames this stream missed since the
					   last one it got */
	uint32_t	reserved;
} camerad_ev_frame_t;

#endif /* _CAMERACLIENT_CAMERAPROTOCOL_H_ */
