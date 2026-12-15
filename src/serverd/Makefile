# serverd — org.nextbsd.serverd: Server.app's jails and crash dumps when
# the network changes. A small daemon on configd's SCDynamicStore, like
# PreferencesMonitor; serveradmin does the work.
#
# Build:   make -C src/serverd SYSROOT=/path/to/rootfs
# Install: make -C src/serverd DESTDIR=/path/to/rootfs install

PROG=		serverd
SRCS=		serverd.c
MAN=		serverd.8
BINDIR=		/usr/libexec

# WARNS=0: the CoreFoundation and SystemConfiguration public headers do not
# build under WARNS>0's -Wsystem-headers -Werror.
WARNS=		0

CFLAGS+=	-O2 -pipe -fblocks
CFLAGS+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS+=	-Wmissing-prototypes -Wpointer-arith

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
LDFLAGS+=	-L${SYSROOT}/usr/lib/system
LDFLAGS+=	-Wl,-rpath,/usr/lib/system
LDFLAGS+=	-Wl,--allow-shlib-undefined
.endif

LDADD+=		-lsystem_kernel
LDADD+=		-lSystemConfiguration -lCoreFoundation
LDADD+=		-lsystem_dispatch -l:libsystem_blocks.so

# FreeBSD base libs: releng/15.1 src.libnames.mk requires LIBADD, not LDADD+=-lfoo.
LIBADD+=	pthread

.include <bsd.prog.mk>
