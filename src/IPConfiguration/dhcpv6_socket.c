/*
 * dhcpv6_socket.c — the DHCPv6 client socket (#424).
 *
 * See dhcpv6_socket.h. Apple's bootp-268.1
 * IPConfiguration.bproj/DHCPv6Socket.c: its run-loop read callback is a
 * dispatch read source here, and each client takes packets from a small
 * queue instead of being called back. A queued packet wakes the client's
 * wait through ipcfg_wake() (nextbsd/nextbsd#1121); nothing polls.
 */
#include "dhcpv6_socket.h"

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <net/if.h>
#include <netinet/in.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "DHCPv6.h"
#include "ipcfg_wait.h"

#define	DHCPV6_SOCK_QUEUE	8
#define	DHCPV6_SOCK_PKT_MAX	1500

struct queued_pkt {
	int	len;
	uint8_t	data[DHCPV6_SOCK_PKT_MAX];
};

struct dhcpv6_sock {
	struct dhcpv6_sock	*next;
	char			ifname[IFNAMSIZ];
	unsigned		ifindex;
	struct queued_pkt	queue[DHCPV6_SOCK_QUEUE];
	unsigned		head;
	unsigned		count;
};

static pthread_mutex_t		g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dhcpv6_sock	*g_socks;
static int			g_fd = -1;
static dispatch_source_t	g_src;		/* reads g_fd */
static dispatch_queue_t		g_queue;

static const struct in6_addr	dhcpv6_all_servers_and_relay_agents =
    All_DHCP_Relay_Agents_and_Servers_INIT;

static void
xlog(const char *fmt, ...)
{
	va_list ap;

	(void)fprintf(stderr, "ipconfigd[dhcpv6] ");
	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
	(void)fflush(stderr);
}

static int
open_dhcpv6_socket(void)
{
	struct sockaddr_in6 me;
	int opt = 1, sockfd;

	sockfd = socket(AF_INET6, SOCK_DGRAM, 0);
	if (sockfd < 0) {
		xlog("socket failed: %s", strerror(errno));
		return (-1);
	}
	(void)memset(&me, 0, sizeof(me));
	me.sin6_family = AF_INET6;
	me.sin6_len = sizeof(me);
	me.sin6_port = htons(DHCPV6_CLIENT_PORT);
	if (bind(sockfd, (struct sockaddr *)&me, sizeof(me)) != 0) {
		xlog("bind failed: %s", strerror(errno));
		goto failed;
	}
	/* ask for packet info */
	if (setsockopt(sockfd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &opt,
	    sizeof(opt)) != 0) {
		xlog("setsockopt(IPV6_RECVPKTINFO) failed: %s",
		    strerror(errno));
		goto failed;
	}
	/* The read source drains it until EAGAIN. */
	(void)fcntl(sockfd, F_SETFL, fcntl(sockfd, F_GETFL) | O_NONBLOCK);
	return (sockfd);

failed:
	(void)close(sockfd);
	return (-1);
}

/* DHCPv6SocketDemux(): hand the packet to the handle for its interface. */
static void
demux(int if_index, const uint8_t *pkt, int pkt_len)
{
	struct dhcpv6_sock *s;

	if (pkt_len < DHCPV6_PACKET_HEADER_LENGTH)
		return;
	for (s = g_socks; s != NULL; s = s->next) {
		struct queued_pkt *q;

		if (s->ifindex != (unsigned)if_index)
			continue;
		if (s->count == DHCPV6_SOCK_QUEUE) {
			/* Full: the oldest goes. */
			s->head = (s->head + 1) % DHCPV6_SOCK_QUEUE;
			s->count--;
		}
		q = &s->queue[(s->head + s->count) % DHCPV6_SOCK_QUEUE];
		q->len = pkt_len;
		(void)memcpy(q->data, pkt, (size_t)pkt_len);
		s->count++;
		ipcfg_wake();
	}
}

/*
 * DHCPv6SocketRead(): the read source's handler, on g_queue. Drains
 * whatever has arrived on `fd` and returns to sleep.
 */
static void
read_ready(void *ctx)
{
	int fd = (int)(intptr_t)ctx;
	uint8_t buf[DHCPV6_SOCK_PKT_MAX];
	char cmsgbuf[CMSG_SPACE(sizeof(struct in6_pktinfo))];

	for (;;) {
		struct sockaddr_in6 from;
		struct iovec iov;
		struct msghdr mhdr;
		struct cmsghdr *cm;
		struct in6_pktinfo pi;
		bool have_pi = false;
		ssize_t n;

		iov.iov_base = buf;
		iov.iov_len = sizeof(buf);
		(void)memset(&mhdr, 0, sizeof(mhdr));
		mhdr.msg_name = &from;
		mhdr.msg_namelen = sizeof(from);
		mhdr.msg_iov = &iov;
		mhdr.msg_iovlen = 1;
		mhdr.msg_control = cmsgbuf;
		mhdr.msg_controllen = sizeof(cmsgbuf);

		n = recvmsg(fd, &mhdr, 0);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				xlog("recvmsg failed: %s", strerror(errno));
			return;
		}
		for (cm = CMSG_FIRSTHDR(&mhdr); cm != NULL;
		    cm = CMSG_NXTHDR(&mhdr, cm)) {
			if (cm->cmsg_level != IPPROTO_IPV6 ||
			    cm->cmsg_type != IPV6_PKTINFO ||
			    cm->cmsg_len < CMSG_LEN(sizeof(pi)))
				continue;
			(void)memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
			have_pi = true;
		}
		if (!have_pi) {
			xlog("missing IPV6_PKTINFO");
			continue;
		}
		(void)pthread_mutex_lock(&g_lock);
		/* A socket replaced since this read was queued is not demuxed. */
		if (g_fd == fd)
			demux((int)pi.ipi6_ifindex, buf, (int)n);
		(void)pthread_mutex_unlock(&g_lock);
	}
}

/* The read source is gone: its socket closes with it. */
static void
read_cancelled(void *ctx)
{
	(void)close((int)(intptr_t)ctx);
}

/* Open the socket and start its read source if need be. Caller holds g_lock. */
static void
ensure_open_locked(void)
{
	int fd;

	if (g_fd >= 0)
		return;
	if (g_queue == NULL)
		g_queue = dispatch_queue_create(
		    "org.nextbsd.ipconfigd.dhcpv6-socket", NULL);
	if (g_queue == NULL)
		return;
	fd = open_dhcpv6_socket();
	if (fd < 0)
		return;
	g_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,
	    (uintptr_t)fd, 0, g_queue);
	if (g_src == NULL) {
		xlog("dispatch_source_create failed");
		(void)close(fd);
		return;
	}
	dispatch_set_context(g_src, (void *)(intptr_t)fd);
	dispatch_source_set_event_handler_f(g_src, read_ready);
	dispatch_source_set_cancel_handler_f(g_src, read_cancelled);
	dispatch_resume(g_src);
	g_fd = fd;
}

/* The last handle went: cancel the source, which closes the socket. */
static void
close_locked(void)
{
	if (g_fd < 0)
		return;
	dispatch_source_cancel(g_src);
	dispatch_release(g_src);
	g_src = NULL;
	g_fd = -1;
}

struct dhcpv6_sock *
dhcpv6_socket_create(const char *ifname, unsigned ifindex)
{
	struct dhcpv6_sock *s;

	s = calloc(1, sizeof(*s));
	if (s == NULL)
		return (NULL);
	(void)strlcpy(s->ifname, ifname, sizeof(s->ifname));
	s->ifindex = ifindex;

	(void)pthread_mutex_lock(&g_lock);
	s->next = g_socks;
	g_socks = s;
	ensure_open_locked();
	(void)pthread_mutex_unlock(&g_lock);
	return (s);
}

void
dhcpv6_socket_release(struct dhcpv6_sock **sock)
{
	struct dhcpv6_sock *s = *sock, **p;

	if (s == NULL)
		return;
	*sock = NULL;
	(void)pthread_mutex_lock(&g_lock);
	for (p = &g_socks; *p != NULL; p = &(*p)->next) {
		if (*p == s) {
			*p = s->next;
			break;
		}
	}
	if (g_socks == NULL)
		close_locked();
	(void)pthread_mutex_unlock(&g_lock);
	free(s);
}

/* S_send_packet(). */
int
dhcpv6_socket_transmit(struct dhcpv6_sock *sock, const void *pkt, int len)
{
	char cmsgbuf[CMSG_SPACE(sizeof(struct in6_pktinfo))];
	struct sockaddr_in6 dst;
	struct iovec iov;
	struct msghdr mhdr;
	struct cmsghdr *cm;
	struct in6_pktinfo pi;
	ssize_t n;
	int fd;

	(void)pthread_mutex_lock(&g_lock);
	ensure_open_locked();
	fd = g_fd;
	(void)pthread_mutex_unlock(&g_lock);
	if (fd < 0)
		return (EADDRNOTAVAIL);

	(void)memset(&dst, 0, sizeof(dst));
	dst.sin6_family = AF_INET6;
	dst.sin6_len = sizeof(dst);
	dst.sin6_addr = dhcpv6_all_servers_and_relay_agents;
	dst.sin6_port = htons(DHCPV6_SERVER_PORT);
	/* Apple's stack takes the zone from the pktinfo; here it's required. */
	dst.sin6_scope_id = sock->ifindex;

	iov.iov_base = (void *)(uintptr_t)pkt;
	iov.iov_len = (size_t)len;
	(void)memset(&mhdr, 0, sizeof(mhdr));
	mhdr.msg_name = &dst;
	mhdr.msg_namelen = sizeof(dst);
	mhdr.msg_iov = &iov;
	mhdr.msg_iovlen = 1;
	mhdr.msg_control = cmsgbuf;
	mhdr.msg_controllen = sizeof(cmsgbuf);

	/* specify the outgoing interface */
	(void)memset(cmsgbuf, 0, sizeof(cmsgbuf));
	cm = CMSG_FIRSTHDR(&mhdr);
	cm->cmsg_level = IPPROTO_IPV6;
	cm->cmsg_type = IPV6_PKTINFO;
	cm->cmsg_len = CMSG_LEN(sizeof(pi));
	(void)memset(&pi, 0, sizeof(pi));
	pi.ipi6_ifindex = sock->ifindex;
	(void)memcpy(CMSG_DATA(cm), &pi, sizeof(pi));

	n = sendmsg(fd, &mhdr, 0);
	return (n == (ssize_t)len ? 0 : errno);
}

int
dhcpv6_socket_receive(struct dhcpv6_sock *sock, void *buf, size_t size)
{
	int len = 0;

	(void)pthread_mutex_lock(&g_lock);
	if (sock->count > 0) {
		const struct queued_pkt *q = &sock->queue[sock->head];

		len = q->len < (int)size ? q->len : (int)size;
		(void)memcpy(buf, q->data, (size_t)len);
		sock->head = (sock->head + 1) % DHCPV6_SOCK_QUEUE;
		sock->count--;
	}
	(void)pthread_mutex_unlock(&g_lock);
	return (len);
}
