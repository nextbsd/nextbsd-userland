/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * mach.c - the Mach service, org.nextbsd.camerad (CameraProtocol.h).
 *
 * A thread receives requests, with the audit trailer that names the
 * sender, and queues each one on g_main_q, where it is handled and
 * answered. This is how WindowServer receives (its server/mach.c), and
 * keeps all camera and client state on one queue.
 *
 * bootstrap_check_in() works both under launchd (the MachServices entry in
 * org.nextbsd.camerad.plist) and when camerad is started by hand, when
 * launchd creates the name in the caller's bootstrap.
 */

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <servers/bootstrap.h>

#include "camerad.h"

const char *bootstrap_strerror(kern_return_t);

#define	MAX_REQUEST	1024

struct mach_item {
	size_t		size;
	pid_t		pid;
	uid_t		euid;
	union {
		mach_msg_header_t	head;
		uint8_t			buf[MAX_REQUEST +
					    sizeof(mach_msg_audit_trailer_t)];
	} msg;
};

static mach_port_t g_service_port = MACH_PORT_NULL;
static pthread_t g_mach_thread;

static void
reply_send(struct mach_item *item, camerad_reply_t *r, size_t size)
{
	const camerad_req_header_t *h = (const void *)&item->msg.head;
	mach_msg_return_t kr;

	if (item->msg.head.msgh_remote_port == MACH_PORT_NULL)
		return;		/* one-way */
	r->head.msgh_bits = MACH_MSGH_BITS(
	    MACH_MSGH_BITS_REMOTE(item->msg.head.msgh_bits), 0);
	r->head.msgh_size = (mach_msg_size_t)size;
	r->head.msgh_remote_port = item->msg.head.msgh_remote_port;
	r->head.msgh_local_port = MACH_PORT_NULL;
	r->head.msgh_id = item->msg.head.msgh_id + 100;
	r->version = CAMERAD_PROTOCOL_VERSION;
	r->seq = h->seq;
	kr = mach_msg(&r->head, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
	    r->head.msgh_size, 0, MACH_PORT_NULL, 100, MACH_PORT_NULL);
	if (kr != MACH_MSG_SUCCESS) {
		cam_debug("reply to 0x%x failed (0x%x)",
		    item->msg.head.msgh_id, kr);
		mach_port_deallocate(mach_task_self(),
		    item->msg.head.msgh_remote_port);
	}
	item->msg.head.msgh_remote_port = MACH_PORT_NULL;
}

static void
reply_status(struct mach_item *item, int status)
{
	camerad_reply_t r;

	memset(&r, 0, sizeof(r));
	r.status = status;
	reply_send(item, &r, offsetof(camerad_reply_t, u));
}

extern const char *g_socket_path;

static void
handle_hello(struct mach_item *item)
{
	const camerad_req_hello_t *m = (const void *)&item->msg.head;
	camerad_reply_t r;
	struct client *c;
	char name[CAMERAD_MAX_NAME];

	if (item->size < sizeof(*m)) {
		reply_status(item, EINVAL);
		return;
	}
	memcpy(name, m->name, sizeof(name));
	name[sizeof(name) - 1] = '\0';
	c = client_new(item->pid, item->euid, name);
	if (c == NULL) {
		reply_status(item, ENOMEM);
		return;
	}
	memset(&r, 0, sizeof(r));
	r.u.hello.client_id = c->id;
	r.u.hello.token = c->token;
	strlcpy(r.u.hello.socket_path, g_socket_path,
	    sizeof(r.u.hello.socket_path));
	reply_send(item, &r, sizeof(r));
}

static void
handle_open(struct mach_item *item, struct client *c)
{
	const camerad_req_open_t *m = (const void *)&item->msg.head;
	camerad_mode_t mode;
	camerad_reply_t r;
	struct camera *cam;
	struct stream *s;
	char f[5];
	int err;

	if (item->size < sizeof(*m)) {
		reply_status(item, EINVAL);
		return;
	}
	cam = camera_by_id(m->camera_id);
	if (cam == NULL) {
		reply_status(item, ENOENT);
		return;
	}
	/* Refuse now what can't work; consent comes after. */
	err = camera_mode_resolve(cam, &m->mode, &mode);
	if (err != 0) {
		cam_log("client %u (%s): camera %u can't give %s %ux%u "
		    "interval %u: %s", c->id, c->name, cam->id,
		    fourcc_str(m->mode.format, f), m->mode.width,
		    m->mode.height, m->mode.interval, strerror(err));
		reply_status(item, err);
		return;
	}
	s = stream_new(c, cam, &m->mode);
	if (s == NULL) {
		reply_status(item, ENOMEM);
		return;
	}
	cam_log("client %u (%s, pid %d): stream %u on camera %u, %s %ux%u "
	    "at %.2f fps", c->id, c->name, (int)c->pid, s->id, cam->id,
	    fourcc_str(mode.format, f), mode.width, mode.height,
	    mode.interval ? 1e7 / mode.interval : 0.0);
	memset(&r, 0, sizeof(r));
	r.u.open.stream = s->id;
	reply_send(item, &r, sizeof(r));
	consent_request(c, cam, s);
}

static void
handle_close(struct mach_item *item, struct client *c)
{
	const camerad_req_stream_t *m = (const void *)&item->msg.head;
	struct stream *s;

	if (item->size < sizeof(*m)) {
		reply_status(item, EINVAL);
		return;
	}
	s = stream_lookup(c, m->stream);
	if (s == NULL) {
		reply_status(item, ENOENT);
		return;
	}
	stream_end(s, CAMERAD_STREAM_STOPPED, 0);
	reply_status(item, 0);
}

static void
handle_release(struct mach_item *item, struct client *c)
{
	const camerad_req_stream_t *m = (const void *)&item->msg.head;
	struct stream *s;

	if (item->size < sizeof(*m))
		return;
	s = stream_lookup(c, m->stream);
	if (s != NULL && m->index < CAMERAD_STREAM_SLOTS)
		s->held[m->index] = false;
}

static void
handle_item(void *arg)
{
	struct mach_item *item = arg;
	const camerad_req_header_t *h = (const void *)&item->msg.head;
	struct client *c;

	if (item->size < sizeof(*h) || h->version != CAMERAD_PROTOCOL_VERSION) {
		reply_status(item, EPROTO);
		goto done;
	}
	if (item->msg.head.msgh_id == CAMERAD_MSG_HELLO) {
		handle_hello(item);
		goto done;
	}
	c = client_lookup(h->client_id, h->token);
	if (c == NULL || (c->pid > 0 && item->pid > 0 && c->pid != item->pid)) {
		reply_status(item, EPERM);
		goto done;
	}
	switch (item->msg.head.msgh_id) {
	case CAMERAD_MSG_GOODBYE:
		client_kill(c);
		break;
	case CAMERAD_MSG_OPEN:
		handle_open(item, c);
		break;
	case CAMERAD_MSG_CLOSE:
		handle_close(item, c);
		break;
	case CAMERAD_MSG_RELEASE:
		handle_release(item, c);
		break;
	default:
		reply_status(item, EOPNOTSUPP);
		break;
	}
done:
	/* An answer never sent: give the send-once right back. */
	if (item->msg.head.msgh_remote_port != MACH_PORT_NULL)
		mach_port_deallocate(mach_task_self(),
		    item->msg.head.msgh_remote_port);
	free(item);
}

static void *
mach_thread_main(void *arg)
{
	struct mach_item *item = NULL;
	mach_msg_audit_trailer_t *tr;
	mach_msg_return_t kr;
	size_t off;

	(void)arg;
	for (;;) {
		if (item == NULL) {
			item = malloc(sizeof(*item));
			if (item == NULL) {
				sleep(1);
				continue;
			}
		}
		memset(&item->msg.head, 0, sizeof(item->msg.head));
		kr = mach_msg(&item->msg.head, MACH_RCV_MSG |
		    MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
		    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
		    0, sizeof(item->msg.buf), g_service_port,
		    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
		if (kr != MACH_MSG_SUCCESS) {
			if (kr == MACH_RCV_INVALID_NAME ||
			    kr == MACH_RCV_PORT_DIED) {
				cam_log("mach: service port gone (0x%x)", kr);
				break;
			}
			if (kr != MACH_RCV_INTERRUPTED)
				cam_log("mach: receive failed (0x%x)", kr);
			continue;
		}
		item->size = item->msg.head.msgh_size;
		item->pid = -1;
		item->euid = (uid_t)-1;
		off = (item->size + 3) & ~(size_t)3;
		if (off + sizeof(mach_msg_audit_trailer_t) <=
		    sizeof(item->msg.buf)) {
			tr = (mach_msg_audit_trailer_t *)(void *)
			    (item->msg.buf + off);
			if (tr->msgh_trailer_size >=
			    sizeof(mach_msg_audit_trailer_t)) {
				item->pid = (pid_t)tr->msgh_audit.val[5];
				item->euid = (uid_t)tr->msgh_audit.val[1];
			}
		}
		dispatch_async_f(g_main_q, item, handle_item);
		item = NULL;
	}
	free(item);
	return (NULL);
}

int
mach_start(const char *service)
{
	mach_port_limits_t limits;
	kern_return_t kr;

	kr = bootstrap_check_in(bootstrap_port, service, &g_service_port);
	if (kr != KERN_SUCCESS) {
		cam_log("bootstrap_check_in(%s): %s (%d)", service,
		    bootstrap_strerror(kr), kr);
		return (-1);
	}
	limits.mpl_qlimit = 1024;	/* RELEASEs come in bursts */
	(void)mach_port_set_attributes(mach_task_self(), g_service_port,
	    MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits,
	    MACH_PORT_LIMITS_INFO_COUNT);
	if (pthread_create(&g_mach_thread, NULL, mach_thread_main, NULL) != 0) {
		cam_log("can't start the Mach thread");
		return (-1);
	}
	cam_log("Mach service %s checked in", service);
	return (0);
}
