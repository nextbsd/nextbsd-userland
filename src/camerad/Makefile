# camerad — NextBSD's camera daemon (nextbsd/nextbsd#657).
#
# Builds /usr/sbin/camerad; runs as a launchd daemon under
# overlay/System/Library/LaunchDaemons/org.nextbsd.camerad.plist. Programs
# reach it through libCameraClient (src/CameraClient).
#
# libuvc (src/libuvc/dist, vendored unmodified, see its VENDORED.md) is
# compiled straight into camerad: nothing else uses it, so it isn't shipped
# as a library of its own.
#
# Build:   cd src/camerad && make SYSROOT=/path/to/rootfs
# Install: make DESTDIR=/path/to/rootfs install

PROG=		camerad
MAN=		camerad.8
CAMERAD_SRCS=	camerad.c camera.c client.c consent.c iokit_watch.c mach.c
SRCS=		${CAMERAD_SRCS}

# libuvc 0.0.9, without frame-mjpeg.c (no libjpeg: MJPEG frames go to
# programs as they come) and the example/test programs.
.PATH:		${.CURDIR}/../libuvc/dist/src
UVC_SRCS=	ctrl.c ctrl-gen.c device.c diag.c frame.c init.c misc.c stream.c
SRCS+=		${UVC_SRCS}
# libuvc_config.h (nextbsd/) first, then upstream's headers.
CFLAGS+=	-I${.CURDIR}/../libuvc/nextbsd
CFLAGS+=	-I${.CURDIR}/../libuvc/dist/include
.for f in ${UVC_SRCS}
CFLAGS.${f}+=	-w
.endfor

# Our own files get the warnings; WARNS=0 keeps the FreeBSD machinery from
# adding -Werror over the CoreFoundation headers, as in WLAN and Bluetooth.
WARNS=		0
.for f in ${CAMERAD_SRCS}
CFLAGS.${f}+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS.${f}+=	-Wmissing-prototypes -Wpointer-arith
.endfor
CFLAGS+=	-O2 -pipe -fblocks

# CameraProtocol.h and CameraClient.h (the FourCCs).
CFLAGS+=	-I${.CURDIR}/../CameraClient
# libIOKit's real header ahead of the freebsd-shims stub, as WLAN does.
CFLAGS+=	-I${.CURDIR}/../libIOKit
# <servers/bootstrap.h>: bootstrap_check_in and bootstrap_port.
CFLAGS+=	-I${.CURDIR}/../launchd/liblaunch
CFLAGS+=	-I${.CURDIR}/../launchd/freebsd-shims

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
LDFLAGS+=	-L${SYSROOT}/usr/lib/system
LDFLAGS+=	-Wl,--allow-shlib-undefined
.else
LDFLAGS+=	-L/usr/lib/system	# a native build on NextBSD
.endif
LDFLAGS+=	-Wl,-rpath,/usr/lib/system

#   -llaunch          bootstrap_check_in, bootstrap_port
#   -lsystem_kernel   mach_msg and the port calls
#   -lIOKit           IONotificationPort, IOServiceAddMatchingNotification
#   -lCoreFoundation  the registry entries' properties
#   -lsystem_dispatch, -l:libsystem_blocks.so  the main queue (not
#                     -ldispatch / -lBlocksRuntime, see WLAN's Makefile, #378)
LDADD+=		-llaunch -lsystem_kernel -lIOKit -lCoreFoundation
LDADD+=		-lsystem_dispatch -l:libsystem_blocks.so

BINDIR=		/usr/sbin

# FreeBSD base: libusb (FreeBSD's libusb 1.0 API), pthreads.
LIBADD+=	usb pthread
.include <bsd.prog.mk>
