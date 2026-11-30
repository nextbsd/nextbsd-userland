/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * camera.c - the cameras: finding them in libusb once IOKit has seen them,
 * their modes, and running them with libuvc while somebody watches.
 *
 * libusb events and the alternate setting. libuvc runs with our libusb
 * context, and our own thread handles libusb's events, rather than the
 * thread libuvc starts for a context of its own. FreeBSD's libusb isn't safe
 * to change an interface's alternate setting (which starting and stopping a
 * UVC stream does) while another thread handles events on that device:
 * libusb_set_interface_alt_setting() closes the device's transfers and
 * re-initialises its transfer table, and an event thread polling the device
 * meanwhile gets an error from it and marks the device gone (every later
 * transfer then fails with LIBUSB_ERROR_NO_DEVICE). libusb_lock_events()
 * doesn't help: in FreeBSD's libusb it only records which thread handles
 * events. So the event thread takes g_usb_lock around each pass, a short
 * one (100 ms), and usb_quiesce() holds it off while camerad opens, starts,
 * closes or releases a camera. Stopping a stream (uvc_stream_stop) waits
 * for its cancelled transfers to come back, which needs the event thread,
 * so that part runs without the lock.
 */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libusb.h>
#include <libuvc/libuvc.h>

#include "camerad.h"
#include "CameraClient.h"

struct camera_list g_cameras = TAILQ_HEAD_INITIALIZER(g_cameras);

static libusb_context	*g_usb;
static uvc_context_t	*g_uvc;
static pthread_t	g_usb_thread;
static pthread_mutex_t	g_usb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t	g_usb_cv = PTHREAD_COND_INITIALIZER;
static atomic_int	g_usb_pause;
static atomic_bool	g_usb_run;
static uint32_t		g_next_camera_id = 1;

/* How often, and how long, to look for a device libusb hasn't listed yet. */
#define	FIND_RETRY_MS	250
#define	FIND_TRIES	20
/* Frames on their way to the main queue, per camera: more are dropped. */
#define	MAX_INFLIGHT	2

/* A finished frame, copied off libuvc's thread for the main queue. */
struct camera_frame_box {
	uint32_t	camera_id;
	uint32_t	run;		/* camera_run_gen when it was taken */
	uint32_t	size;
	uint32_t	width, height;
	uint64_t	timestamp_ns;
	uint8_t		data[];
};

/* Per running camera, shared with libuvc's frame thread. */
struct camera_run {
	uint32_t	camera_id;
	uint32_t	gen;
	atomic_int	inflight;
	atomic_uint	dropped;
};

static atomic_uint	g_run_gen;

/* ---- libusb's event thread ---- */

static void *
usb_thread_main(void *arg)
{
	struct timeval tv;

	(void)arg;
	while (atomic_load(&g_usb_run)) {
		pthread_mutex_lock(&g_usb_lock);
		while (atomic_load(&g_usb_pause) > 0)
			pthread_cond_wait(&g_usb_cv, &g_usb_lock);
		tv.tv_sec = 0;
		tv.tv_usec = 100000;
		(void)libusb_handle_events_timeout_completed(g_usb, &tv, NULL);
		pthread_mutex_unlock(&g_usb_lock);
	}
	return (NULL);
}

static void
usb_quiesce(void)
{
	atomic_fetch_add(&g_usb_pause, 1);
	pthread_mutex_lock(&g_usb_lock);
}

static void
usb_resume(void)
{
	atomic_fetch_sub(&g_usb_pause, 1);
	pthread_cond_broadcast(&g_usb_cv);
	pthread_mutex_unlock(&g_usb_lock);
}

int
cameras_init(void)
{
	int r;

	r = libusb_init(&g_usb);
	if (r != 0) {
		cam_log("libusb_init: %s", libusb_error_name(r));
		return (-1);
	}
	r = uvc_init(&g_uvc, g_usb);
	if (r != UVC_SUCCESS) {
		cam_log("uvc_init: %s", uvc_strerror(r));
		return (-1);
	}
	atomic_store(&g_usb_run, true);
	if (pthread_create(&g_usb_thread, NULL, usb_thread_main, NULL) != 0) {
		cam_log("can't start the USB event thread");
		return (-1);
	}
	return (0);
}

/* ---- formats ---- */

static const struct {
	enum uvc_frame_format	uvc;
	uint32_t		fourcc;
} g_formats[] = {
	{ UVC_FRAME_FORMAT_YUYV,	CAMERA_FORMAT_YUYV },
	{ UVC_FRAME_FORMAT_MJPEG,	CAMERA_FORMAT_MJPEG },
	{ UVC_FRAME_FORMAT_UYVY,	CAMERA_FORMAT_UYVY },
	{ UVC_FRAME_FORMAT_NV12,	CAMERA_FORMAT_NV12 },
	{ UVC_FRAME_FORMAT_GRAY8,	CAMERA_FORMAT_GREY },
	{ UVC_FRAME_FORMAT_H264,	CAMERA_FORMAT_H264 },
};

static uint32_t
fourcc_for_uvc(enum uvc_frame_format f)
{
	size_t i;

	for (i = 0; i < sizeof(g_formats) / sizeof(g_formats[0]); i++)
		if (g_formats[i].uvc == f)
			return (g_formats[i].fourcc);
	return (0);
}

static enum uvc_frame_format
uvc_for_fourcc(uint32_t fourcc)
{
	size_t i;

	for (i = 0; i < sizeof(g_formats) / sizeof(g_formats[0]); i++)
		if (g_formats[i].fourcc == fourcc)
			return (g_formats[i].uvc);
	return (UVC_FRAME_FORMAT_UNKNOWN);
}

const char *
fourcc_str(uint32_t format, char *buf)
{
	int i;

	for (i = 0; i < 4; i++) {
		char ch = (char)((format >> (8 * i)) & 0xff);

		buf[i] = (ch >= 0x20 && ch < 0x7f) ? ch : '?';
	}
	buf[4] = '\0';
	return (buf);
}

static int
cmp_u32(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return (x < y ? -1 : x > y);
}

/* Read a camera's modes from its descriptors (the device is open). */
static int
read_modes(struct camera *cam, uvc_device_handle_t *devh)
{
	const uvc_format_desc_t *fmt;
	const uvc_frame_desc_t *fr;
	camerad_wire_mode_t *m;
	uint32_t n = 0, fourcc, k;
	const uint32_t *iv;

	cam->modes = calloc(CAMERAD_MAX_MODES, sizeof(*cam->modes));
	if (cam->modes == NULL)
		return (-1);
	for (fmt = uvc_get_format_descs(devh); fmt != NULL; fmt = fmt->next) {
		fourcc = fourcc_for_uvc(uvc_frame_format_for_guid(
		    (uint8_t *)(uintptr_t)fmt->guidFormat));
		if (fourcc == 0) {
			cam_debug("%s: format %u isn't one camerad knows",
			    cam->location, fmt->bFormatIndex);
			continue;
		}
		for (fr = fmt->frame_descs; fr != NULL; fr = fr->next) {
			if (n == CAMERAD_MAX_MODES)
				break;
			m = &cam->modes[n];
			m->format = fourcc;
			m->width = fr->wWidth;
			m->height = fr->wHeight;
			m->max_frame_size = fr->dwMaxVideoFrameBufferSize;
			if (m->max_frame_size == 0 &&
			    fourcc == CAMERA_FORMAT_YUYV)
				m->max_frame_size = m->width * m->height * 2;
			m->default_interval = fr->dwDefaultFrameInterval;
			k = 0;
			if (fr->intervals != NULL) {
				for (iv = fr->intervals; *iv != 0 &&
				    k < CAMERAD_MAX_INTERVALS; iv++)
					m->intervals[k++] = *iv;
			} else if (fr->dwMinFrameInterval != 0) {
				/* continuous: fastest, default, slowest */
				m->intervals[k++] = fr->dwMinFrameInterval;
				if (fr->dwDefaultFrameInterval >
				    fr->dwMinFrameInterval &&
				    fr->dwDefaultFrameInterval <
				    fr->dwMaxFrameInterval)
					m->intervals[k++] =
					    fr->dwDefaultFrameInterval;
				if (fr->dwMaxFrameInterval >
				    fr->dwMinFrameInterval)
					m->intervals[k++] =
					    fr->dwMaxFrameInterval;
			}
			qsort(m->intervals, k, sizeof(uint32_t), cmp_u32);
			m->interval_count = k;
			if (m->default_interval == 0 && k > 0)
				m->default_interval = m->intervals[0];
			n++;
		}
	}
	cam->nmodes = n;
	return (0);
}

/* ---- finding cameras ---- */

struct find_ctx {
	TAILQ_ENTRY(find_ctx) link;
	bool		cancelled;	/* the device went away */
	uint64_t	registry_id;
	char		location[64];
	uint16_t	vid, pid;
	char		product[CAMERAD_MAX_NAME];
	char		vendor[CAMERAD_MAX_NAME];
	char		serial[64];
	int		tries;
};

static struct camera *
camera_by_registry(uint64_t id)
{
	struct camera *cam;

	TAILQ_FOREACH(cam, &g_cameras, link)
		if (cam->registry_id == id)
			return (cam);
	return (NULL);
}

struct camera *
camera_by_id(uint32_t id)
{
	struct camera *cam;

	TAILQ_FOREACH(cam, &g_cameras, link)
		if (cam->id == id && !cam->gone)
			return (cam);
	return (NULL);
}

/* Lookups still retrying, so a departure can call them off. */
static TAILQ_HEAD(, find_ctx) g_finding = TAILQ_HEAD_INITIALIZER(g_finding);

/*
 * Is bus/addr a UVC camera? 1: yes, *devp is a reference; 0: libusb lists
 * it but it isn't one; -1: libusb doesn't list it (yet).
 */
static int
uvc_lookup(int bus, int addr, uvc_device_t **devp)
{
	libusb_device **ulist;
	uvc_device_t **list;
	ssize_t n, i;
	bool seen = false;
	int found = -1;

	*devp = NULL;
	n = libusb_get_device_list(g_usb, &ulist);
	for (i = 0; i < n; i++) {
		if (libusb_get_bus_number(ulist[i]) == bus &&
		    libusb_get_device_address(ulist[i]) == addr)
			seen = true;
	}
	if (n >= 0)
		libusb_free_device_list(ulist, 1);
	if (!seen)
		return (-1);
	if (uvc_get_device_list(g_uvc, &list) != UVC_SUCCESS)
		return (0);
	found = 0;
	for (i = 0; list[i] != NULL; i++) {
		if (uvc_get_bus_number(list[i]) == bus &&
		    uvc_get_device_address(list[i]) == addr) {
			uvc_ref_device(list[i]);
			*devp = list[i];
			found = 1;
			break;
		}
	}
	uvc_free_device_list(list, 1);
	return (found);
}

static void find_try(void *arg);

static void
camera_add(struct find_ctx *fc, uvc_device_t *dev)
{
	uvc_device_descriptor_t *desc = NULL;
	uvc_device_handle_t *devh = NULL;
	struct camera *cam;
	uvc_error_t r;
	char f[5];
	uint32_t i;

	cam = calloc(1, sizeof(*cam));
	if (cam == NULL) {
		uvc_unref_device(dev);
		return;
	}
	TAILQ_INIT(&cam->watchers);
	cam->registry_id = fc->registry_id;
	strlcpy(cam->location, fc->location, sizeof(cam->location));
	cam->bus = uvc_get_bus_number(dev);
	cam->addr = uvc_get_device_address(dev);
	cam->vendor_id = fc->vid;
	cam->product_id = fc->pid;
	cam->uvc_dev = dev;

	usb_quiesce();
	if (uvc_get_device_descriptor(dev, &desc) == UVC_SUCCESS) {
		if (desc->product != NULL)
			strlcpy(cam->name, desc->product, sizeof(cam->name));
		if (desc->manufacturer != NULL)
			strlcpy(cam->manufacturer, desc->manufacturer,
			    sizeof(cam->manufacturer));
		if (desc->serialNumber != NULL)
			strlcpy(cam->serial, desc->serialNumber,
			    sizeof(cam->serial));
		cam->vendor_id = desc->idVendor;
		cam->product_id = desc->idProduct;
		uvc_free_device_descriptor(desc);
	}
	r = uvc_open(dev, &devh);
	if (r == UVC_SUCCESS) {
		(void)read_modes(cam, devh);
		uvc_close(devh);
	}
	usb_resume();
	if (r != UVC_SUCCESS) {
		cam_log("%s: can't open it: %s", fc->location, uvc_strerror(r));
		free(cam->modes);
		free(cam);
		uvc_unref_device(dev);
		return;
	}
	if (cam->name[0] == '\0')
		strlcpy(cam->name, fc->product[0] ? fc->product : "Camera",
		    sizeof(cam->name));
	if (cam->manufacturer[0] == '\0')
		strlcpy(cam->manufacturer, fc->vendor,
		    sizeof(cam->manufacturer));
	if (cam->serial[0] == '\0')
		strlcpy(cam->serial, fc->serial, sizeof(cam->serial));

	cam->id = g_next_camera_id++;
	TAILQ_INSERT_TAIL(&g_cameras, cam, link);
	cam_log("camera %u: %s (%s, %04x:%04x) at %s, registry entry %llu, "
	    "%u modes", cam->id, cam->name, cam->manufacturer,
	    cam->vendor_id, cam->product_id, cam->location,
	    (unsigned long long)cam->registry_id, cam->nmodes);
	for (i = 0; i < cam->nmodes; i++)
		cam_debug("  %s %ux%u, %u rates, fastest %.2f fps",
		    fourcc_str(cam->modes[i].format, f), cam->modes[i].width,
		    cam->modes[i].height, cam->modes[i].interval_count,
		    cam->modes[i].interval_count ? 1e7 /
		    cam->modes[i].intervals[0] : 0.0);
	clients_camera_added(cam);
}

static void
find_try(void *arg)
{
	struct find_ctx *fc = arg;
	uvc_device_t *dev;
	int bus, addr, r;

	if (fc->cancelled) {
		cam_debug("%s went away before it was found", fc->location);
		goto done;
	}
	if (camera_by_registry(fc->registry_id) != NULL)
		goto done;
	if (sscanf(fc->location, "ugen%d.%d", &bus, &addr) != 2) {
		cam_log("%s: not a ugen name", fc->location);
		goto done;
	}
	r = uvc_lookup(bus, addr, &dev);
	if (r == 1) {
		camera_add(fc, dev);
		goto done;
	}
	if (r == 0) {
		cam_debug("%s (%04x:%04x) has no video streaming interface",
		    fc->location, fc->vid, fc->pid);
		goto done;
	}
	if (++fc->tries >= FIND_TRIES) {
		cam_log("%s: libusb never listed it", fc->location);
		goto done;
	}
	dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
	    (int64_t)FIND_RETRY_MS * NSEC_PER_MSEC), g_main_q, fc, find_try);
	return;
done:
	TAILQ_REMOVE(&g_finding, fc, link);
	free(fc);
}

void
camera_arrived(uint64_t registry_id, const char *location, uint16_t vid,
    uint16_t pid, const char *product, const char *vendor, const char *serial)
{
	struct find_ctx *fc;

	if (camera_by_registry(registry_id) != NULL)
		return;
	TAILQ_FOREACH(fc, &g_finding, link)
		if (fc->registry_id == registry_id && !fc->cancelled)
			return;		/* already looking */
	fc = calloc(1, sizeof(*fc));
	if (fc == NULL)
		return;
	fc->registry_id = registry_id;
	strlcpy(fc->location, location, sizeof(fc->location));
	fc->vid = vid;
	fc->pid = pid;
	strlcpy(fc->product, product, sizeof(fc->product));
	strlcpy(fc->vendor, vendor, sizeof(fc->vendor));
	strlcpy(fc->serial, serial, sizeof(fc->serial));
	TAILQ_INSERT_TAIL(&g_finding, fc, link);
	find_try(fc);
}

/* ---- running a camera ---- */

static void frame_deliver(void *arg);

/* libuvc's frame thread: copy the frame and hand it to the main queue. */
static void
frame_cb(uvc_frame_t *f, void *ptr)
{
	struct camera_run *run = ptr;
	struct camera_frame_box *box;
	struct timespec ts;

	if (f->data_bytes == 0 || f->data_bytes > (64u << 20))
		return;
	if (atomic_load(&run->inflight) >= MAX_INFLIGHT) {
		atomic_fetch_add(&run->dropped, 1);
		return;
	}
	box = malloc(sizeof(*box) + f->data_bytes);
	if (box == NULL)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	box->camera_id = run->camera_id;
	box->run = run->gen;
	box->size = (uint32_t)f->data_bytes;
	box->width = f->width;
	box->height = f->height;
	box->timestamp_ns = (uint64_t)ts.tv_sec * 1000000000ull +
	    (uint64_t)ts.tv_nsec;
	memcpy(box->data, f->data, f->data_bytes);
	atomic_fetch_add(&run->inflight, 1);
	dispatch_async_f(g_main_q, box, frame_deliver);
}

static int
camera_start(struct camera *cam, const camerad_mode_t *mode)
{
	uvc_device_handle_t *devh = NULL;
	uvc_stream_handle_t *strm = NULL;
	uvc_stream_ctrl_t ctrl;
	struct camera_run *run;
	uvc_error_t r;
	int fps;
	char f[5];

	run = calloc(1, sizeof(*run));
	if (run == NULL)
		return (ENOMEM);
	run->camera_id = cam->id;
	run->gen = atomic_fetch_add(&g_run_gen, 1) + 1;
	fps = mode->interval ? (int)((10000000u + mode->interval / 2) /
	    mode->interval) : 0;

	usb_quiesce();
	r = uvc_open(cam->uvc_dev, &devh);
	if (r == UVC_SUCCESS) {
		/*
		 * Keep the rate the program asked for: with auto-exposure
		 * priority on (the Brio's default), a camera in dim light
		 * lowers its frame rate to expose longer.
		 */
		(void)uvc_set_ae_priority(devh, 0);
		r = uvc_get_stream_ctrl_format_size(devh, &ctrl,
		    uvc_for_fourcc(mode->format), (int)mode->width,
		    (int)mode->height, fps);
	}
	if (r == UVC_SUCCESS)
		r = uvc_stream_open_ctrl(devh, &strm, &ctrl);
	if (r == UVC_SUCCESS)
		r = uvc_stream_start(strm, frame_cb, run, 0);
	if (r != UVC_SUCCESS) {
		if (strm != NULL)
			uvc_stream_close(strm);
		if (devh != NULL)
			uvc_close(devh);
	}
	usb_resume();
	if (r != UVC_SUCCESS) {
		cam_log("camera %u: can't start %s %ux%u@%d: %s", cam->id,
		    fourcc_str(mode->format, f), mode->width, mode->height, fps,
		    uvc_strerror(r));
		free(run);
		return (r == UVC_ERROR_INVALID_MODE ? EINVAL :
		    r == UVC_ERROR_BUSY ? EBUSY :
		    r == UVC_ERROR_NO_DEVICE ? ENODEV : EIO);
	}
	cam->uvc_devh = devh;
	cam->uvc_strm = strm;
	cam->run = run;
	cam->running = true;
	cam->mode = *mode;
	cam->mode.interval = ctrl.dwFrameInterval;
	cam->max_frame = ctrl.dwMaxVideoFrameSize;
	cam->frames_in = 0;
	cam_log("camera %u: on, %s %ux%u at %.2f fps (frames up to %u bytes, "
	    "%u bytes per packet)", cam->id, fourcc_str(mode->format, f),
	    mode->width, mode->height,
	    ctrl.dwFrameInterval ? 1e7 / ctrl.dwFrameInterval : 0.0,
	    ctrl.dwMaxVideoFrameSize, ctrl.dwMaxPayloadTransferSize);
	clients_camera_mode(cam);
	return (0);
}

static void
camera_stop(struct camera *cam)
{
	if (!cam->running)
		return;
	/*
	 * Waits for the transfers (the event thread must run) and joins the
	 * frame thread, so nothing uses cam->run after this. Frames already
	 * queued for the main queue carry the run's generation, not the
	 * pointer, and are dropped.
	 */
	uvc_stream_stop(cam->uvc_strm);
	usb_quiesce();
	uvc_stream_close(cam->uvc_strm);
	uvc_close(cam->uvc_devh);
	usb_resume();
	cam->uvc_strm = NULL;
	cam->uvc_devh = NULL;
	cam->running = false;
	free(cam->run);
	cam->run = NULL;
	if (!cam->gone)
		clients_camera_mode(cam);
	cam_log("camera %u: off after %llu frames", cam->id,
	    (unsigned long long)cam->frames_in);
}

/* The size of a whole uncompressed frame; 0 for compressed formats. */
static uint32_t
frame_bytes(uint32_t format, uint32_t w, uint32_t h)
{
	switch (format) {
	case CAMERA_FORMAT_YUYV:
	case CAMERA_FORMAT_UYVY:
		return (w * h * 2);
	case CAMERA_FORMAT_NV12:
		return (w * h * 3 / 2);
	case CAMERA_FORMAT_GREY:
		return (w * h);
	default:
		return (0);
	}
}

/* Main queue: hand a frame to every stream watching. */
static void
frame_deliver(void *arg)
{
	struct camera_frame_box *box = arg;
	struct camera *cam;
	struct camera_run *run;
	struct stream *s;
	camerad_ev_frame_t ev;
	uint32_t i, slot, dropped_cam, expect;

	cam = camera_by_id(box->camera_id);
	run = cam != NULL ? cam->run : NULL;
	if (run == NULL || run->gen != box->run) {
		free(box);
		return;
	}
	atomic_fetch_sub(&run->inflight, 1);
	dropped_cam = atomic_exchange(&run->dropped, 0);
	cam->sequence++;
	cam->frames_in++;

	/*
	 * An uncompressed frame of the wrong size lost packets on the way
	 * (libuvc hands over what it has when the next frame starts): it
	 * isn't an image, so it counts as dropped.
	 */
	expect = frame_bytes(cam->mode.format, box->width, box->height);
	if (expect != 0 && box->size != expect) {
		cam_debug("camera %u: short frame, %u of %u bytes", cam->id,
		    box->size, expect);
		dropped_cam++;
		TAILQ_FOREACH(s, &cam->watchers, cam_link)
			s->dropped += dropped_cam;
		free(box);
		return;
	}

	TAILQ_FOREACH(s, &cam->watchers, cam_link) {
		s->dropped += dropped_cam;
		if (s->state != CAMERAD_STREAM_RUNNING || s->base == NULL)
			continue;
		if (box->size > s->slot_size || client_backlogged(s->client)) {
			s->dropped++;
			continue;
		}
		slot = CAMERAD_STREAM_SLOTS;
		for (i = 0; i < CAMERAD_STREAM_SLOTS; i++) {
			if (!s->held[i]) {
				slot = i;
				break;
			}
		}
		if (slot == CAMERAD_STREAM_SLOTS) {
			s->dropped++;
			continue;
		}
		memcpy(s->base + slot * s->slot_size, box->data, box->size);
		s->held[slot] = true;
		memset(&ev, 0, sizeof(ev));
		ev.hdr.size = sizeof(ev);
		ev.hdr.type = CAMERAD_EV_FRAME;
		ev.stream = s->id;
		ev.index = slot;
		ev.size = box->size;
		ev.format = cam->mode.format;
		ev.width = box->width;
		ev.height = box->height;
		ev.sequence = cam->sequence;
		ev.timestamp_ns = box->timestamp_ns;
		ev.dropped = s->dropped;
		s->dropped = 0;
		s->frames++;
		client_send(s->client, &ev, sizeof(ev), -1);
	}
	free(box);
}

/* ---- streams ---- */

static bool
mode_has_interval(const camerad_wire_mode_t *m, uint32_t interval)
{
	uint32_t i;

	for (i = 0; i < m->interval_count; i++)
		if (m->intervals[i] == interval)
			return (true);
	return (false);
}

/*
 * The mode a stream asking for `want` gets: 0, or EINVAL (no such mode) or
 * EBUSY (the camera runs in another one).
 */
int
camera_mode_resolve(struct camera *cam, const camerad_mode_t *want,
    camerad_mode_t *out)
{
	const camerad_wire_mode_t *m = NULL;
	uint32_t i;

	if (want->format == 0 && want->width == 0 && want->height == 0 &&
	    want->interval == 0) {
		if (cam->running) {
			*out = cam->mode;
			return (0);
		}
		if (cam->nmodes == 0)
			return (EINVAL);
		m = &cam->modes[0];
		out->format = m->format;
		out->width = m->width;
		out->height = m->height;
		out->interval = m->default_interval;
		return (0);
	}
	for (i = 0; i < cam->nmodes; i++) {
		const camerad_wire_mode_t *c = &cam->modes[i];

		if (want->format != 0 && c->format != want->format)
			continue;
		if (want->width != 0 && c->width != want->width)
			continue;
		if (want->height != 0 && c->height != want->height)
			continue;
		if (want->interval != 0 && !mode_has_interval(c, want->interval))
			continue;
		m = c;
		break;
	}
	if (m == NULL)
		return (EINVAL);
	out->format = m->format;
	out->width = m->width;
	out->height = m->height;
	out->interval = want->interval ? want->interval : m->default_interval;
	if (cam->running) {
		if (cam->mode.format != out->format ||
		    cam->mode.width != out->width ||
		    cam->mode.height != out->height)
			return (EBUSY);
		if (want->interval != 0 && want->interval != cam->mode.interval)
			return (EBUSY);
		out->interval = cam->mode.interval;
	}
	return (0);
}

/* Start `s` on its camera (starting the camera if it's off). 0 or errno. */
int
camera_attach(struct camera *cam, struct stream *s)
{
	camerad_mode_t mode;
	size_t slot;
	int err;

	err = camera_mode_resolve(cam, &s->want, &mode);
	if (err != 0)
		return (err);
	if (!cam->running) {
		err = camera_start(cam, &mode);
		if (err != 0)
			return (err);
	}
	slot = cam->max_frame;
	for (uint32_t i = 0; i < cam->nmodes; i++) {
		const camerad_wire_mode_t *m = &cam->modes[i];

		if (m->format == cam->mode.format &&
		    m->width == cam->mode.width &&
		    m->height == cam->mode.height &&
		    m->max_frame_size > slot)
			slot = m->max_frame_size;
	}
	if (slot == 0)
		slot = (size_t)cam->mode.width * cam->mode.height * 4;
	err = stream_buffers_make(s, slot);
	if (err != 0) {
		if (TAILQ_EMPTY(&cam->watchers))
			camera_stop(cam);
		return (err);
	}
	TAILQ_INSERT_TAIL(&cam->watchers, s, cam_link);
	s->attached = true;
	s->state = CAMERAD_STREAM_RUNNING;
	stream_send_state(s, CAMERAD_STREAM_RUNNING, 0);
	return (0);
}

/* `s` stops watching; the camera stops with its last watcher. */
void
camera_detach(struct stream *s)
{
	struct camera *cam = s->camera;

	if (cam == NULL || !s->attached)
		return;
	TAILQ_REMOVE(&cam->watchers, s, cam_link);
	s->attached = false;
	if (TAILQ_EMPTY(&cam->watchers))
		camera_stop(cam);
}

static void
camera_free(struct camera *cam)
{
	if (cam->uvc_dev != NULL)
		uvc_unref_device(cam->uvc_dev);
	free(cam->modes);
	free(cam);
}

void
camera_departed(uint64_t registry_id)
{
	struct camera *cam = camera_by_registry(registry_id);

	if (cam == NULL) {
		struct find_ctx *fc;

		/* Maybe still being looked for: make that give up. */
		TAILQ_FOREACH(fc, &g_finding, link)
			if (fc->registry_id == registry_id)
				fc->cancelled = true;
		return;
	}
	cam_log("camera %u: %s at %s is gone", cam->id, cam->name,
	    cam->location);
	cam->gone = true;
	/* Ends its streams (ENODEV), which turns it off. */
	clients_camera_removed(cam);
	camera_stop(cam);
	TAILQ_REMOVE(&g_cameras, cam, link);
	camera_free(cam);
}

/* Exit: every camera off. */
void
cameras_shutdown(void)
{
	struct camera *cam;
	struct stream *s;

	TAILQ_FOREACH(cam, &g_cameras, link) {
		while ((s = TAILQ_FIRST(&cam->watchers)) != NULL)
			stream_end(s, CAMERAD_STREAM_STOPPED, ECANCELED);
		camera_stop(cam);
	}
}
