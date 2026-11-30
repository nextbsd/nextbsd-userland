# Vendored: libuvc

**Upstream:** https://github.com/libuvc/libuvc
**Version:** **0.0.9**, tag `v0.0.9` (commit `448d78b9aa4f54172c1ca5b5d1b4a6b9b93f7957`, released 2026-10-29)
**Tag archive SHA-256:** `825775b21b8558ac2afcbc2561ab1e5081898c9b0296673fcaa7cabb6e94078e`
(`https://github.com/libuvc/libuvc/archive/refs/tags/v0.0.9.tar.gz`)
**Imported:** 2026-11-29 ([nextbsd/nextbsd#657](https://github.com/nextbsd/nextbsd/issues/657))
**License:** BSD 3-clause (`dist/LICENSE.txt`)

## Why

camerad (`src/camerad`) drives USB video class cameras over FreeBSD's base
libusb. libuvc is the UVC protocol on top of libusb: descriptor parsing,
probe and commit, isochronous and bulk streaming, payload headers, and the
camera controls. It is what FreeBSD's `multimedia/libuvc` port packages, and
writing our own would have meant re-doing all of it.

## Layout

| Path | What |
|---|---|
| `dist/` | libuvc 0.0.9, **unmodified**, trimmed by `nextbsd-trim.sh` to the library sources and headers camerad builds, plus `LICENSE.txt`, `README.md` and `changelog.txt` |
| `nextbsd/libuvc/libuvc_config.h` | what upstream's CMake build generates from `dist/include/libuvc/libuvc_config.h.in` for 0.0.9 without libjpeg |
| `nextbsd-trim.sh` | re-creates `dist/` from the pinned archive (it checks the SHA-256 above) |

Left out of `dist/`: `src/frame-mjpeg.c` (needs libjpeg; camerad hands MJPEG
frames to programs as they come), `src/example.c`, `src/test.cxx`,
`src/ctrl-gen.py`, `test/`, `cameras/`, `cmake/`, `CMakeLists.txt`,
`libuvc.pc.in`, `libuvcConfig.cmake`, `doxygen.conf`, `standard-units.yaml`.

There are no NextBSD patches.

To re-vendor: change `VERSION` and `SHA256` in `nextbsd-trim.sh`, run it,
update `nextbsd/libuvc/libuvc_config.h` and this file, and check `git diff`
for files the new version added or removed.

## Build

Not a library of its own: `src/camerad/Makefile` compiles the eight
`dist/src/*.c` files into camerad (`-w` on them: upstream's code, not ours to
warn about) with `nextbsd/` ahead of `dist/include` on the include path. It
links base `libusb` (FreeBSD's implementation of the libusb 1.0 API) and
`pthread`. Nothing is installed but camerad.

## How camerad uses it

libuvc gets camerad's libusb context (`uvc_init(&ctx, usb_ctx)`), so it does
not start an event thread of its own; camerad's thread handles libusb events.
That matters on FreeBSD: `libusb_set_interface_alt_setting()`, which libuvc
calls to start and stop a stream, closes and re-creates the device's transfer
table, and if another thread is handling that device's events at the same
moment, FreeBSD's libusb marks the device gone and every later transfer fails
with `LIBUSB_ERROR_NO_DEVICE` (with libuvc's own thread, `uvc_start_streaming`
failed this way every time on the XPS 13 9320 with a Logitech Brio 100). So
camerad pauses its event thread around `uvc_open`, `uvc_stream_open_ctrl` +
`uvc_stream_start`, `uvc_stream_close` and `uvc_close`; see the comment at the
top of `src/camerad/camera.c`. `libusb_lock_events()` would not do: in
FreeBSD's libusb it only records which thread handles events.
