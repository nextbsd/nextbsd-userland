/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * client.c - connected programs: the event socket, the camera list they
 * are sent, and their streams with the shared-memory frame buffers.
 */

#include <sys/types.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "camerad.h"

/* A client with more than this waiting to go out gets no frames. */
#define	BACKLOG_BYTES	(64 * 1024)
/* A client must connect its socket this soon after HELLO. */
#define	AUTH_TIMEOUT_S	10

struct outmsg {
	STAILQ_ENTRY(outmsg) link;
	size_t		len;
	size_t		off;
	int		fd;		/* sent with the first byte, then closed */
	uint8_t		data[];
};

/* An accepted socket that hasn't said who it is yet. */
struct conn {
	int		fd;
	dispatch_source_t rd;
	bool		done;
};

static TAILQ_HEAD(, client) g_clients = TAILQ_HEAD_INITIALIZER(g_clients);
static uint32_t		g_next_client_id = 1;
static uint32_t		g_next_stream_id = 1;
static int		g_listen_fd = -1;
static dispatch_source_t g_listen_src;
extern const char	*g_socket_path;

_Static_assert(sizeof(camerad_ev_camera_t) % 8 == 0, "event alignment");
_Static_assert(sizeof(camerad_wire_mode_t) % 8 == 0, "event alignment");
_Static_assert(sizeof(camerad_ev_frame_t) % 8 == 0, "event alignment");
_Static_assert(sizeof(camerad_ev_stream_state_t) % 8 == 0, "event alignment");
_Static_assert(sizeof(camerad_ev_stream_buffers_t) % 8 == 0,
    "event alignment");

/* ---- output ---- */

static void client_flush(struct client *c);

static void
kill_later_cb(void *arg)
{
	struct client *c = client_lookup_id((uint32_t)(uintptr_t)arg);

	if (c != NULL)
		client_kill(c);
}

/*
 * A send failed. The client goes, but not now: the caller may be walking a
 * camera's watchers or a client's streams, which killing it would change
 * under it. Until then nothing more is sent to it.
 */
static void
client_kill_later(struct client *c)
{
	if (c->failed)
		return;
	c->failed = true;
	dispatch_async_f(g_main_q, (void *)(uintptr_t)c->id, kill_later_cb);
}

static void
wr_enable(struct client *c, bool on)
{
	if (c->wr == NULL || c->wr_active == on)
		return;
	c->wr_active = on;
	if (on)
		dispatch_resume(c->wr);
	else
		dispatch_suspend(c->wr);
}

static void
outmsg_free(struct outmsg *m)
{
	if (m->fd >= 0)
		close(m->fd);
	free(m);
}

static void
client_flush(struct client *c)
{
	union {
		struct cmsghdr	hdr;
		char		buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct outmsg *m;
	struct msghdr msg;
	struct cmsghdr *cmsg;
	struct iovec iov;
	ssize_t n;

	if (c->sock < 0 || c->dead || c->failed)
		return;
	while ((m = STAILQ_FIRST(&c->outq)) != NULL) {
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = m->data + m->off;
		iov.iov_len = m->len - m->off;
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		if (m->off == 0 && m->fd >= 0) {
			memset(&cm, 0, sizeof(cm));
			msg.msg_control = cm.buf;
			msg.msg_controllen = sizeof(cm.buf);
			cmsg = CMSG_FIRSTHDR(&msg);
			cmsg->cmsg_level = SOL_SOCKET;
			cmsg->cmsg_type = SCM_RIGHTS;
			cmsg->cmsg_len = CMSG_LEN(sizeof(int));
			memcpy(CMSG_DATA(cmsg), &m->fd, sizeof(int));
		}
		n = sendmsg(c->sock, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EAGAIN || errno == EINTR) {
				wr_enable(c, true);
				return;
			}
			cam_debug("client %u: send: %s", c->id, strerror(errno));
			client_kill_later(c);
			return;
		}
		if (m->fd >= 0 && n > 0) {
			close(m->fd);
			m->fd = -1;
		}
		m->off += (size_t)n;
		c->out_bytes -= (size_t)n;
		if (m->off < m->len) {
			wr_enable(c, true);
			return;
		}
		STAILQ_REMOVE_HEAD(&c->outq, link);
		free(m);
	}
	wr_enable(c, false);
}

/* Queue an event (and a descriptor to pass with it, dup'd) and send. */
void
client_send(struct client *c, const void *ev, size_t size, int fd)
{
	struct outmsg *m;

	if (c->dead || c->failed)
		return;
	m = malloc(sizeof(*m) + size);
	if (m == NULL) {
		client_kill_later(c);
		return;
	}
	m->len = size;
	m->off = 0;
	m->fd = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
	if (fd >= 0 && m->fd < 0) {
		free(m);
		client_kill_later(c);
		return;
	}
	memcpy(m->data, ev, size);
	STAILQ_INSERT_TAIL(&c->outq, m, link);
	c->out_bytes += size;
	client_flush(c);
}

bool
client_backlogged(const struct client *c)
{
	return (c->sock < 0 || c->failed || c->out_bytes > BACKLOG_BYTES);
}

/* ---- the camera list ---- */

static void client_send_camera_mode(struct client *, const struct camera *);

void
client_send_camera(struct client *c, const struct camera *cam)
{
	camerad_ev_camera_t *ev;
	size_t size;

	size = sizeof(*ev) + cam->nmodes * sizeof(camerad_wire_mode_t);
	ev = calloc(1, size);
	if (ev == NULL)
		return;
	ev->hdr.size = (uint32_t)size;
	ev->hdr.type = CAMERAD_EV_CAMERA;
	ev->camera_id = cam->id;
	ev->vendor_id = cam->vendor_id;
	ev->product_id = cam->product_id;
	ev->registry_id = cam->registry_id;
	strlcpy(ev->name, cam->name, sizeof(ev->name));
	strlcpy(ev->manufacturer, cam->manufacturer, sizeof(ev->manufacturer));
	strlcpy(ev->serial, cam->serial, sizeof(ev->serial));
	strlcpy(ev->location, cam->location, sizeof(ev->location));
	ev->mode_count = cam->nmodes;
	memcpy(ev->modes, cam->modes, cam->nmodes * sizeof(camerad_wire_mode_t));
	client_send(c, ev, size, -1);
	free(ev);
	if (cam->running)
		client_send_camera_mode(c, cam);
}

/* Whether the camera runs, and in what mode. */
static void
client_send_camera_mode(struct client *c, const struct camera *cam)
{
	camerad_ev_camera_mode_t ev;

	memset(&ev, 0, sizeof(ev));
	ev.hdr.size = sizeof(ev);
	ev.hdr.type = CAMERAD_EV_CAMERA_MODE;
	ev.camera_id = cam->id;
	ev.running = cam->running ? 1 : 0;
	if (cam->running)
		ev.mode = cam->mode;
	client_send(c, &ev, sizeof(ev), -1);
}

/* The camera turned on or off: tell everybody. */
void
clients_camera_mode(const struct camera *cam)
{
	struct client *c, *next;

	TAILQ_FOREACH_SAFE(c, &g_clients, link, next)
		if (c->sock >= 0)
			client_send_camera_mode(c, cam);
}

void
clients_camera_added(const struct camera *cam)
{
	struct client *c, *next;

	TAILQ_FOREACH_SAFE(c, &g_clients, link, next)
		if (c->sock >= 0)
			client_send_camera(c, cam);
}

void
clients_camera_removed(const struct camera *cam)
{
	camerad_ev_camera_removed_t ev;
	struct client *c, *cnext;
	struct stream *s, *snext;

	memset(&ev, 0, sizeof(ev));
	ev.hdr.size = sizeof(ev);
	ev.hdr.type = CAMERAD_EV_CAMERA_REMOVED;
	ev.camera_id = cam->id;
	TAILQ_FOREACH_SAFE(c, &g_clients, link, cnext) {
		TAILQ_FOREACH_SAFE(s, &c->streams, c_link, snext)
			if (s->camera == cam)
				stream_end(s, CAMERAD_STREAM_STOPPED, ENODEV);
		if (c->sock >= 0)
			client_send(c, &ev, sizeof(ev), -1);
	}
}

/* ---- streams ---- */

struct stream *
stream_new(struct client *c, struct camera *cam, const camerad_mode_t *want)
{
	struct stream *s;

	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return (NULL);
	s->client = c;
	s->camera = cam;
	s->id = g_next_stream_id++;
	if (g_next_stream_id == 0)
		g_next_stream_id = 1;
	s->want = *want;
	s->memfd = -1;
	s->state = CAMERAD_STREAM_PENDING;
	TAILQ_INSERT_TAIL(&c->streams, s, c_link);
	return (s);
}

struct stream *
stream_lookup(struct client *c, uint32_t id)
{
	struct stream *s;

	TAILQ_FOREACH(s, &c->streams, c_link)
		if (s->id == id)
			return (s);
	return (NULL);
}

void
stream_send_state(struct stream *s, uint32_t state, int error)
{
	camerad_ev_stream_state_t ev;

	memset(&ev, 0, sizeof(ev));
	ev.hdr.size = sizeof(ev);
	ev.hdr.type = CAMERAD_EV_STREAM_STATE;
	ev.stream = s->id;
	ev.camera_id = s->camera != NULL ? s->camera->id : 0;
	ev.state = state;
	ev.error = error;
	if (state == CAMERAD_STREAM_RUNNING && s->camera != NULL)
		ev.mode = s->camera->mode;
	client_send(s->client, &ev, sizeof(ev), -1);
}

/*
 * The frame buffers: one memfd of CAMERAD_STREAM_SLOTS slots, sealed so
 * the client can't shrink it under camerad, mapped here and sent.
 */
int
stream_buffers_make(struct stream *s, size_t frame_size)
{
	camerad_ev_stream_buffers_t ev;
	size_t page = (size_t)getpagesize();
	size_t slot, len;
	void *p;
	int fd;

	slot = (frame_size + page - 1) & ~(page - 1);
	len = slot * CAMERAD_STREAM_SLOTS;
	fd = memfd_create("camerad-frames", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0) {
		cam_log("memfd_create: %s", strerror(errno));
		return (ENOMEM);
	}
	if (ftruncate(fd, (off_t)len) < 0) {
		cam_log("ftruncate %zu: %s", len, strerror(errno));
		close(fd);
		return (ENOMEM);
	}
	p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		cam_log("mmap %zu: %s", len, strerror(errno));
		close(fd);
		return (ENOMEM);
	}
	if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW |
	    F_SEAL_SEAL) < 0)
		cam_log("memfd seals: %s", strerror(errno));
	s->base = p;
	s->slot_size = slot;
	memset(s->held, 0, sizeof(s->held));

	memset(&ev, 0, sizeof(ev));
	ev.hdr.size = sizeof(ev);
	ev.hdr.type = CAMERAD_EV_STREAM_BUFFERS;
	ev.stream = s->id;
	ev.count = CAMERAD_STREAM_SLOTS;
	ev.slot_size = slot;
	client_send(s->client, &ev, sizeof(ev), fd);
	close(fd);
	return (0);
}

/* End a stream: tell the client (unless it's gone), stop watching, free. */
void
stream_end(struct stream *s, uint32_t state, int error)
{
	struct client *c = s->client;

	if (!c->dead && state != 0)
		stream_send_state(s, state, error);
	if (s->camera != NULL)
		cam_log("client %u (%s, pid %d): stream %u on camera %u ends "
		    "(%s%s%s), %llu frames sent", c->id, c->name, (int)c->pid,
		    s->id, s->camera->id,
		    state == CAMERAD_STREAM_DENIED ? "denied" : "stopped",
		    error ? ": " : "", error ? strerror(error) : "",
		    (unsigned long long)s->frames);
	camera_detach(s);
	if (s->base != NULL)
		munmap(s->base, (size_t)(s->slot_size * CAMERAD_STREAM_SLOTS));
	TAILQ_REMOVE(&c->streams, s, c_link);
	free(s);
}

/* ---- clients ---- */

static void
exe_path(pid_t pid, char *buf, size_t len)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, (int)pid };
	size_t n = len;

	buf[0] = '\0';
	if (pid <= 0 || sysctl(mib, 4, buf, &n, NULL, 0) < 0)
		buf[0] = '\0';
}

static void
auth_timeout(void *arg)
{
	uint32_t id = (uint32_t)(uintptr_t)arg;
	struct client *c;

	TAILQ_FOREACH(c, &g_clients, link) {
		if (c->id == id && c->sock < 0) {
			cam_log("client %u (%s) never connected its socket",
			    c->id, c->name);
			client_kill(c);
			return;
		}
	}
}

struct client *
client_new(pid_t pid, uid_t euid, const char *name)
{
	struct client *c;

	c = calloc(1, sizeof(*c));
	if (c == NULL)
		return (NULL);
	c->id = g_next_client_id++;
	arc4random_buf(&c->token, sizeof(c->token));
	c->pid = pid;
	c->euid = euid;
	c->sock = -1;
	strlcpy(c->name, name, sizeof(c->name));
	exe_path(pid, c->path, sizeof(c->path));
	STAILQ_INIT(&c->outq);
	TAILQ_INIT(&c->streams);
	TAILQ_INSERT_TAIL(&g_clients, c, link);
	cam_log("client %u: %s, pid %d, uid %d, %s", c->id,
	    c->name[0] ? c->name : "(no name)", (int)pid, (int)euid,
	    c->path[0] ? c->path : "(unknown executable)");
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)AUTH_TIMEOUT_S * NSEC_PER_SEC), g_main_q,
	    (void *)(uintptr_t)c->id, auth_timeout);
	return (c);
}

struct client *
client_lookup(uint32_t id, uint64_t token)
{
	struct client *c;

	TAILQ_FOREACH(c, &g_clients, link)
		if (c->id == id && c->token == token && !c->dead)
			return (c);
	return (NULL);
}

struct client *
client_lookup_id(uint32_t id)
{
	struct client *c;

	TAILQ_FOREACH(c, &g_clients, link)
		if (c->id == id && !c->dead)
			return (c);
	return (NULL);
}

static void
client_free(struct client *c)
{
	struct outmsg *m;

	while ((m = STAILQ_FIRST(&c->outq)) != NULL) {
		STAILQ_REMOVE_HEAD(&c->outq, link);
		outmsg_free(m);
	}
	if (c->sock >= 0)
		close(c->sock);
	free(c);
}

/*
 * Each socket source's cancel handler drops one reference; the last one
 * closes the descriptor and frees the client (libdispatch wants the
 * descriptor open until its sources are cancelled).
 */
static void
source_cancelled(void *arg)
{
	struct client *c = arg;

	if (--c->nsources == 0)
		client_free(c);
}

void
client_kill(struct client *c)
{
	struct stream *s;

	if (c->dead)
		return;
	c->dead = true;
	cam_log("client %u (%s, pid %d) disconnected", c->id, c->name,
	    (int)c->pid);
	while ((s = TAILQ_FIRST(&c->streams)) != NULL)
		stream_end(s, 0, 0);
	TAILQ_REMOVE(&g_clients, c, link);
	if (c->nsources == 0) {
		dispatch_async_f(g_main_q, c, (dispatch_function_t)client_free);
		return;
	}
	if (c->wr != NULL) {
		/* A suspended source doesn't run its cancel handler. */
		if (!c->wr_active)
			dispatch_resume(c->wr);
		dispatch_source_cancel(c->wr);
		dispatch_release(c->wr);
		c->wr = NULL;
	}
	if (c->rd != NULL) {
		dispatch_source_cancel(c->rd);
		dispatch_release(c->rd);
		c->rd = NULL;
	}
}

static void
client_readable(void *arg)
{
	struct client *c = arg;
	char buf[256];
	ssize_t n;

	if (c->dead)
		return;
	/* Clients send nothing after AUTH; this is only for the end. */
	n = recv(c->sock, buf, sizeof(buf), MSG_DONTWAIT);
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		client_kill(c);
}

static void
client_writable(void *arg)
{
	client_flush(arg);
}

static void
client_welcome(struct client *c)
{
	camerad_ev_welcome_t w;
	camerad_ev_header_t done;
	struct camera *cam;

	memset(&w, 0, sizeof(w));
	w.hdr.size = sizeof(w);
	w.hdr.type = CAMERAD_EV_WELCOME;
	w.client_id = c->id;
	w.protocol_version = CAMERAD_PROTOCOL_VERSION;
	client_send(c, &w, sizeof(w), -1);
	TAILQ_FOREACH(cam, &g_cameras, link)
		if (!cam->gone)
			client_send_camera(c, cam);
	done.size = sizeof(done);
	done.type = CAMERAD_EV_CAMERAS_DONE;
	client_send(c, &done, sizeof(done), -1);
}

static void
conn_cancelled(void *arg)
{
	struct conn *k = arg;

	if (k->fd >= 0)
		close(k->fd);
	free(k);
}

/* The descriptor is closed by the cancel handler, unless it moved on. */
static void
conn_close(struct conn *k)
{
	if (k->done)
		return;
	k->done = true;
	dispatch_source_cancel(k->rd);
	dispatch_release(k->rd);
}

static void
conn_readable(void *arg)
{
	struct conn *k = arg;
	camerad_sock_auth_t auth;
	struct xucred xuc;
	struct client *c;
	socklen_t len;
	ssize_t n;
	int sz;

	if (k->done)
		return;
	n = recv(k->fd, &auth, sizeof(auth), MSG_DONTWAIT | MSG_PEEK);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n > 0 && n < (ssize_t)sizeof(auth))
		return;		/* wait for all of it */
	if (n == (ssize_t)sizeof(auth))
		n = recv(k->fd, &auth, sizeof(auth), MSG_DONTWAIT);
	if (n != (ssize_t)sizeof(auth) || auth.type != CAMERAD_SOCK_AUTH ||
	    auth.size != sizeof(auth)) {
		conn_close(k);
		return;
	}
	c = client_lookup(auth.client_id, auth.token);
	if (c == NULL || c->sock >= 0) {
		cam_log("socket: authentication failed for client %u",
		    auth.client_id);
		conn_close(k);
		return;
	}
	len = sizeof(xuc);
	memset(&xuc, 0, sizeof(xuc));
	if (getsockopt(k->fd, 0 /* SOL_LOCAL */, LOCAL_PEERCRED, &xuc,
	    &len) == 0 && xuc.cr_version == XUCRED_VERSION &&
	    xuc.cr_pid != 0 && c->pid > 0 && xuc.cr_pid != c->pid) {
		cam_log("client %u: socket pid %d isn't Mach pid %d", c->id,
		    (int)xuc.cr_pid, (int)c->pid);
		conn_close(k);
		return;
	}

	/* The descriptor moves to the client. */
	c->sock = k->fd;
	k->fd = -1;
	conn_close(k);
	c->nsources = 2;
	sz = 512 * 1024;
	(void)setsockopt(c->sock, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	c->rd = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
	    (uintptr_t)c->sock, 0, g_main_q);
	c->wr = dispatch_source_create(DISPATCH_SOURCE_TYPE_WRITE,
	    (uintptr_t)c->sock, 0, g_main_q);
	if (c->rd == NULL || c->wr == NULL) {
		/* Only at startup-sized memory trouble; leak the source. */
		c->rd = c->wr = NULL;
		c->nsources = 0;
		client_kill(c);
		return;
	}
	dispatch_set_context(c->rd, c);
	dispatch_set_context(c->wr, c);
	dispatch_source_set_event_handler_f(c->rd, client_readable);
	dispatch_source_set_event_handler_f(c->wr, client_writable);
	dispatch_source_set_cancel_handler_f(c->rd, source_cancelled);
	dispatch_source_set_cancel_handler_f(c->wr, source_cancelled);
	c->wr_active = false;	/* created suspended */
	dispatch_resume(c->rd);
	cam_debug("client %u: socket connected", c->id);
	client_welcome(c);
}

static void
listen_readable(void *arg)
{
	struct conn *k;
	int fd;

	(void)arg;
	for (;;) {
		fd = accept4(g_listen_fd, NULL, NULL,
		    SOCK_CLOEXEC | SOCK_NONBLOCK);
		if (fd < 0)
			return;
		k = calloc(1, sizeof(*k));
		if (k == NULL) {
			close(fd);
			continue;
		}
		k->fd = fd;
		k->rd = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
		    (uintptr_t)fd, 0, g_main_q);
		if (k->rd == NULL) {
			close(fd);
			free(k);
			continue;
		}
		dispatch_set_context(k->rd, k);
		dispatch_source_set_event_handler_f(k->rd, conn_readable);
		dispatch_source_set_cancel_handler_f(k->rd, conn_cancelled);
		dispatch_resume(k->rd);
	}
}

int
clients_init(void)
{
	struct sockaddr_un sun;

	memset(&sun, 0, sizeof(sun));
	sun.sun_family = AF_UNIX;
	if (strlcpy(sun.sun_path, g_socket_path, sizeof(sun.sun_path)) >=
	    sizeof(sun.sun_path)) {
		cam_log("socket path too long: %s", g_socket_path);
		return (-1);
	}
	g_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC |
	    SOCK_NONBLOCK, 0);
	if (g_listen_fd < 0) {
		cam_log("socket: %s", strerror(errno));
		return (-1);
	}
	(void)unlink(g_socket_path);
	if (bind(g_listen_fd, (struct sockaddr *)&sun, sizeof(sun)) < 0) {
		cam_log("bind %s: %s", g_socket_path, strerror(errno));
		return (-1);
	}
	/* Anyone may connect: the token from the Mach HELLO decides. */
	(void)chmod(g_socket_path, 0666);
	if (listen(g_listen_fd, 64) < 0) {
		cam_log("listen: %s", strerror(errno));
		return (-1);
	}
	g_listen_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
	    (uintptr_t)g_listen_fd, 0, g_main_q);
	if (g_listen_src == NULL)
		return (-1);
	dispatch_source_set_event_handler_f(g_listen_src, listen_readable);
	dispatch_resume(g_listen_src);
	return (0);
}
