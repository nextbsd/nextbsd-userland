/*
 * btuart — HCI over a UART (H4) for bluetoothd: Broadcom bring-up, then a
 * relay between the tty and ng_hci.
 *
 * FreeBSD has had no UART Bluetooth transport since ng_h4 and hcseriald were
 * removed (2021). On the Raspberry Pi 5 family the onboard controller (the
 * Bluetooth core of the CYW43455) hangs off a SoC UART, and the kernel's
 * uart driver for it (bcm2712_uart.c, nextbsd-kernel#445) publishes what the
 * device tree says about the chip under dev.uart.N.bluetooth: compat,
 * max_speed, bdaddr, and power (BT_ON).
 *
 * This helper owns that UART for as long as the controller is in use:
 *
 *   1. power-cycle the core (dev.uart.N.bluetooth.power 0, 1), so it starts
 *      from its ROM whatever a previous run left it in;
 *   2. open /dev/cuauN at 115200 8N1 with RTS/CTS, HCI_Reset, and read the
 *      local version: the LMP subversion names the chip (BCM4345C0, ...);
 *   3. switch to the fast speed (vendor 0xfc18) and upload the patch RAM
 *      file (vendor 0xfc2e "download minidriver", then the .hcd's records,
 *      which are HCI commands, the last one launching the RAM);
 *   4. the patched firmware restarts at 115200: HCI_Reset there, read the
 *      version again (the build number is no longer 0), write the board's
 *      address (vendor 0xfc01) and switch to the fast speed for good;
 *   5. create a netgraph socket node named btuart<N>. bluetoothd builds the
 *      usual graph on it (ngstack.c: mkpeer hci from our hook "hook" to the
 *      HCI node's "drv"), and from then on H4 packets go between the tty and
 *      that hook unchanged: ng_hci's drv hook carries the H4 packet-type
 *      byte first, as ng_ubt sends it.
 *
 * bluetoothd starts this as a child (uart.c) and passes the write end of a
 * pipe as descriptor 3: "ready btuart<N>\n" goes there once the node exists,
 * and a hangup on it (bluetoothd gone) ends the relay. Without descriptor 3
 * it runs standalone, for bring-up by hand.
 *
 * Plain C, libc and libnetgraph only. Nothing here is taken from Linux's
 * btbcm/hci_bcm or from brcm_patchram_plus; the vendor commands are the
 * documented Broadcom ones.
 */
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sysctl.h>

#include <netgraph.h>
#include <netgraph/ng_message.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define	H4_CMD		0x01
#define	H4_ACL		0x02
#define	H4_SCO		0x03
#define	H4_EVT		0x04

#define	EVT_CMD_COMPLETE	0x0e
#define	EVT_CMD_STATUS		0x0f

#define	OP_RESET		0x0c03
#define	OP_READ_LOCAL_VERSION	0x1001
#define	OP_BCM_WRITE_BDADDR	0xfc01
#define	OP_BCM_UPDATE_BAUD	0xfc18
#define	OP_BCM_DOWNLOAD_MINI	0xfc2e
#define	OP_BCM_LAUNCH_RAM	0xfc4e

#define	INIT_SPEED	115200
#define	MAX_PKT		(4 + 65535)
#define	READY_FD	3
#define	NG_HOOK		"hook"

/* Where the patch RAM file is looked for, first match wins (nextbsd#764).
 * BroadcomFMAC.kext (the Pi's Wi-Fi driver) ships the BCM4345C0.hcd that
 * goes with its radio; the other two are for local overrides and USB
 * adapters' firmware. */
static const char *const fw_dirs[] = {
	"/usr/share/firmware/bluetooth/brcm",
	"/System/Library/Extensions/BroadcomFMAC.kext/Contents/Resources/firmware/brcm",
	"/System/Library/Extensions/NgUbt.kext/Contents/Resources/firmware/brcm",
	NULL
};

/* LMP subversion -> chip name, for the UART parts (the .hcd file name). */
static const struct {
	uint16_t	subver;
	const char	*name;
} chips[] = {
	{ 0x2122, "BCM4343A0" },
	{ 0x2209, "BCM43430A1" },
	{ 0x2310, "BCM4343A2" },
	{ 0x410c, "BCM43430B0" },
	{ 0x6119, "BCM4345C0" },	/* Pi 3B+, 4, 5, 500 (CYW43455) */
	{ 0x6606, "BCM4345C5" },
	{ 0x4106, "BCM4335A0" },
	{ 0x6109, "BCM4335C0" },
	{ 0, NULL }
};

static bool	g_debug;
static int	g_unit = -1;
static int	g_fd = -1;		/* the tty */
static volatile sig_atomic_t g_term;

static void
xlog(const char *fmt, ...)
{
	va_list ap;

	(void)fprintf(stderr, "btuart[%d] ", g_unit);
	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
	(void)fflush(stderr);
}

static void
dlog(const char *fmt, ...)
{
	va_list ap;

	if (!g_debug)
		return;
	(void)fprintf(stderr, "btuart[%d] ", g_unit);
	va_start(ap, fmt);
	(void)vfprintf(stderr, fmt, ap);
	va_end(ap);
	(void)fputc('\n', stderr);
	(void)fflush(stderr);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	(void)clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
}

static void
sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 };

	while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
		;
}

static void
on_signal(int sig)
{
	g_term = sig;
}

/* ---- dev.uart.N.bluetooth -------------------------------------------- */

static int
uart_sysctl_str(const char *leaf, char *buf, size_t len)
{
	char name[64];
	size_t n = len - 1;

	(void)snprintf(name, sizeof(name), "dev.uart.%d.bluetooth.%s",
	    g_unit, leaf);
	if (sysctlbyname(name, buf, &n, NULL, 0) < 0)
		return (-1);
	buf[n < len ? n : len - 1] = '\0';
	return (0);
}

static int
uart_sysctl_int(const char *leaf, int *val, const int *newval)
{
	char name[64];
	size_t n = sizeof(*val);

	(void)snprintf(name, sizeof(name), "dev.uart.%d.bluetooth.%s",
	    g_unit, leaf);
	return (sysctlbyname(name, val, &n, newval,
	    newval != NULL ? sizeof(*newval) : 0));
}

static int
power_cycle(void)
{
	int off = 0, on = 1, cur;

	if (uart_sysctl_int("power", &cur, &off) < 0)
		return (-1);
	sleep_ms(50);
	if (uart_sysctl_int("power", &cur, &on) < 0)
		return (-1);
	/* The kernel waits for the ROM after BT_ON; a little more here. */
	sleep_ms(100);
	return (0);
}

/* ---- the tty -------------------------------------------------------- */

static int
tty_speed(int speed)
{
	struct termios t;

	if (tcgetattr(g_fd, &t) < 0)
		return (-1);
	cfmakeraw(&t);
	t.c_cflag &= ~(CSIZE | PARENB | CSTOPB);
	t.c_cflag |= CS8 | CREAD | CLOCAL | CRTSCTS;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	if (cfsetspeed(&t, (speed_t)speed) < 0)
		return (-1);
	if (tcsetattr(g_fd, TCSADRAIN, &t) < 0)
		return (-1);
	(void)tcflush(g_fd, TCIOFLUSH);
	return (0);
}

static int
write_all(const uint8_t *p, size_t len)
{
	ssize_t n;

	while (len > 0) {
		n = write(g_fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd pfd = { g_fd, POLLOUT, 0 };

				(void)poll(&pfd, 1, 1000);
				continue;
			}
			return (-1);
		}
		p += n;
		len -= (size_t)n;
	}
	return (0);
}

/*
 * The H4 receive side: bytes in, whole packets out. Resynchronises on an
 * unknown packet type by dropping bytes until a known one.
 */
struct h4rx {
	uint8_t		buf[MAX_PKT + 1];
	size_t		have;
};

/* Length of the packet at the head of `rx`, or 0 if not complete yet. */
static size_t
h4_complete(struct h4rx *rx)
{
	size_t hdr, len;

	for (;;) {
		if (rx->have == 0)
			return (0);
		switch (rx->buf[0]) {
		case H4_EVT:
			hdr = 1 + 2;
			if (rx->have < hdr)
				return (0);
			len = rx->buf[2];
			break;
		case H4_ACL:
			hdr = 1 + 4;
			if (rx->have < hdr)
				return (0);
			len = rx->buf[3] | ((size_t)rx->buf[4] << 8);
			break;
		case H4_SCO:
			hdr = 1 + 3;
			if (rx->have < hdr)
				return (0);
			len = rx->buf[3];
			break;
		default:
			dlog("dropping stray byte 0x%02x", rx->buf[0]);
			(void)memmove(rx->buf, rx->buf + 1, --rx->have);
			continue;
		}
		if (hdr + len > sizeof(rx->buf)) {
			xlog("oversized packet (type %u, %zu bytes); "
			    "resynchronising", rx->buf[0], len);
			(void)memmove(rx->buf, rx->buf + 1, --rx->have);
			continue;
		}
		return (rx->have >= hdr + len ? hdr + len : 0);
	}
}

static void
h4_consume(struct h4rx *rx, size_t n)
{
	rx->have -= n;
	if (rx->have > 0)
		(void)memmove(rx->buf, rx->buf + n, rx->have);
}

/* Read what the tty has into `rx`, waiting at most `ms`. -1 on error. */
static int
h4_fill(struct h4rx *rx, int ms)
{
	struct pollfd pfd = { g_fd, POLLIN, 0 };
	ssize_t n;

	if (poll(&pfd, 1, ms) <= 0)
		return (0);
	n = read(g_fd, rx->buf + rx->have, sizeof(rx->buf) - rx->have);
	if (n < 0)
		return (errno == EINTR || errno == EAGAIN ? 0 : -1);
	rx->have += (size_t)n;
	return ((int)n);
}

/* ---- HCI commands during bring-up ----------------------------------- */

static struct h4rx g_rx;

/*
 * Send one command and wait for its Command Complete (or a failing Command
 * Status). Copies the return parameters after the status byte into `rp`.
 * Returns the HCI status (0 = success), or -1 on timeout or I/O error.
 */
static int
hci_cmd(uint16_t op, const void *param, uint8_t plen, void *rp,
    size_t *rplen, int timeout_ms)
{
	uint8_t pkt[4 + 255];
	uint64_t deadline;
	size_t n;

	pkt[0] = H4_CMD;
	pkt[1] = op & 0xff;
	pkt[2] = op >> 8;
	pkt[3] = plen;
	if (plen > 0)
		(void)memcpy(pkt + 4, param, plen);
	if (write_all(pkt, 4 + (size_t)plen) < 0)
		return (-1);

	deadline = now_ms() + (uint64_t)timeout_ms;
	for (;;) {
		while ((n = h4_complete(&g_rx)) > 0) {
			const uint8_t *e = g_rx.buf;
			uint16_t eop;
			int st = -2;

			if (e[0] == H4_EVT && e[1] == EVT_CMD_COMPLETE &&
			    n >= 7) {
				eop = e[4] | (e[5] << 8);
				if (eop == op) {
					st = e[6];
					if (rp != NULL && rplen != NULL) {
						size_t m = n - 7;

						if (m > *rplen)
							m = *rplen;
						(void)memcpy(rp, e + 7, m);
						*rplen = m;
					}
				}
			} else if (e[0] == H4_EVT && e[1] == EVT_CMD_STATUS &&
			    n >= 7) {
				eop = e[5] | (e[6] << 8);
				if (eop == op && e[3] != 0)
					st = e[3];
			} else
				dlog("bring-up: ignoring event 0x%02x",
				    e[0] == H4_EVT ? e[1] : 0);
			h4_consume(&g_rx, n);
			if (st != -2)
				return (st);
		}
		if (now_ms() >= deadline)
			return (-1);
		if (h4_fill(&g_rx, (int)(deadline - now_ms())) < 0)
			return (-1);
	}
}

struct local_version {
	uint8_t		hci_ver;
	uint16_t	hci_rev;
	uint8_t		lmp_ver;
	uint16_t	manufacturer;
	uint16_t	lmp_subver;
};

static int
read_version(struct local_version *v)
{
	uint8_t rp[8];
	size_t n = sizeof(rp);
	int st;

	st = hci_cmd(OP_READ_LOCAL_VERSION, NULL, 0, rp, &n, 1000);
	if (st != 0 || n < 8)
		return (-1);
	v->hci_ver = rp[0];
	v->hci_rev = rp[1] | (rp[2] << 8);
	v->lmp_ver = rp[3];
	v->manufacturer = rp[4] | (rp[5] << 8);
	v->lmp_subver = rp[6] | (rp[7] << 8);
	return (0);
}

static const char *
chip_name(uint16_t subver)
{
	int i;

	for (i = 0; chips[i].name != NULL; i++)
		if (chips[i].subver == subver)
			return (chips[i].name);
	return (NULL);
}

static void
log_version(const char *when, const struct local_version *v)
{
	const char *chip = chip_name(v->lmp_subver);

	/* Broadcom's x.y.z build n, from the subversion and the revision. */
	xlog("%s: %s, HCI %u rev 0x%04x, LMP %u subver 0x%04x, "
	    "manufacturer %u: firmware %u.%u.%u build %04u", when,
	    chip != NULL ? chip : "unknown chip", v->hci_ver, v->hci_rev,
	    v->lmp_ver, v->lmp_subver, v->manufacturer,
	    (v->lmp_subver & 0xe000) >> 13, (v->lmp_subver & 0x1f00) >> 8,
	    v->lmp_subver & 0x00ff, v->hci_rev & 0x0fff);
}

/* Reset at `speed`; true if the controller answered. */
static bool
reset_at(int speed)
{
	int i;

	if (tty_speed(speed) < 0) {
		xlog("cannot set %d bit/s: %s", speed, strerror(errno));
		return (false);
	}
	g_rx.have = 0;
	for (i = 0; i < 3; i++) {
		if (hci_cmd(OP_RESET, NULL, 0, NULL, NULL, 1000) == 0)
			return (true);
		g_rx.have = 0;
	}
	return (false);
}

/* Controller and host to `speed`. */
static int
set_speed(int speed)
{
	uint8_t p[6] = { 0, 0, speed & 0xff, (speed >> 8) & 0xff,
	    (speed >> 16) & 0xff, (speed >> 24) & 0xff };
	int st;

	st = hci_cmd(OP_BCM_UPDATE_BAUD, p, sizeof(p), NULL, NULL, 1000);
	if (st != 0) {
		xlog("update baud rate to %d: %s", speed,
		    st < 0 ? "no reply" : "refused");
		return (-1);
	}
	/* The reply came at the old speed; give the chip a moment. */
	sleep_ms(20);
	if (tty_speed(speed) < 0) {
		xlog("cannot set %d bit/s: %s", speed, strerror(errno));
		return (-1);
	}
	g_rx.have = 0;
	return (0);
}

static int
find_firmware(const char *chip, const char *explicit, char *path, size_t len)
{
	int i;

	if (explicit != NULL) {
		(void)strlcpy(path, explicit, len);
		return (access(path, R_OK) == 0 ? 0 : -1);
	}
	for (i = 0; fw_dirs[i] != NULL; i++) {
		(void)snprintf(path, len, "%s/%s.hcd", fw_dirs[i], chip);
		if (access(path, R_OK) == 0)
			return (0);
	}
	return (-1);
}

/*
 * Upload the .hcd: a sequence of HCI commands (opcode, length, parameters),
 * each acknowledged by a Command Complete. The last one (Launch RAM)
 * restarts the controller into the patched firmware.
 */
static int
upload(const char *path)
{
	uint8_t *fw = NULL, *p;
	size_t size, left;
	int fd, n = 0, st;
	ssize_t r;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		xlog("%s: %s", path, strerror(errno));
		return (-1);
	}
	size = (size_t)lseek(fd, 0, SEEK_END);
	(void)lseek(fd, 0, SEEK_SET);
	if (size == 0 || size > 1024 * 1024 || (fw = malloc(size)) == NULL) {
		xlog("%s: unusable size %zu", path, size);
		(void)close(fd);
		return (-1);
	}
	r = read(fd, fw, size);
	(void)close(fd);
	if (r != (ssize_t)size) {
		xlog("%s: short read", path);
		free(fw);
		return (-1);
	}

	st = hci_cmd(OP_BCM_DOWNLOAD_MINI, NULL, 0, NULL, NULL, 2000);
	if (st != 0) {
		xlog("download minidriver: %s", st < 0 ? "no reply" :
		    "refused");
		free(fw);
		return (-1);
	}
	sleep_ms(50);

	for (p = fw, left = size; left >= 3; ) {
		uint16_t op = p[0] | (p[1] << 8);
		uint8_t plen = p[2];
		bool launch;

		if (left < 3 + (size_t)plen) {
			xlog("%s: truncated record at offset %td", path,
			    p - fw);
			free(fw);
			return (-1);
		}
		launch = (op == OP_BCM_LAUNCH_RAM);
		st = hci_cmd(op, p + 3, plen, NULL, NULL, 2000);
		if (st != 0 && !(launch && st < 0)) {
			xlog("record %d (opcode 0x%04x): %s", n, op,
			    st < 0 ? "no reply" : "refused");
			free(fw);
			return (-1);
		}
		p += 3 + plen;
		left -= 3 + (size_t)plen;
		n++;
	}
	free(fw);
	xlog("uploaded %s: %d records, %zu bytes", path, n, size);
	/* The patched firmware boots. */
	sleep_ms(250);
	return (0);
}

static int
write_bdaddr(const char *s)
{
	unsigned int b[6];
	uint8_t p[6];
	int i;

	if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3],
	    &b[4], &b[5]) != 6)
		return (-1);
	for (i = 0; i < 6; i++)
		p[i] = (uint8_t)b[5 - i];		/* little-endian */
	return (hci_cmd(OP_BCM_WRITE_BDADDR, p, sizeof(p), NULL, NULL, 1000));
}

/* ---- the relay ------------------------------------------------------ */

/*
 * Shut down an HCI/L2CAP graph a previous run left on our node name: its
 * drv hook pointed at a socket node that died with that run, and bluetoothd
 * would otherwise adopt it.
 */
static void
clear_stale_graph(int cs, const char *node)
{
	char path[NG_PATHSIZ];

	(void)snprintf(path, sizeof(path), "%shci:", node);
	if (NgSendMsg(cs, path, NGM_GENERIC_COOKIE, NGM_SHUTDOWN, NULL, 0) == 0)
		xlog("removed a stale %shci", node);
	(void)snprintf(path, sizeof(path), "%sl2cap:", node);
	(void)NgSendMsg(cs, path, NGM_GENERIC_COOKIE, NGM_SHUTDOWN, NULL, 0);
}

static int
relay(const char *node, int ready_fd)
{
	static uint8_t buf[MAX_PKT + 1];
	struct pollfd pfd[4];
	char hook[NG_HOOKSIZ];
	int cs, ds, nfd, rc;
	ssize_t r;
	size_t n;
	unsigned long to_hci = 0, to_ctl = 0, dropped = 0;

	if (NgMkSockNode(NULL, &cs, NULL) == 0) {
		clear_stale_graph(cs, node);
		(void)close(cs);
	}
	if (NgMkSockNode(node, &cs, &ds) < 0) {
		xlog("cannot create netgraph node %s: %s", node,
		    strerror(errno));
		return (-1);
	}
	g_rx.have = 0;
	xlog("relaying on netgraph node %s:", node);
	if (ready_fd >= 0) {
		char msg[64];
		int len = snprintf(msg, sizeof(msg), "ready %s\n", node);

		if (write(ready_fd, msg, (size_t)len) != len)
			xlog("cannot report readiness: %s", strerror(errno));
	}

	while (!g_term) {
		pfd[0].fd = g_fd;
		pfd[0].events = POLLIN;
		pfd[1].fd = ds;
		pfd[1].events = POLLIN;
		pfd[2].fd = cs;
		pfd[2].events = POLLIN;
		nfd = 3;
		if (ready_fd >= 0) {
			/* Hung up: bluetoothd went away. */
			pfd[3].fd = ready_fd;
			pfd[3].events = 0;
			nfd = 4;
		}
		rc = poll(pfd, (nfds_t)nfd, -1);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			xlog("poll: %s", strerror(errno));
			break;
		}
		if (nfd > 3 && (pfd[3].revents & (POLLHUP | POLLERR)) != 0) {
			xlog("bluetoothd went away; stopping");
			break;
		}

		/* Controller to host. */
		if (pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (h4_fill(&g_rx, 0) < 0) {
				xlog("tty read: %s", strerror(errno));
				break;
			}
			while ((n = h4_complete(&g_rx)) > 0) {
				if (NgSendData(ds, NG_HOOK, g_rx.buf, n) < 0) {
					/* No graph yet (or any more). */
					if (dropped++ == 0 || g_debug)
						dlog("no hook: dropped a "
						    "type %u packet",
						    g_rx.buf[0]);
				} else
					to_hci++;
				h4_consume(&g_rx, n);
			}
		}

		/* Host to controller. */
		if (pfd[1].revents & POLLIN) {
			r = NgRecvData(ds, buf, sizeof(buf), hook);
			if (r > 0) {
				if (buf[0] == H4_CMD || buf[0] == H4_ACL ||
				    buf[0] == H4_SCO) {
					if (write_all(buf, (size_t)r) < 0) {
						xlog("tty write: %s",
						    strerror(errno));
						break;
					}
					to_ctl++;
				} else
					dlog("dropped a type %u packet from "
					    "%s", buf[0], hook);
			}
		}

		/* Control messages (none expected): drain them. */
		if (pfd[2].revents & POLLIN) {
			struct ng_mesg *m = NULL;
			char path[NG_PATHSIZ];

			if (NgAllocRecvMsg(cs, &m, path) >= 0)
				dlog("control message cmd %u from %s",
				    m->header.cmd, path);
			free(m);
		}
	}

	xlog("relay stopped: %lu packets to ng_hci, %lu to the controller, "
	    "%lu dropped", to_hci, to_ctl, dropped);
	(void)close(ds);
	(void)close(cs);
	return (0);
}

/* ---- main ----------------------------------------------------------- */

static void
usage(void)
{
	(void)fprintf(stderr, "usage: btuart [-dn] [-f firmware.hcd] "
	    "[-s speed] -u unit\n");
	exit(EX_USAGE);
}

int
main(int argc, char **argv)
{
	struct local_version v;
	struct sigaction sa;
	char compat[64] = "", bdaddr[32] = "", path[1024], dev[32];
	char node[NG_NODESIZ];
	const char *fwfile = NULL, *chip;
	int ch, speed = 0, max_speed = 0, ready_fd = -1;
	bool norelay = false, patched = false;

	while ((ch = getopt(argc, argv, "df:ns:u:")) != -1) {
		switch (ch) {
		case 'd':
			g_debug = true;
			break;
		case 'f':
			fwfile = optarg;
			break;
		case 'n':
			norelay = true;	/* bring up, report, exit */
			break;
		case 's':
			speed = atoi(optarg);
			break;
		case 'u':
			g_unit = atoi(optarg);
			break;
		default:
			usage();
		}
	}
	if (g_unit < 0)
		usage();

	(void)memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);
	(void)signal(SIGPIPE, SIG_IGN);

	/* bluetoothd's readiness pipe, if it gave us one. */
	if (fcntl(READY_FD, F_GETFD) >= 0)
		ready_fd = READY_FD;

	if (uart_sysctl_str("compat", compat, sizeof(compat)) < 0) {
		xlog("dev.uart.%d has no Bluetooth controller", g_unit);
		return (EX_UNAVAILABLE);
	}
	(void)uart_sysctl_str("bdaddr", bdaddr, sizeof(bdaddr));
	{
		char name[64];
		size_t n = sizeof(max_speed);

		(void)snprintf(name, sizeof(name),
		    "dev.uart.%d.bluetooth.max_speed", g_unit);
		(void)sysctlbyname(name, &max_speed, &n, NULL, 0);
	}
	if (speed == 0)
		speed = max_speed > 0 ? max_speed : INIT_SPEED;
	if (speed > 3000000)
		speed = 3000000;	/* above needs the 48 MHz UART clock */
	xlog("%s on uart%d (max %d bit/s, address %s)", compat, g_unit,
	    max_speed, bdaddr[0] != '\0' ? bdaddr : "from the chip");

	if (power_cycle() < 0)
		xlog("no power control (%s); using the core as it is",
		    strerror(errno));

	(void)snprintf(dev, sizeof(dev), "/dev/cuau%d", g_unit);
	g_fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (g_fd < 0) {
		xlog("%s: %s", dev, strerror(errno));
		return (EX_OSERR);
	}

	if (!reset_at(INIT_SPEED)) {
		xlog("no answer to HCI_Reset at %d bit/s", INIT_SPEED);
		return (EX_UNAVAILABLE);
	}
	if (read_version(&v) < 0) {
		xlog("no answer to Read Local Version");
		return (EX_UNAVAILABLE);
	}
	log_version("ROM", &v);

	chip = chip_name(v.lmp_subver);
	if (chip == NULL && fwfile == NULL) {
		xlog("unknown chip; running its ROM firmware");
	} else if (find_firmware(chip, fwfile, path, sizeof(path)) < 0) {
		xlog("no patch RAM file for %s (looked for %s.hcd in %s and "
		    "%s); running its ROM firmware", chip != NULL ? chip :
		    "?", chip != NULL ? chip : "?", fw_dirs[0], fw_dirs[1]);
	} else {
		/* Upload fast, then find the patched firmware's speed. */
		uint64_t t0 = now_ms();

		if (speed != INIT_SPEED && set_speed(speed) < 0)
			(void)reset_at(INIT_SPEED);
		if (upload(path) < 0)
			return (EX_SOFTWARE);
		if (reset_at(INIT_SPEED) || reset_at(speed))
			patched = true;
		else {
			xlog("no answer after the patch RAM launched");
			return (EX_UNAVAILABLE);
		}
		xlog("patch RAM loaded in %llu ms",
		    (unsigned long long)(now_ms() - t0));
		if (read_version(&v) == 0)
			log_version("patched", &v);
	}

	if (bdaddr[0] != '\0') {
		if (write_bdaddr(bdaddr) == 0)
			xlog("address %s", bdaddr);
		else
			xlog("cannot set address %s", bdaddr);
	}

	if (speed != INIT_SPEED) {
		struct termios t;

		if (tcgetattr(g_fd, &t) == 0 && (int)cfgetospeed(&t) != speed &&
		    set_speed(speed) < 0)
			return (EX_UNAVAILABLE);
		/* Prove the link at the new speed. */
		if (read_version(&v) < 0) {
			xlog("no answer at %d bit/s", speed);
			return (EX_UNAVAILABLE);
		}
	}
	xlog("controller up at %d bit/s with RTS/CTS%s", speed,
	    patched ? ", patched" : "");

	if (norelay)
		return (0);
	(void)snprintf(node, sizeof(node), "btuart%d", g_unit);
	if (relay(node, ready_fd) < 0)
		return (EX_OSERR);
	return (0);
}
