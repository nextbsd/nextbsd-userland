# audiod — NextBSD's system mixer (nextbsd/nextbsd#781).
#
# Builds /usr/sbin/audiod; runs as a launchd daemon under
# overlay/System/Library/LaunchDaemons/org.nextbsd.audiod.plist. It runs
# base's virtual_oss behind /dev/dsp, playing to the chosen output and
# recording from the chosen input, and switches them live.
#
# Build:   cd src/audiod && make SYSROOT=/path/to/rootfs
# Install: make DESTDIR=/path/to/rootfs install

PROG=		audiod
MAN=		audiod.8
SRCS=		audiod.c

# WARNS=0 keeps the FreeBSD machinery from adding -Werror over the
# CoreFoundation headers, as in camerad, WLAN and Bluetooth.
WARNS=		0
CFLAGS+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS+=	-Wmissing-prototypes -Wpointer-arith
CFLAGS+=	-O2 -pipe -fblocks
# <notify.h> includes os/base.h from the libnotify shims, as bluetoothd's.
CFLAGS+=	-I${.CURDIR}/../Libnotify/freebsd-shims
# <IOKit/IOKitLib.h> straight from libIOKit's real source header, ahead of the
# freebsd-shims IOKit stub, which lacks IONotificationPortRef. Same as
# bluetoothd and wland.
CFLAGS+=	-I${.CURDIR}/../libIOKit

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
LDFLAGS+=	-L${SYSROOT}/usr/lib/system
LDFLAGS+=	-Wl,--allow-shlib-undefined
.else
LDFLAGS+=	-L/usr/lib/system	# a native build on NextBSD
.endif
LDFLAGS+=	-Wl,-rpath,/usr/lib/system

#   -lCoreFoundation  reading org.nextbsd.audio.plist
#   -lSystemConfiguration  bluetoothd's headsets (State:/Bluetooth)
#   -lnotify          org.nextbsd.audio.prefs in, org.nextbsd.audio.route out
#   -lIOKit           pcm arrivals and departures, display hotplug
#                     (nextbsd/nextbsd#1122)
#   -lsystem_dispatch, -l:libsystem_blocks.so  the main queue (not
#                     -ldispatch / -lBlocksRuntime, see WLAN's Makefile, #378)
LDADD+=		-lSystemConfiguration -lCoreFoundation -lnotify -lIOKit
LDADD+=		-lsystem_dispatch -l:libsystem_blocks.so

BINDIR=		/usr/sbin
.include <bsd.prog.mk>
