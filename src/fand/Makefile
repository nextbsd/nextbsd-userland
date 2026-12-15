# fand - steps the Raspberry Pi 5 Active Cooler by temperature
# (nextbsd/nextbsd-kernel#112).
#
# Builds /usr/sbin/fand; runs as a launchd daemon under
# overlay/System/Library/LaunchDaemons/org.nextbsd.fand.plist.
#
# Build:   cd src/fand && make SYSROOT=/path/to/rootfs
# Install: make DESTDIR=/path/to/rootfs install

PROG=		fand
MAN=		fand.8
SRCS=		fand.c

# Plain C on the base system only: no CoreFoundation, no libdispatch.
WARNS?=		6
CFLAGS+=	-O2 -pipe

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
.endif

BINDIR=		/usr/sbin
.include <bsd.prog.mk>
