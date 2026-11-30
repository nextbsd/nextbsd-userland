# libCameraClient — programs' side of camerad (nextbsd/nextbsd#657).
#
# Installed flat, like libDiskArbitration: /usr/lib/system/libCameraClient.so.1,
# <CameraClient/CameraClient.h>, and a pkg-config file for meson builds such
# as nextbsd-webkit-support's GStreamer source (#760). CameraProtocol.h is the
# wire protocol camerad shares with it and is not installed.

LIB=		CameraClient
SHLIB_MAJOR=	1
SRCS=		CameraClient.c
NO_MAN=		yes

WARNS=		0
CFLAGS+=	-O2 -pipe
CFLAGS+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS+=	-Wmissing-prototypes -Wpointer-arith
CFLAGS+=	-I${.CURDIR}
CFLAGS+=	-I${.CURDIR}/../launchd/liblaunch
CFLAGS+=	-I${.CURDIR}/../launchd/freebsd-shims

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
LDADD+=		-L${SYSROOT}/usr/lib/system
LDADD+=		-Wl,--allow-shlib-undefined
.else
LDADD+=		-L/usr/lib/system	# a native build on NextBSD
.endif
LDADD+=		-llaunch -lsystem_kernel
LDADD+=		-Wl,-rpath,${PREFIX}/lib/system

INCS=		CameraClient.h
INCSDIR=	${PREFIX}/include/CameraClient
LIBDIR=		${PREFIX}/lib/system
PREFIX?=	/usr

FILES=		CameraClient.pc
FILESDIR=	${PREFIX}/libdata/pkgconfig

.include <bsd.lib.mk>
