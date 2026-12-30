# netbootd — org.nextbsd.netbootd: Server.app's Network Boot. Proxy DHCP,
# TFTP and HTTP for starting other computers from NextBSD's live ISO.
# serveradmin netboot fills its folder and turns it on.
#
# Build:   make -C src/netbootd SYSROOT=/path/to/rootfs
# Install: make -C src/netbootd DESTDIR=/path/to/rootfs install

PROG=		netbootd
MAN=		netbootd.8
BINDIR=		/usr/libexec

CFLAGS+=	-O2 -pipe
CFLAGS+=	-Wall -Wextra -Wshadow -Wstrict-prototypes
CFLAGS+=	-Wmissing-prototypes -Wpointer-arith

SYSROOT?=
.if !empty(SYSROOT)
CFLAGS+=	-I${SYSROOT}/usr/include
.endif

.include <bsd.prog.mk>
