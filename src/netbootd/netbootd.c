/*
 * Copyright (C) 2026 The NextBSD Project
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * netbootd: org.nextbsd.netbootd, what Server.app's Network Boot runs. It
 * boots other computers on the wired network from the live ISOs serveradmin
 * netboot put in its folder:
 *
 *   DHCP  answers only network-boot clients, next to the network's own DHCP
 *         server and never instead of it (PXE's "proxyDHCP"): it says what to
 *         boot, and has no addresses to give out. So it can't disturb a
 *         network, and it can't run one that has no DHCP server either.
 *   TFTP  gives firmware iPXE.
 *   HTTP  gives iPXE a script that boots the ISO, and iPXE and then the live
 *         ISO's own /init the ISO.
 *
 * Who is answered, and with what:
 *   PXE firmware (vendor class PXEClient)   iPXE for its architecture
 *   iPXE (user class iPXE)                  the script's URL (it ignores a
 *                                           proxy's answer without a file)
 *   the live ISO (user class NextBSD)       root-path: the ISO's URL
 * Everyone else hears nothing. The last one is a plain DHCP client, which
 * needs a complete lease to accept an answer: it already has an address from
 * the network's own server, asks for that address again, and gets that same
 * address back with the root-path. An address is only ever echoed.
 *
 * Architectures come from DHCP option 93 (RFC 4578): BIOS, x86-64 UEFI and
 * arm64 UEFI. A client whose ISO isn't in the folder isn't answered.
 *
 * It binds its ports as root, then confines itself to its folder as nobody.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <net/if.h>
#ifdef __FreeBSD__
#include <net/if_dl.h>
#endif
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <ifaddrs.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define	HTTP_PORT	8069
#define	MAX_CHILDREN	64

/* The only files there are, for TFTP and HTTP alike. */
static const struct arch {
	const char	*loader;	/* iPXE */
	const char	*script;	/* what iPXE does: made here, no file */
	const char	*iso;
} archs[] = {
	{ "undionly.kpxe",	"NextBSD-amd64.ipxe",	"NextBSD-amd64.iso" },
	{ "ipxe-x86_64.efi",	"NextBSD-amd64.ipxe",	"NextBSD-amd64.iso" },
	{ "ipxe-arm64.efi",	"NextBSD-arm64.ipxe",	"NextBSD-arm64.iso" },
};

static int children;

static void
logmsg(const char *fmt, ...)
{
	char t[32];
	time_t now = time(NULL);
	va_list ap;

	strftime(t, sizeof(t), "%Y-%m-%d %H:%M:%S", localtime(&now));
	printf("%s ", t);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

/* fork() for one transfer, unless there are too many already. */
static pid_t
spawn_child(void)
{
	pid_t p;

	while (children > 0 && waitpid(-1, NULL, WNOHANG) > 0)
		children--;
	if (children >= MAX_CHILDREN)
		return (-1);
	if ((p = fork()) > 0)
		children++;
	return (p);
}

/* ---- DHCP ------------------------------------------------------------- */

struct bootp {
	uint8_t		op, htype, hlen, hops;
	uint32_t	xid;
	uint16_t	secs, flags;
	struct in_addr	ciaddr, yiaddr, siaddr, giaddr;
	uint8_t		chaddr[16];
	char		sname[64];
	char		file[128];
	uint8_t		magic[4];
	uint8_t		opts[1024];
} __attribute__((packed));

#define	BOOTP_HDR	offsetof(struct bootp, opts)
#define	BOOTP_MIN	300

enum { O_MASK = 1, O_REQIP = 50, O_LEASE = 51, O_TYPE = 53, O_SERVER = 54,
    O_VENDOR = 60, O_USER = 77, O_ARCH = 93, O_UUID = 97, O_ROOT = 17,
    O_PXE = 43, O_END = 255 };
enum { DISCOVER = 1, OFFER = 2, REQUEST = 3, ACK = 5 };

static const uint8_t magic[4] = { 99, 130, 83, 99 };

static const uint8_t *
opt(const struct bootp *b, size_t len, int want, int *olen)
{
	size_t i = 0, n = len - BOOTP_HDR;

	while (i < n && b->opts[i] != O_END) {
		if (b->opts[i] == 0) {
			i++;
			continue;
		}
		if (i + 2 > n || i + 2 + b->opts[i + 1] > n)
			return (NULL);
		if (b->opts[i] == want) {
			*olen = b->opts[i + 1];
			return (&b->opts[i + 2]);
		}
		i += 2 + b->opts[i + 1];
	}
	return (NULL);
}

static void
add(struct bootp *b, size_t *n, int code, const void *v, size_t len)
{
	b->opts[(*n)++] = (uint8_t)code;
	b->opts[(*n)++] = (uint8_t)len;
	memcpy(&b->opts[*n], v, len);
	*n += len;
}

/* User class, sent both plainly and as RFC 3004's counted strings. */
static bool
user_class(const struct bootp *b, size_t len, const char *want)
{
	int n;
	size_t w = strlen(want);
	const uint8_t *u = opt(b, len, O_USER, &n);

	if (u == NULL)
		return (false);
	return (((size_t)n == w && memcmp(u, want, w) == 0) ||
	    ((size_t)n == w + 1 && u[0] == w && memcmp(u + 1, want, w) == 0));
}

/* This computer's address on the interface, else any it has. */
static bool
own_address(const char *ifname, struct in_addr *a, struct in_addr *mask,
    struct in_addr *bcast)
{
	struct ifaddrs *ifa, *i;
	bool found = false, exact = false;

	if (getifaddrs(&ifa) == -1)
		return (false);
	for (i = ifa; i != NULL && !exact; i = i->ifa_next) {
		if (i->ifa_addr == NULL || i->ifa_addr->sa_family != AF_INET ||
		    i->ifa_netmask == NULL || (i->ifa_flags & IFF_LOOPBACK) ||
		    !(i->ifa_flags & IFF_BROADCAST) || !(i->ifa_flags & IFF_UP))
			continue;
		exact = strcmp(i->ifa_name, ifname) == 0;
		if (!exact && found)
			continue;
		*a = ((struct sockaddr_in *)(void *)i->ifa_addr)->sin_addr;
		*mask = ((struct sockaddr_in *)(void *)i->ifa_netmask)->sin_addr;
		bcast->s_addr = a->s_addr | ~mask->s_addr;
		found = true;
	}
	freeifaddrs(ifa);
	return (found);
}

/* A UDP socket that says which interface each packet came in on. */
static int
udp_socket(int port, bool broadcast)
{
	struct sockaddr_in sin;
	int on = 1, s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s == -1)
		err(1, "socket");
	(void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	if (broadcast)
		(void)setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
#ifdef IP_RECVIF
	(void)setsockopt(s, IPPROTO_IP, IP_RECVIF, &on, sizeof(on));
#else
	(void)setsockopt(s, IPPROTO_IP, IP_PKTINFO, &on, sizeof(on));
#endif
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons((uint16_t)port);
	if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) == -1)
		err(1, "UDP port %d", port);
	return (s);
}

static ssize_t
udp_recv(int s, void *buf, size_t len, struct sockaddr_in *from, char *ifname)
{
	union { struct cmsghdr h; char b[256]; } c;
	struct iovec iov = { buf, len };
	struct msghdr m;
	struct cmsghdr *h;
	ssize_t n;

	memset(&m, 0, sizeof(m));
	m.msg_name = from;
	m.msg_namelen = sizeof(*from);
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &c;
	m.msg_controllen = sizeof(c);
	ifname[0] = '\0';
	if ((n = recvmsg(s, &m, 0)) == -1)
		return (-1);
	for (h = CMSG_FIRSTHDR(&m); h != NULL; h = CMSG_NXTHDR(&m, h)) {
#ifdef IP_RECVIF
		if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_RECVIF) {
			struct sockaddr_dl dl;

			memcpy(&dl, CMSG_DATA(h),
			    offsetof(struct sockaddr_dl, sdl_data));
			if (dl.sdl_index != 0)
				(void)if_indextoname(dl.sdl_index, ifname);
		}
#else
		if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO) {
			struct in_pktinfo pi;

			memcpy(&pi, CMSG_DATA(h), sizeof(pi));
			(void)if_indextoname((unsigned)pi.ipi_ifindex, ifname);
		}
#endif
	}
	return (n);
}

/* To one client, or to all: 255.255.255.255, the only broadcast a client
 * without an address knows, out of the interface to belongs to. */
static ssize_t
udp_send(int s, const void *buf, size_t len, struct sockaddr_in *to,
    bool all, const char *ifname)
{
#ifdef IP_ONESBCAST
	int ones = all;

	(void)ifname;
	(void)setsockopt(s, IPPROTO_IP, IP_ONESBCAST, &ones, sizeof(ones));
#else
	int i = (int)htonl(all ? if_nametoindex(ifname) : 0);

	(void)setsockopt(s, IPPROTO_IP, IP_UNICAST_IF, &i, sizeof(i));
	if (all)
		to->sin_addr.s_addr = INADDR_BROADCAST;
#endif
	return (sendto(s, buf, len, 0, (struct sockaddr *)to, sizeof(*to)));
}

static void
dhcp(int s, bool pxeport)
{
	static struct bootp q, r;
	struct sockaddr_in from, to;
	struct in_addr me, mask, bcast, want = { 0 };
	const struct arch *a;
	const uint8_t *o;
	const char *who;
	char ifname[IF_NAMESIZE], url[128];
	uint8_t type;
	uint16_t code = 0;
	size_t len, n = 0;
	ssize_t got;
	int ol;
	bool all = false;
	struct stat st;

	if ((got = udp_recv(s, &q, sizeof(q), &from, ifname)) == -1)
		return;
	len = (size_t)got;
	if (len <= BOOTP_HDR || q.op != 1 || q.hlen > sizeof(q.chaddr) ||
	    memcmp(q.magic, magic, 4) != 0)
		return;
	if ((o = opt(&q, len, O_TYPE, &ol)) == NULL || ol != 1 ||
	    (*o != DISCOVER && *o != REQUEST))
		return;
	type = *o;
	if (user_class(&q, len, "iPXE"))
		who = "iPXE";
	else if (user_class(&q, len, "NextBSD"))
		who = "NextBSD";
	else if ((o = opt(&q, len, O_VENDOR, &ol)) != NULL && ol >= 9 &&
	    memcmp(o, "PXEClient", 9) == 0)
		who = "firmware";
	else
		return;
	if ((o = opt(&q, len, O_ARCH, &ol)) != NULL && ol >= 2)
		code = (uint16_t)(o[0] << 8 | o[1]);
	switch (code) {
	case 0:		a = &archs[0]; break;
	case 7: case 9:	a = &archs[1]; break;
	case 11:	a = &archs[2]; break;
	default:	return;
	}
	/* A request on the DHCP port is for the server it names. */
	if (!own_address(ifname, &me, &mask, &bcast))
		return;
	if (type == REQUEST && !pxeport && ((o = opt(&q, len, O_SERVER, &ol)) ==
	    NULL || ol != 4 || memcmp(o, &me, 4) != 0))
		return;
	if (stat(a->iso, &st) == -1 || stat(a->loader, &st) == -1)
		return;
	if (strcmp(who, "NextBSD") == 0) {
		/* Its own address, which must be one of this network's. */
		if ((o = opt(&q, len, O_REQIP, &ol)) == NULL || ol != 4)
			return;
		memcpy(&want, o, 4);
		if ((want.s_addr & mask.s_addr) != (me.s_addr & mask.s_addr) ||
		    want.s_addr == me.s_addr || want.s_addr == bcast.s_addr)
			return;
	}

	memset(&r, 0, sizeof(r));
	r.op = 2;
	r.htype = q.htype;
	r.hlen = q.hlen;
	r.xid = q.xid;
	r.flags = q.flags;
	r.giaddr = q.giaddr;
	r.siaddr = me;
	r.yiaddr = want;
	memcpy(r.chaddr, q.chaddr, sizeof(r.chaddr));
	memcpy(r.magic, magic, 4);
	{
		uint8_t t = type == DISCOVER ? OFFER : ACK;

		add(&r, &n, O_TYPE, &t, 1);
	}
	add(&r, &n, O_SERVER, &me, 4);
	if (want.s_addr != 0) {
		uint32_t lease = htonl(3600);

		add(&r, &n, O_LEASE, &lease, 4);
		add(&r, &n, O_MASK, &mask, 4);
	} else {
		add(&r, &n, O_VENDOR, "PXEClient", 9);
		if ((o = opt(&q, len, O_UUID, &ol)) != NULL && ol == 17)
			add(&r, &n, O_UUID, o, 17);
	}
	if (strcmp(who, "firmware") == 0) {
		/* PXE_DISCOVERY_CONTROL 8: no menu, just load the file. */
		static const uint8_t pxe[] = { 6, 1, 8, 255 };

		add(&r, &n, O_PXE, pxe, sizeof(pxe));
		snprintf(r.file, sizeof(r.file), "%s", a->loader);
	} else if (want.s_addr != 0) {
		snprintf(url, sizeof(url), "http://%s:%d/%s", inet_ntoa(me),
		    HTTP_PORT, a->iso);
		add(&r, &n, O_ROOT, url, strlen(url));
	} else
		snprintf(r.file, sizeof(r.file), "http://%s:%d/%s",
		    inet_ntoa(me), HTTP_PORT, a->script);
	r.opts[n++] = O_END;
	len = BOOTP_HDR + n;
	if (len < BOOTP_MIN)
		len = BOOTP_MIN;

	/* Clients that have an address and ask it directly are answered there;
	 * the rest can only hear a broadcast. */
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	if (q.giaddr.s_addr != 0) {
		to.sin_addr = q.giaddr;
		to.sin_port = htons(67);
	} else if (q.ciaddr.s_addr != 0 || (pxeport && from.sin_addr.s_addr != 0)) {
		to.sin_addr = from.sin_addr;
		to.sin_port = from.sin_port;
	} else {
		to.sin_addr = bcast;
		to.sin_port = htons(68);
		all = true;
	}
	if (udp_send(s, &r, len, &to, all, ifname) == -1)
		logmsg("answer to %s: %s", inet_ntoa(to.sin_addr), strerror(errno));
	else
		logmsg("%02x:%02x:%02x:%02x:%02x:%02x %s (%u) on %s: %s",
		    q.chaddr[0], q.chaddr[1], q.chaddr[2], q.chaddr[3],
		    q.chaddr[4], q.chaddr[5], who, code, ifname,
		    want.s_addr != 0 ? url : r.file);
}

/* ---- TFTP: reading iPXE, nothing else --------------------------------- */

static void
tftp_error(int s, const struct sockaddr_in *to, int code, const char *msg)
{
	char b[128];
	int n;

	b[0] = 0; b[1] = 5; b[2] = 0; b[3] = (char)code;
	n = snprintf(b + 4, sizeof(b) - 4, "%s", msg) + 5;
	(void)sendto(s, b, (size_t)n, 0, (const struct sockaddr *)to,
	    sizeof(*to));
}

/* Send pkt and wait for the acknowledgement of block; false if it never
 * comes. */
static bool
tftp_send(int s, const void *pkt, size_t len, uint16_t block)
{
	uint8_t a[516];
	struct pollfd p = { s, POLLIN, 0 };
	struct timespec t0, t;
	ssize_t n;
	int left;

	for (int try = 0; try < 6; try++) {
		if (send(s, pkt, len, 0) == -1)
			return (false);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (;;) {
			clock_gettime(CLOCK_MONOTONIC, &t);
			left = 1000 - (int)((t.tv_sec - t0.tv_sec) * 1000 +
			    (t.tv_nsec - t0.tv_nsec) / 1000000);
			if (left <= 0 || poll(&p, 1, left) <= 0)
				break;
			if ((n = recv(s, a, sizeof(a), 0)) < 4)
				continue;
			if (a[1] == 5)
				return (false);
			if (a[1] == 4 && (a[2] << 8 | a[3]) == block)
				return (true);
		}
	}
	return (false);
}

static void
tftp(int s)
{
	char q[1024], ifname[IF_NAMESIZE], *p, *end, *name;
	uint8_t pkt[4 + 1468];
	struct sockaddr_in from;
	struct stat st;
	size_t blk = 512, n = 0;
	ssize_t r;
	bool known = false, oack = false;
	uint16_t block = 0;
	int c, fd;

	if ((r = udp_recv(s, q, sizeof(q) - 1, &from, ifname)) < 4)
		return;
	q[r] = '\0';
	end = q + r;
	if (q[0] != 0 || (q[1] != 1 && q[1] != 2))
		return;
	if (q[1] == 2) {
		tftp_error(s, &from, 2, "read only");
		return;
	}
	name = q + 2;
	while (*name == '/')
		name++;
	for (size_t i = 0; i < sizeof(archs) / sizeof(archs[0]); i++)
		if (strcmp(name, archs[i].loader) == 0)
			known = true;
	if (!known || (fd = open(name, O_RDONLY)) == -1 || fstat(fd, &st) == -1) {
		tftp_error(s, &from, 1, "not found");
		return;
	}
	if (spawn_child() != 0) {
		close(fd);
		return;
	}
	if ((c = socket(AF_INET, SOCK_DGRAM, 0)) == -1 ||
	    connect(c, (struct sockaddr *)&from, sizeof(from)) == -1)
		_exit(1);
	/* mode, then option/value pairs */
	pkt[0] = 0;
	pkt[1] = 6;
	n = 2;
	p = name + strlen(name) + 1;
	if (p < end)
		p += strlen(p) + 1;
	while (p < end) {
		char *k = p, *v = k + strlen(k) + 1;

		if (v >= end)
			break;
		p = v + strlen(v) + 1;
		if (strcasecmp(k, "blksize") == 0 && atoi(v) >= 8) {
			blk = (size_t)atoi(v);
			if (blk > sizeof(pkt) - 4)
				blk = sizeof(pkt) - 4;
			n += (size_t)snprintf((char *)pkt + n, 64, "blksize%c%zu",
			    0, blk) + 1;
			oack = true;
		} else if (strcasecmp(k, "tsize") == 0) {
			n += (size_t)snprintf((char *)pkt + n, 64, "tsize%c%jd",
			    0, (intmax_t)st.st_size) + 1;
			oack = true;
		}
		if (n > 256)
			break;
	}
	/* Firmware asks for the size first and hangs up with an error. */
	if (oack && !tftp_send(c, pkt, n, 0))
		_exit(0);
	do {
		if ((r = read(fd, pkt + 4, blk)) == -1)
			_exit(1);
		block++;
		pkt[0] = 0;
		pkt[1] = 3;
		pkt[2] = (uint8_t)(block >> 8);
		pkt[3] = (uint8_t)block;
		if (!tftp_send(c, pkt, 4 + (size_t)r, block))
			_exit(1);
	} while ((size_t)r == blk);
	logmsg("%s got %s", inet_ntoa(from.sin_addr), name);
	_exit(0);
}

/* ---- HTTP: the ISOs, whole or in ranges -------------------------------- */

static bool
write_all(int s, const char *b, size_t n)
{
	while (n > 0) {
		ssize_t w = write(s, b, n);

		if (w == -1 && errno == EINTR)
			continue;
		if (w <= 0)
			return (false);
		b += w;
		n -= (size_t)w;
	}
	return (true);
}

/* One request from h; false to hang up. */
static bool
http_request(int s, char *h, const char *peer)
{
	static char buf[128 * 1024];
	char method[8], path[256], ver[16], *l, *r = NULL;
	bool head, keep, range = false;
	long long a = 0, z, size;
	struct stat st;
	int fd = -1, n;

	if (sscanf(h, "%7s %255s %15s", method, path, ver) != 3)
		return (false);
	head = strcmp(method, "HEAD") == 0;
	keep = strcmp(ver, "HTTP/1.1") == 0;
	for (l = strstr(h, "\r\n"); l != NULL && l[2] != '\0'; l = strstr(l, "\r\n")) {
		l += 2;
		if (strncasecmp(l, "Range:", 6) == 0)
			r = l + 6;
		else if (strncasecmp(l, "Connection:", 11) == 0)
			keep = strncasecmp(l + 11 + strspn(l + 11, " "), "close",
			    5) != 0;
	}
	for (size_t i = 0; i < sizeof(archs) / sizeof(archs[0]); i++)
		if (path[0] == '/' && strcmp(path + 1, archs[i].script) == 0 &&
		    (head || strcmp(method, "GET") == 0)) {
			/* The ISO's name is relative to the script's URL. */
			char t[64];

			n = snprintf(t, sizeof(t), "#!ipxe\nsanboot %s\n",
			    archs[i].iso);
			n = snprintf(buf, sizeof(buf), "HTTP/1.1 200 OK\r\n"
			    "Content-Type: text/plain\r\nContent-Length: %d\r\n"
			    "%s\r\n%s", n, keep ? "" : "Connection: close\r\n",
			    head ? "" : t);
			return (write_all(s, buf, (size_t)n) && keep);
		}
	for (size_t i = 0; i < sizeof(archs) / sizeof(archs[0]) && fd == -1; i++)
		if (path[0] == '/' && strcmp(path + 1, archs[i].iso) == 0)
			fd = open(archs[i].iso, O_RDONLY);
	if ((!head && strcmp(method, "GET") != 0) || fd == -1 ||
	    fstat(fd, &st) == -1) {
		n = snprintf(buf, sizeof(buf), "HTTP/1.1 %s\r\nContent-Length: 0\r\n"
		    "Connection: close\r\n\r\n", fd == -1 ? "404 Not Found" :
		    "405 Method Not Allowed");
		(void)write_all(s, buf, (size_t)n);
		return (false);
	}
	size = (long long)st.st_size;
	z = size - 1;
	if (r != NULL) {
		long long x = -1, y = -1;

		r += strspn(r, " ");
		if (sscanf(r, "bytes=-%lld", &y) == 1 && y > 0) {
			a = y < size ? size - y : 0;
			range = true;
		} else if ((n = sscanf(r, "bytes=%lld-%lld", &x, &y)) >= 1 &&
		    x >= 0) {
			a = x;
			if (n == 2 && y < z)
				z = y;
			range = true;
		}
		if (range && (a >= size || z < a)) {
			n = snprintf(buf, sizeof(buf), "HTTP/1.1 416 Range Not "
			    "Satisfiable\r\nContent-Range: bytes */%lld\r\n"
			    "Content-Length: 0\r\n\r\n", size);
			close(fd);
			return (write_all(s, buf, (size_t)n) && keep);
		}
	}
	n = snprintf(buf, sizeof(buf), "HTTP/1.1 %s\r\nAccept-Ranges: bytes\r\n"
	    "Content-Type: application/octet-stream\r\nContent-Length: %lld\r\n",
	    range ? "206 Partial Content" : "200 OK", z - a + 1);
	if (range)
		n += snprintf(buf + n, sizeof(buf) - (size_t)n,
		    "Content-Range: bytes %lld-%lld/%lld\r\n", a, z, size);
	n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%s\r\n",
	    keep ? "" : "Connection: close\r\n");
	if (!write_all(s, buf, (size_t)n))
		return (false);
	if (!range && !head)
		logmsg("%s downloads %s", peer, path + 1);
	while (!head && a <= z) {
		size_t want = z - a + 1 > (long long)sizeof(buf) ? sizeof(buf) :
		    (size_t)(z - a + 1);
		ssize_t g = pread(fd, buf, want, (off_t)a);

		if (g <= 0 || !write_all(s, buf, (size_t)g))
			return (false);
		a += g;
	}
	close(fd);
	return (keep);
}

static void
http(int ls)
{
	char h[8192], peer[INET_ADDRSTRLEN], *e;
	struct sockaddr_in from;
	socklen_t fl = sizeof(from);
	struct timeval tv = { 60, 0 };
	size_t n = 0;
	ssize_t r;
	int on = 1, s = accept(ls, (struct sockaddr *)&from, &fl);

	if (s == -1)
		return;
	if (spawn_child() != 0) {
		close(s);
		return;
	}
	(void)inet_ntop(AF_INET, &from.sin_addr, peer, sizeof(peer));
	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	(void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	for (;;) {
		h[n] = '\0';
		if ((e = strstr(h, "\r\n\r\n")) == NULL) {
			if (n >= sizeof(h) - 1 ||
			    (r = read(s, h + n, sizeof(h) - 1 - n)) <= 0)
				_exit(0);
			n += (size_t)r;
			continue;
		}
		e[2] = '\0';
		if (!http_request(s, h, peer))
			_exit(0);
		e += 4;
		n -= (size_t)(e - h);
		memmove(h, e, n);
	}
}

/* ----------------------------------------------------------------------- */

int
main(int argc, char **argv)
{
	struct pollfd p[4];
	struct sockaddr_in sin;
	struct passwd *pw;
	const char *dir = NULL;
	int c, on = 1;

	while ((c = getopt(argc, argv, "d:")) != -1)
		if (c == 'd')
			dir = optarg;
		else
			dir = NULL, optind = argc + 1;
	if (dir == NULL || optind != argc) {
		fprintf(stderr, "usage: netbootd -d folder\n");
		return (2);
	}
	signal(SIGPIPE, SIG_IGN);
	tzset();
	p[0].fd = udp_socket(67, true);
	p[1].fd = udp_socket(4011, true);
	p[2].fd = udp_socket(69, false);
	if ((p[3].fd = socket(AF_INET, SOCK_STREAM, 0)) == -1)
		err(1, "socket");
	(void)setsockopt(p[3].fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(HTTP_PORT);
	if (bind(p[3].fd, (struct sockaddr *)&sin, sizeof(sin)) == -1 ||
	    listen(p[3].fd, 64) == -1)
		err(1, "TCP port %d", HTTP_PORT);

	if ((pw = getpwnam("nobody")) == NULL)
		errx(1, "no user nobody");
	if (chdir(dir) == -1 || chroot(".") == -1)
		err(1, "%s", dir);
	if (setgroups(1, &pw->pw_gid) == -1 || setgid(pw->pw_gid) == -1 ||
	    setuid(pw->pw_uid) == -1)
		err(1, "can't become nobody");
	logmsg("ready");
	for (int i = 0; i < 4; i++)
		p[i].events = POLLIN;
	for (;;) {
		if (poll(p, 4, -1) == -1) {
			if (errno == EINTR)
				continue;
			err(1, "poll");
		}
		if (p[0].revents)
			dhcp(p[0].fd, false);
		if (p[1].revents)
			dhcp(p[1].fd, true);
		if (p[2].revents)
			tftp(p[2].fd);
		if (p[3].revents)
			http(p[3].fd);
	}
}
