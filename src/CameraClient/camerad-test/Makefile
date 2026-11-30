# camerad-test — check camerad from the command line (nextbsd/nextbsd#657).
# Links libCameraClient: from the sysroot, where build-userland.sh installs
# it first, or on a NextBSD machine the one built in .. or installed.

PROG=		camerad-test
MAN=		camerad-test.1
SRCS=		camerad-test.c
BINDIR=		/usr/bin

WARNS=		0
CFLAGS+=	-O2 -pipe
CFLAGS+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS+=	-Wmissing-prototypes -Wpointer-arith
# <CameraClient/CameraClient.h>
CFLAGS+=	-I${.CURDIR}/../..

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
LDFLAGS+=	-L${SYSROOT}/usr/lib/system
LDFLAGS+=	-Wl,--allow-shlib-undefined
.else
# A native build on NextBSD: the library just built next door, else the
# installed one.
LDFLAGS+=	-L${.CURDIR}/.. -L/usr/lib/system
.endif
LDFLAGS+=	-Wl,-rpath,/usr/lib/system
LDADD+=		-lCameraClient

.include <bsd.prog.mk>
