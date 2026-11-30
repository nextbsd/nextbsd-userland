/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * libCameraClient: talk to camerad (CameraClient.h, CameraProtocol.h).
 *
 * Requests go over Mach to org.nextbsd.camerad; events and the frame
 * buffers (memfds) come back on a Unix socket, as with WindowServer's
 * libWindowServerClient.
 */

#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mach/mach.h>
#include <servers/bootstrap.h>

#include "CameraClient.h"
#include "CameraProtocol.h"

#define	RPC_TIMEOUT_MS		10000	/* opening a camera can take a while */
#define	CONNECT_TIMEOUT_MS	5000
#define	MAX_FDS			8

struct camera_entry {
	camera_info_t	info;
	char		name[CAMERAD_MAX_NAME];
	char		manufacturer[CAMERAD_MAX_NAME];
	char		serial[64];
	char		location[64];
	camera_format_t	*formats;
	bool		running;	/* for anyone, in run_mode */
	camera_mode_t	run_mode;
};

struct stream {
	struct stream	*next;
	uint32_t	id;
	uint32_t	count;
	uint64_t	slot_size;
	uint8_t		*base;		/* count * slot_size, mapped */
};

struct camera_connection {
	mach_port_t	server;
	mach_port_t	reply;
	uint32_t	client_id;
	uint64_t	token;
	uint32_t	seq;
	int		sock;
	bool		dead;
	bool		listed;		/* CAMERAS_DONE came */

	uint8_t		*rx;		/* bytes read, not yet a whole event */
	size_t		rx_len;
	size_t		rx_cap;
	int		fds[MAX_FDS];	/* descriptors received, in order */
	int		nfds;

	struct camera_entry *cameras;
	size_t		ncameras;
	struct stream	*streams;
};

/* ---- Mach ---- */

static int
kr_errno(kern_return_t kr)
{
	switch (kr) {
	case MACH_SEND_INVALID_DEST:
	case MACH_RCV_PORT_DIED:
		return (EPIPE);
	case MACH_SEND_TIMED_OUT:
	case MACH_RCV_TIMED_OUT:
		return (ETIMEDOUT);
	default:
		return (EIO);
	}
}

static void
req_init(camera_connection_t *c, camerad_req_header_t *h, mach_msg_id_t id,
    size_t size)
{
	memset(h, 0, size);
	h->head.msgh_size = (mach_msg_size_t)size;
	h->head.msgh_remote_port = c->server;
	h->head.msgh_id = id;
	h->version = CAMERAD_PROTOCOL_VERSION;
	h->client_id = c->client_id;
	h->token = c->token;
	h->seq = ++c->seq;
}

/* NextBSD's mach_msg returns MACH_SEND_INTERRUPTED on a signal: retry. */
static kern_return_t
msg_send(camerad_req_header_t *h)
{
	kern_return_t kr;

	do
		kr = mach_msg(&h->head, MACH_SEND_MSG, h->head.msgh_size, 0,
		    MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	while (kr == MACH_SEND_INTERRUPTED);
	return (kr);
}

static int
send_oneway(camera_connection_t *c, camerad_req_header_t *h)
{
	kern_return_t kr;

	if (c->dead) {
		errno = EPIPE;
		return (-1);
	}
	h->head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	h->head.msgh_local_port = MACH_PORT_NULL;
	kr = msg_send(h);
	if (kr != MACH_MSG_SUCCESS) {
		errno = kr_errno(kr);
		return (-1);
	}
	return (0);
}

static int
send_rpc(camera_connection_t *c, camerad_req_header_t *h, camerad_reply_t *out)
{
	union {
		camerad_reply_t	r;
		uint8_t		buf[sizeof(camerad_reply_t) +
				    sizeof(mach_msg_max_trailer_t)];
	} rb;
	kern_return_t kr;
	uint32_t seq = h->seq;

	if (c->dead) {
		errno = EPIPE;
		return (-1);
	}
	h->head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
	    MACH_MSG_TYPE_MAKE_SEND_ONCE);
	h->head.msgh_local_port = c->reply;
	kr = msg_send(h);
	if (kr != MACH_MSG_SUCCESS) {
		errno = kr_errno(kr);
		return (-1);
	}
	for (;;) {
		memset(&rb, 0, sizeof(rb));
		kr = mach_msg(&rb.r.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
		    sizeof(rb), c->reply, RPC_TIMEOUT_MS, MACH_PORT_NULL);
		if (kr == MACH_RCV_INTERRUPTED)
			continue;
		if (kr != MACH_MSG_SUCCESS) {
			errno = kr_errno(kr);
			return (-1);
		}
		if (rb.r.head.msgh_size < offsetof(camerad_reply_t, u) ||
		    rb.r.seq != seq)
			continue;	/* a late answer to an earlier timeout */
		break;
	}
	if (out != NULL)
		memcpy(out, &rb.r, sizeof(*out));
	if (rb.r.status != 0) {
		errno = rb.r.status;
		return (-1);
	}
	return (0);
}

/* ---- the socket ---- */

static void
fds_close(camera_connection_t *c)
{
	while (c->nfds > 0)
		close(c->fds[--c->nfds]);
}

static int
fd_take(camera_connection_t *c)
{
	int fd;

	if (c->nfds == 0)
		return (-1);
	fd = c->fds[0];
	memmove(c->fds, c->fds + 1, (size_t)(c->nfds - 1) * sizeof(int));
	c->nfds--;
	return (fd);
}

/* Read what's there. 1: got bytes, 0: nothing now, -1: gone. */
static int
sock_read(camera_connection_t *c)
{
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(MAX_FDS * sizeof(int))];
	} cm;
	struct msghdr msg;
	struct cmsghdr *cmsg;
	struct iovec iov;
	ssize_t n;
	size_t i, nf;
	int *fdp;

	if (c->rx_cap - c->rx_len < 4096) {
		size_t cap = c->rx_cap ? c->rx_cap * 2 : 16384;
		uint8_t *p;

		if (cap > 4 * CAMERAD_MAX_EVENT)
			cap = 4 * CAMERAD_MAX_EVENT;
		if (cap <= c->rx_cap) {
			errno = EPROTO;
			return (-1);
		}
		p = realloc(c->rx, cap);
		if (p == NULL)
			return (-1);
		c->rx = p;
		c->rx_cap = cap;
	}
	memset(&msg, 0, sizeof(msg));
	iov.iov_base = c->rx + c->rx_len;
	iov.iov_len = c->rx_cap - c->rx_len;
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cm.buf;
	msg.msg_controllen = sizeof(cm.buf);
	n = recvmsg(c->sock, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (n < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return (0);
		return (-1);
	}
	if (n == 0) {
		errno = EPIPE;
		return (-1);
	}
	for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
	    cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET ||
		    cmsg->cmsg_type != SCM_RIGHTS)
			continue;
		fdp = (int *)(void *)CMSG_DATA(cmsg);
		nf = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (i = 0; i < nf; i++) {
			if (c->nfds < MAX_FDS)
				c->fds[c->nfds++] = fdp[i];
			else
				close(fdp[i]);
		}
	}
	c->rx_len += (size_t)n;
	return (1);
}

/* ---- state ---- */

static struct stream *
stream_find(camera_connection_t *c, uint32_t id)
{
	struct stream *s;

	for (s = c->streams; s != NULL; s = s->next)
		if (s->id == id)
			return (s);
	return (NULL);
}

static void
stream_forget(camera_connection_t *c, uint32_t id)
{
	struct stream **pp, *s;

	for (pp = &c->streams; (s = *pp) != NULL; pp = &s->next) {
		if (s->id == id) {
			*pp = s->next;
			if (s->base != NULL)
				munmap(s->base, (size_t)(s->count * s->slot_size));
			free(s);
			return;
		}
	}
}

static void
camera_entry_free(struct camera_entry *e)
{
	free(e->formats);
	e->formats = NULL;
}

static ssize_t
camera_index(camera_connection_t *c, uint32_t id)
{
	size_t i;

	for (i = 0; i < c->ncameras; i++)
		if (c->cameras[i].info.id == id)
			return ((ssize_t)i);
	return (-1);
}

static void
camera_remove(camera_connection_t *c, uint32_t id)
{
	ssize_t i = camera_index(c, id);

	if (i < 0)
		return;
	camera_entry_free(&c->cameras[i]);
	memmove(&c->cameras[i], &c->cameras[i + 1],
	    (c->ncameras - (size_t)i - 1) * sizeof(c->cameras[0]));
	c->ncameras--;
}

/* Point every entry's strings at its own storage (entries move). */
static void
cameras_fixup(camera_connection_t *c)
{
	struct camera_entry *e;
	size_t i;

	for (i = 0; i < c->ncameras; i++) {
		e = &c->cameras[i];
		e->info.name = e->name;
		e->info.manufacturer = e->manufacturer;
		e->info.serial = e->serial;
		e->info.location = e->location;
		e->info.formats = e->formats;
	}
}

static int
camera_add(camera_connection_t *c, const camerad_ev_camera_t *ev)
{
	struct camera_entry *e, *arr;
	uint32_t i, n;

	n = ev->mode_count;
	if (n > CAMERAD_MAX_MODES ||
	    ev->hdr.size < sizeof(*ev) + n * sizeof(camerad_wire_mode_t))
		return (-1);
	camera_remove(c, ev->camera_id);
	arr = realloc(c->cameras, (c->ncameras + 1) * sizeof(*arr));
	if (arr == NULL)
		return (-1);
	c->cameras = arr;
	e = &arr[c->ncameras];
	memset(e, 0, sizeof(*e));
	e->formats = calloc(n ? n : 1, sizeof(camera_format_t));
	if (e->formats == NULL)
		return (-1);
	for (i = 0; i < n; i++) {
		const camerad_wire_mode_t *w = &ev->modes[i];
		camera_format_t *f = &e->formats[i];

		f->format = w->format;
		f->width = w->width;
		f->height = w->height;
		f->max_frame_size = w->max_frame_size;
		f->default_interval = w->default_interval;
		f->interval_count = w->interval_count > CAMERA_MAX_INTERVALS ?
		    CAMERA_MAX_INTERVALS : w->interval_count;
		memcpy(f->intervals, w->intervals,
		    f->interval_count * sizeof(uint32_t));
	}
	e->info.id = ev->camera_id;
	e->info.vendor_id = ev->vendor_id;
	e->info.product_id = ev->product_id;
	e->info.registry_id = ev->registry_id;
	e->info.format_count = n;
	strlcpy(e->name, ev->name, sizeof(e->name));
	strlcpy(e->manufacturer, ev->manufacturer, sizeof(e->manufacturer));
	strlcpy(e->serial, ev->serial, sizeof(e->serial));
	strlcpy(e->location, ev->location, sizeof(e->location));
	c->ncameras++;
	cameras_fixup(c);
	return (0);
}

static int
stream_buffers(camera_connection_t *c, const camerad_ev_stream_buffers_t *b)
{
	struct stream *s;
	size_t len;
	void *p;
	int fd;

	fd = fd_take(c);
	if (fd < 0)
		return (-1);
	if (b->count == 0 || b->count > CAMERAD_STREAM_SLOTS ||
	    b->slot_size == 0 || b->slot_size > (1ULL << 30)) {
		close(fd);
		return (-1);
	}
	len = (size_t)(b->count * b->slot_size);
	p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return (-1);
	stream_forget(c, b->stream);
	s = calloc(1, sizeof(*s));
	if (s == NULL) {
		munmap(p, len);
		return (-1);
	}
	s->id = b->stream;
	s->count = b->count;
	s->slot_size = b->slot_size;
	s->base = p;
	s->next = c->streams;
	c->streams = s;
	return (0);
}

/*
 * Handle one event. Fills `out` and returns 1 when it is one for the
 * program, 0 when it was only bookkeeping, -1 when it is malformed.
 */
static int
handle_event(camera_connection_t *c, const camerad_ev_header_t *h,
    camera_event_t *out)
{
	memset(out, 0, sizeof(*out));
	switch (h->type) {
	case CAMERAD_EV_WELCOME:
		return (0);
	case CAMERAD_EV_CAMERA: {
		const camerad_ev_camera_t *ev = (const void *)h;
		bool known;

		if (h->size < sizeof(*ev))
			return (-1);
		known = camera_index(c, ev->camera_id) >= 0;
		if (camera_add(c, ev) < 0)
			return (-1);
		out->type = CAMERA_EVENT_ADDED;
		out->camera_id = ev->camera_id;
		return (c->listed && !known ? 1 : 0);
	}
	case CAMERAD_EV_CAMERAS_DONE:
		c->listed = true;
		return (0);
	case CAMERAD_EV_CAMERA_REMOVED: {
		const camerad_ev_camera_removed_t *ev = (const void *)h;

		if (h->size < sizeof(*ev))
			return (-1);
		camera_remove(c, ev->camera_id);
		cameras_fixup(c);
		out->type = CAMERA_EVENT_REMOVED;
		out->camera_id = ev->camera_id;
		return (1);
	}
	case CAMERAD_EV_CAMERA_MODE: {
		const camerad_ev_camera_mode_t *ev = (const void *)h;
		ssize_t i;

		if (h->size < sizeof(*ev))
			return (-1);
		i = camera_index(c, ev->camera_id);
		if (i >= 0) {
			struct camera_entry *e = &c->cameras[i];

			e->running = ev->running != 0;
			memset(&e->run_mode, 0, sizeof(e->run_mode));
			if (e->running) {
				e->run_mode.format = ev->mode.format;
				e->run_mode.width = ev->mode.width;
				e->run_mode.height = ev->mode.height;
				e->run_mode.interval = ev->mode.interval;
			}
		}
		return (0);
	}
	case CAMERAD_EV_STREAM_STATE: {
		const camerad_ev_stream_state_t *ev = (const void *)h;

		if (h->size < sizeof(*ev))
			return (-1);
		out->type = CAMERA_EVENT_STREAM;
		out->camera_id = ev->camera_id;
		out->stream.stream = ev->stream;
		out->stream.state = (camera_stream_state_t)ev->state;
		out->stream.error = ev->error;
		out->stream.mode.format = ev->mode.format;
		out->stream.mode.width = ev->mode.width;
		out->stream.mode.height = ev->mode.height;
		out->stream.mode.interval = ev->mode.interval;
		if (ev->state == CAMERAD_STREAM_STOPPED ||
		    ev->state == CAMERAD_STREAM_DENIED)
			stream_forget(c, ev->stream);
		return (1);
	}
	case CAMERAD_EV_STREAM_BUFFERS: {
		const camerad_ev_stream_buffers_t *ev = (const void *)h;

		if (h->size < sizeof(*ev))
			return (-1);
		(void)stream_buffers(c, ev);
		return (0);
	}
	case CAMERAD_EV_FRAME: {
		const camerad_ev_frame_t *ev = (const void *)h;
		struct stream *s;

		if (h->size < sizeof(*ev))
			return (-1);
		s = stream_find(c, ev->stream);
		if (s == NULL || ev->index >= s->count ||
		    ev->size > s->slot_size)
			return (0);	/* a stream we closed */
		out->type = CAMERA_EVENT_FRAME;
		out->frame.stream = ev->stream;
		out->frame.index = ev->index;
		out->frame.size = ev->size;
		out->frame.format = ev->format;
		out->frame.width = ev->width;
		out->frame.height = ev->height;
		out->frame.sequence = ev->sequence;
		out->frame.timestamp_ns = ev->timestamp_ns;
		out->frame.dropped = ev->dropped;
		return (1);
	}
	default:
		return (0);	/* newer than us: skip it */
	}
}

/* Handle every whole event in the buffer. */
static int
drain(camera_connection_t *c, camera_event_fn fn, void *ctx)
{
	camerad_ev_header_t h;
	camera_event_t ev;
	size_t off = 0;
	int count = 0, r;

	while (c->rx_len - off >= sizeof(h)) {
		memcpy(&h, c->rx + off, sizeof(h));
		if (h.size < sizeof(h) || h.size > CAMERAD_MAX_EVENT) {
			errno = EPROTO;
			c->dead = true;
			return (-1);
		}
		if (c->rx_len - off < h.size)
			break;
		/* Events are 8-byte multiples, so this stays aligned. */
		r = handle_event(c, (const camerad_ev_header_t *)(void *)
		    (c->rx + off), &ev);
		off += h.size;
		if (r < 0) {
			errno = EPROTO;
			c->dead = true;
			return (-1);
		}
		if (r > 0) {
			count++;
			if (fn != NULL)
				fn(c, &ev, ctx);
			else if (ev.type == CAMERA_EVENT_FRAME)
				camera_frame_release(c, &ev.frame);
		}
	}
	memmove(c->rx, c->rx + off, c->rx_len - off);
	c->rx_len -= off;
	return (count);
}

/* ---- API ---- */

static const char *
service_name(void)
{
	const char *s = getenv(CAMERAD_SERVICE_ENV);

	return (s != NULL && *s != '\0' ? s : CAMERAD_SERVICE_NAME);
}

static int
ms_since(const struct timespec *t0)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((int)((t.tv_sec - t0->tv_sec) * 1000 +
	    (t.tv_nsec - t0->tv_nsec) / 1000000));
}

camera_connection_t *
camera_connect(const char *name, uint32_t flags)
{
	camera_connection_t *c;
	camerad_req_hello_t hello;
	camerad_reply_t reply;
	camerad_sock_auth_t auth;
	struct sockaddr_un sun;
	struct timespec t0;
	struct pollfd pfd;
	kern_return_t kr;
	int saved, left;

	(void)flags;
	c = calloc(1, sizeof(*c));
	if (c == NULL)
		return (NULL);
	c->sock = -1;
	kr = bootstrap_look_up(bootstrap_port, service_name(), &c->server);
	if (kr != KERN_SUCCESS) {
		free(c);
		errno = ENOENT;
		return (NULL);
	}
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
	    &c->reply);
	if (kr != KERN_SUCCESS) {
		mach_port_deallocate(mach_task_self(), c->server);
		free(c);
		errno = ENOMEM;
		return (NULL);
	}

	req_init(c, &hello.hdr, CAMERAD_MSG_HELLO, sizeof(hello));
	if (name != NULL)
		strlcpy(hello.name, name, sizeof(hello.name));
	if (send_rpc(c, &hello.hdr, &reply) < 0)
		goto fail;
	c->client_id = reply.u.hello.client_id;
	c->token = reply.u.hello.token;

	c->sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (c->sock < 0)
		goto fail;
	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	memcpy(sun.sun_path, reply.u.hello.socket_path,
	    sizeof(sun.sun_path) - 1);
	if (connect(c->sock, (struct sockaddr *)&sun, sizeof(sun)) < 0)
		goto fail;
	memset(&auth, 0, sizeof(auth));
	auth.size = sizeof(auth);
	auth.type = CAMERAD_SOCK_AUTH;
	auth.client_id = c->client_id;
	auth.version = CAMERAD_PROTOCOL_VERSION;
	auth.token = c->token;
	if (send(c->sock, &auth, sizeof(auth), MSG_NOSIGNAL) !=
	    (ssize_t)sizeof(auth))
		goto fail;

	/* The camera list follows the welcome; wait for all of it. */
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (!c->listed) {
		left = CONNECT_TIMEOUT_MS - ms_since(&t0);
		if (left <= 0) {
			errno = ETIMEDOUT;
			goto fail;
		}
		pfd.fd = c->sock;
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, left) < 0 && errno != EINTR)
			goto fail;
		if (sock_read(c) < 0 || drain(c, NULL, NULL) < 0)
			goto fail;
	}
	return (c);

fail:
	saved = errno;
	camera_disconnect(c);
	errno = saved;
	return (NULL);
}

void
camera_disconnect(camera_connection_t *c)
{
	camerad_req_header_t h;
	size_t i;

	if (c == NULL)
		return;
	if (c->client_id != 0 && !c->dead) {
		req_init(c, &h, CAMERAD_MSG_GOODBYE, sizeof(h));
		(void)send_oneway(c, &h);
	}
	while (c->streams != NULL)
		stream_forget(c, c->streams->id);
	for (i = 0; i < c->ncameras; i++)
		camera_entry_free(&c->cameras[i]);
	free(c->cameras);
	fds_close(c);
	if (c->sock >= 0)
		close(c->sock);
	free(c->rx);
	mach_port_destruct(mach_task_self(), c->reply, 0, 0);
	mach_port_deallocate(mach_task_self(), c->server);
	free(c);
}

int
camera_connection_fd(camera_connection_t *c)
{
	return (c->sock);
}

int
camera_dispatch(camera_connection_t *c, camera_event_fn fn, void *ctx)
{
	int total = 0, n, r;

	if (c->dead) {
		errno = EPIPE;
		return (-1);
	}
	for (;;) {
		r = sock_read(c);
		if (r < 0) {
			c->dead = true;
			/* Hand over what came before the end. */
			n = drain(c, fn, ctx);
			if (n > 0)
				return (total + n);
			errno = EPIPE;
			return (-1);
		}
		n = drain(c, fn, ctx);
		if (n < 0)
			return (-1);
		total += n;
		if (r == 0)
			return (total);
	}
}

size_t
camera_count(camera_connection_t *c)
{
	return (c->ncameras);
}

const camera_info_t *
camera_at(camera_connection_t *c, size_t index)
{
	return (index < c->ncameras ? &c->cameras[index].info : NULL);
}

const camera_info_t *
camera_find(camera_connection_t *c, uint32_t camera_id)
{
	ssize_t i = camera_index(c, camera_id);

	return (i >= 0 ? &c->cameras[i].info : NULL);
}

int
camera_running_mode(camera_connection_t *c, uint32_t camera_id,
    camera_mode_t *mode)
{
	ssize_t i = camera_index(c, camera_id);

	if (i < 0) {
		errno = ENOENT;
		return (-1);
	}
	if (!c->cameras[i].running)
		return (0);
	if (mode != NULL)
		*mode = c->cameras[i].run_mode;
	return (1);
}

uint32_t
camera_open(camera_connection_t *c, uint32_t camera_id,
    const camera_mode_t *mode)
{
	camerad_req_open_t m;
	camerad_reply_t r;

	req_init(c, &m.hdr, CAMERAD_MSG_OPEN, sizeof(m));
	m.camera_id = camera_id;
	if (mode != NULL) {
		m.mode.format = mode->format;
		m.mode.width = mode->width;
		m.mode.height = mode->height;
		m.mode.interval = mode->interval;
	}
	if (send_rpc(c, &m.hdr, &r) < 0)
		return (0);
	return (r.u.open.stream);
}

int
camera_close(camera_connection_t *c, uint32_t stream)
{
	camerad_req_stream_t m;

	stream_forget(c, stream);
	req_init(c, &m.hdr, CAMERAD_MSG_CLOSE, sizeof(m));
	m.stream = stream;
	return (send_rpc(c, &m.hdr, NULL));
}

const void *
camera_frame_data(camera_connection_t *c, const camera_frame_t *f)
{
	struct stream *s = stream_find(c, f->stream);

	if (s == NULL || f->index >= s->count)
		return (NULL);
	return (s->base + (size_t)f->index * s->slot_size);
}

void
camera_frame_release(camera_connection_t *c, const camera_frame_t *f)
{
	camerad_req_stream_t m;

	if (stream_find(c, f->stream) == NULL)
		return;
	req_init(c, &m.hdr, CAMERAD_MSG_RELEASE, sizeof(m));
	m.stream = f->stream;
	m.index = f->index;
	(void)send_oneway(c, &m.hdr);
}

const char *
camera_format_name(uint32_t format, char *buf)
{
	int i;

	for (i = 0; i < 4; i++) {
		char ch = (char)((format >> (8 * i)) & 0xff);

		buf[i] = (ch >= 0x20 && ch < 0x7f) ? ch : '?';
	}
	buf[4] = '\0';
	return (buf);
}
