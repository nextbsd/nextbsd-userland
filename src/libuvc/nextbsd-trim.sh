#!/bin/sh
# Re-create dist/ from libuvc's pinned release archive (see VENDORED.md).
#
#   cd src/libuvc && ./nextbsd-trim.sh [libuvc-0.0.9.tar.gz]
#
# Without an argument it downloads the archive. It refuses an archive whose
# SHA-256 isn't the pinned one, then keeps only what camerad builds and the
# licence: dist/ stays byte-for-byte upstream's otherwise.
set -eu

VERSION=0.0.9
URL="https://github.com/libuvc/libuvc/archive/refs/tags/v${VERSION}.tar.gz"
SHA256=825775b21b8558ac2afcbc2561ab1e5081898c9b0296673fcaa7cabb6e94078e

here=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

if [ $# -ge 1 ]; then
	cp "$1" "$work/libuvc.tar.gz"
else
	fetch -o "$work/libuvc.tar.gz" "$URL" 2>/dev/null ||
	    curl -fsSL -o "$work/libuvc.tar.gz" "$URL"
fi
if command -v sha256sum >/dev/null 2>&1; then
	got=$(sha256sum "$work/libuvc.tar.gz" | cut -d' ' -f1)
else
	got=$(sha256 -q "$work/libuvc.tar.gz")
fi
if [ "$got" != "$SHA256" ]; then
	echo "nextbsd-trim.sh: SHA-256 $got is not the pinned $SHA256" >&2
	exit 1
fi
tar -xzf "$work/libuvc.tar.gz" -C "$work"
src="$work/libuvc-$VERSION"

rm -rf "$here/dist"
mkdir -p "$here/dist/include/libuvc" "$here/dist/src"
for f in LICENSE.txt README.md changelog.txt; do
	cp "$src/$f" "$here/dist/$f"
done
for f in libuvc/libuvc.h libuvc/libuvc_internal.h libuvc/libuvc_config.h.in \
    utlist.h; do
	cp "$src/include/$f" "$here/dist/include/$f"
done
for f in ctrl.c ctrl-gen.c device.c diag.c frame.c init.c misc.c stream.c; do
	cp "$src/src/$f" "$here/dist/src/$f"
done
echo "dist/ is libuvc $VERSION"
