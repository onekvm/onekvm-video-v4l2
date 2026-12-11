# onekvm-video-v4l2

English | [简体中文](README.zh-CN.md)

`onekvm-video-v4l2` is the standalone native V4L2 video backend for OneKVM.
It replaces the old Go `-buildmode=plugin` package with a C shared library that
OneKVM Core loads through `onekvm_video_backend_query`. Capture uses Linux
V4L2; H.264 encoding uses libx264, with an optional V4L2 memory-to-memory
encoder when the kernel exposes one. This repository does not contain HID or
USB gadget code.

## Features

- Captures NV12 or YUV420P frames from a V4L2 device (default `/dev/video0`).
- Encodes H.264 (AUTO selects H.264) with Annex-B NAL units.
- Encodes primary MJPEG in software. Each packet is a complete JPEG.
  Frames that exceed the geometry-based budget are re-encoded at lower
  quality within the 4 MiB minus one byte Tight transport limit.
- Advertises 1080p60, 720p60, and 480p30 output profiles.
- Maps configured height `1080` / `720` / `480` to those sizes; height `0`
  keeps the device's current format.
- Reports whether capture is streaming and can interrupt a blocking read.
- Falls back to libx264 when no V4L2 M2M H.264 encoder is available.

The backend is deployed as a single shared library:

```text
/usr/lib/onekvm/video-backends/v4l2.so
```

OpenEmbedded packaging for this backend lives in `onekvm-distro`. The project
is a standalone CMake build and has no compile-time dependency on
`onekvm-core` sources.

## Host-side tests

These tests do not need a camera. `vivid-capture-test` prints `SKIP` and exits
0 when no capture-capable `/dev/video*` node is present:

```sh
cmake -S . -B build \
  -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Build dependencies: CMake 3.16+, a C11 compiler, pkg-config, `libx264`
(`pkg-config --exists x264`, typically `libx264-dev` on Debian/Ubuntu), and
pthread. The tests `dlopen` the just-built `v4l2.so`; they do not use an
installed path.

Production OneKVM x86 QEMU kernels currently ship with MEDIA disabled, so
guest `make x86-acceptance` cannot exercise this backend. Capture tests belong
on a media-enabled host with `vivid` (or a real V4L2 capture device), not in
the default x86 acceptance guest.

Install a local prefix with:

```sh
DESTDIR="$PWD/stage" cmake --install build --prefix /usr
```

That installs the library, `include/onekvm/video_backend_v1.h`, the device
backend descriptor, and the system-plugin registration.

## OneKVM ABI

The shared library exports one entry point:

- `onekvm_video_backend_query` for video capture and encoding.

The interface is defined in `include/onekvm/video_backend_v1.h`. Core checks
the reported `driver_id` (`v4l2`) against the descriptor `driver` field and
rejects an incompatible ABI instead of crashing. Bound-encoder entry points
stay `NULL`. Encoder allocation and `source_snapshot` are implemented so
optional plugins such as Recall can use the same v1 tail ABI as hardware
backends.

The libx264 fallback lends the contiguous Annex-B data to the caller, which
must consume or copy it before the next encoder call.

## License

This project is licensed under the GNU General Public License v2.0 or later
because it links libx264. See [LICENSE](LICENSE).


## Reusable V4L2 image transforms

`include/onekvm/v4l2_transform.h` and `src/v4l2_transform.c` provide a standalone
mem2mem scaler/colour converter for platform backends. They use standard V4L2
OUTPUT DMA-BUF, cacheable CAPTURE MMAP, crop selection and colour metadata;
RGB565 is the current destination format. The caller supplies the device path
(platforms may expose `/dev/onekvm-vproc`). Each instance reuses DMA attachments
and its output mapping and holds at most one pending job or borrowed frame.
A zero receive timeout never waits. Keep source data alive until completion or
destruction, and release a received frame explicitly. Errors return negative
errno values; no software conversion fallback is supplied.
