/*-
 * Copyright (c) 2026, Joseph Maloney
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * iokit_watch.c - follow USB cameras through the IORegistry.
 *
 * Same shape as bluetoothd's and wland's iokit_watch.c (after
 * DiskArbitration's da_iokit_subscribe.c): one IONotificationPort, a
 * kIOFirstMatchNotification and a kIOTerminatedNotification watch on
 * IOUSBHostDevice, and the arming iterators drained at registration so a
 * camera that is already plugged in counts as an arrival. The port's
 * callbacks run on g_main_q, where the camera table lives, so they act
 * directly.
 *
 * Which devices: the kernel publishes each USB device as an
 * IOUSBHostDevice with its descriptor fields as properties. A UVC camera
 * says bInterfaceClass 14 (video) or bDeviceClass 14; composite devices
 * (bDeviceClass 239, interface associations) may put the video function
 * behind another interface, so those are checked too. camera.c then asks
 * libuvc, which reads the configuration descriptor, whether the device
 * really has a video streaming interface.
 */

#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "camerad.h"

#define	USB_CLASS		"IOUSBHostDevice"
#define	USB_CLASS_VIDEO		14
#define	USB_CLASS_MISC		239	/* composite, with IADs */

static IONotificationPortRef g_notify;

static void
prop_string(CFDictionaryRef props, const char *key, char *out, size_t len)
{
	CFStringRef k;
	CFTypeRef v;

	out[0] = '\0';
	k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	if (k == NULL)
		return;
	v = CFDictionaryGetValue(props, k);
	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID())
		(void)CFStringGetCString(v, out, (CFIndex)len,
		    kCFStringEncodingUTF8);
}

static long long
prop_num(CFDictionaryRef props, const char *key)
{
	CFStringRef k;
	CFTypeRef v;
	long long n = -1;

	k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
	if (k == NULL)
		return (-1);
	v = CFDictionaryGetValue(props, k);
	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID())
		(void)CFNumberGetValue(v, kCFNumberLongLongType, &n);
	return (n);
}

static void
usb_arrived(io_object_t obj)
{
	CFMutableDictionaryRef props = NULL;
	char ugen[64], product[CAMERAD_MAX_NAME], vendor[CAMERAD_MAX_NAME];
	char serial[64];
	long long dclass, iclass;
	uint64_t id;

	if (IORegistryEntryGetRegistryEntryID(obj, &id) != KERN_SUCCESS)
		return;
	if (IORegistryEntryCreateCFProperties(obj, &props, NULL, 0) !=
	    KERN_SUCCESS || props == NULL)
		return;
	dclass = prop_num(props, "bDeviceClass");
	iclass = prop_num(props, "bInterfaceClass");
	prop_string(props, "org.nextbsd.ugen", ugen, sizeof(ugen));
	if (ugen[0] == '\0')
		prop_string(props, "name", ugen, sizeof(ugen));
	prop_string(props, "USB Product Name", product, sizeof(product));
	prop_string(props, "USB Vendor Name", vendor, sizeof(vendor));
	prop_string(props, "USB Serial Number", serial, sizeof(serial));
	if (dclass == USB_CLASS_VIDEO || iclass == USB_CLASS_VIDEO ||
	    dclass == USB_CLASS_MISC) {
		cam_debug("IOKit: %s %s (class %lld/%lld), registry entry %llu",
		    ugen, product, dclass, iclass, (unsigned long long)id);
		camera_arrived(id, ugen,
		    (uint16_t)prop_num(props, "idVendor"),
		    (uint16_t)prop_num(props, "idProduct"),
		    product, vendor, serial);
	}
	CFRelease(props);
}

static void
matched_callback(void *refcon, io_iterator_t it)
{
	io_object_t obj;

	(void)refcon;
	while ((obj = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		usb_arrived(obj);
		IOObjectRelease(obj);
	}
}

static void
terminated_callback(void *refcon, io_iterator_t it)
{
	io_object_t obj;
	uint64_t id;

	(void)refcon;
	while ((obj = IOIteratorNext(it)) != IO_OBJECT_NULL) {
		if (IORegistryEntryGetRegistryEntryID(obj, &id) ==
		    KERN_SUCCESS) {
			cam_debug("IOKit: registry entry %llu terminated",
			    (unsigned long long)id);
			camera_departed(id);
		}
		IOObjectRelease(obj);
	}
}

int
iokit_watch_start(void)
{
	io_iterator_t match_it = IO_OBJECT_NULL, term_it = IO_OBJECT_NULL;
	kern_return_t kr;
	int fd;

	/* No /dev/ioregistry: a kernel without the in-kernel registry. */
	fd = open("/dev/ioregistry", O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		cam_log("no /dev/ioregistry: can't follow USB devices");
		return (-1);
	}
	(void)close(fd);

	g_notify = IONotificationPortCreate(kIOMainPortDefault);
	if (g_notify == NULL) {
		cam_log("IONotificationPortCreate failed");
		return (-1);
	}
	IONotificationPortSetDispatchQueue(g_notify, g_main_q);

	/* Each call consumes its matching dictionary. */
	kr = IOServiceAddMatchingNotification(g_notify,
	    kIOFirstMatchNotification, IOServiceMatching(USB_CLASS),
	    matched_callback, NULL, &match_it);
	if (kr != KERN_SUCCESS) {
		cam_log("AddMatchingNotification(first match) kr=0x%x",
		    (unsigned)kr);
		return (-1);
	}
	kr = IOServiceAddMatchingNotification(g_notify,
	    kIOTerminatedNotification, IOServiceMatching(USB_CLASS),
	    terminated_callback, NULL, &term_it);
	if (kr != KERN_SUCCESS) {
		cam_log("AddMatchingNotification(terminated) kr=0x%x",
		    (unsigned)kr);
		return (-1);
	}
	/*
	 * Arm both: what already matches is the cameras plugged in now. This
	 * runs on g_main_q (main() queues it), like the callbacks.
	 */
	matched_callback(NULL, match_it);
	terminated_callback(NULL, term_it);
	IOObjectRelease(match_it);
	IOObjectRelease(term_it);
	return (0);
}
