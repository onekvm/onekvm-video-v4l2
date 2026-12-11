/* SPDX-License-Identifier: MIT */
#include <onekvm/v4l2_transform.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SOURCE_SLOTS 32
#define OUTPUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

struct source_slot { int fd; dev_t dev; ino_t ino; };
struct onekvm_v4l2_transform {
    int fd, pending, held, failed;
    unsigned slots, next_slot, active_slot;
    uint32_t source_size, stride, size;
    void *pixels;
    struct source_slot source[SOURCE_SLOTS];
    struct onekvm_v4l2_transform_config config;
};

static int xioctl(int fd, unsigned long command, void *arg) {
    int ret;
    do ret = ioctl(fd, command, arg); while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

void onekvm_v4l2_transform_destroy(struct onekvm_v4l2_transform *t) {
    if (!t) return;
    if (t->fd >= 0) {
        enum v4l2_buf_type type = OUTPUT;
        xioctl(t->fd, VIDIOC_STREAMOFF, &type);
        type = CAPTURE;
        xioctl(t->fd, VIDIOC_STREAMOFF, &type);
        if (t->pixels) munmap(t->pixels, t->size);
        close(t->fd);
    }
    for (unsigned i = 0; i < SOURCE_SLOTS; ++i)
        if (t->source[i].fd >= 0) close(t->source[i].fd);
    free(t);
}

static int format(int fd, unsigned type, uint32_t width, uint32_t height,
                  uint32_t pixel, uint32_t stride,
                  const struct onekvm_v4l2_transform_config *c, struct v4l2_format *fmt) {
    *fmt = (struct v4l2_format){ .type = type, .fmt.pix_mp = {
        .width = width, .height = height, .pixelformat = pixel,
        .field = V4L2_FIELD_NONE, .num_planes = 1,
        .colorspace = c->colorspace, .ycbcr_enc = c->ycbcr_enc,
        .quantization = type == OUTPUT || pixel == V4L2_PIX_FMT_YUYV ?
            c->quantization : V4L2_QUANTIZATION_FULL_RANGE,
        .xfer_func = c->xfer_func, .plane_fmt[0].bytesperline = stride } };
    int convert = type == CAPTURE && c->output_colorspace;
    if (convert) {
        fmt->fmt.pix_mp.flags = V4L2_PIX_FMT_FLAG_SET_CSC;
        fmt->fmt.pix_mp.colorspace = c->output_colorspace;
        fmt->fmt.pix_mp.ycbcr_enc = c->output_ycbcr_enc;
        fmt->fmt.pix_mp.quantization = c->output_quantization;
    }
    int ret = xioctl(fd, VIDIOC_S_FMT, fmt);
    if (ret) return ret;
    if (fmt->fmt.pix_mp.width != width || fmt->fmt.pix_mp.height != height ||
        fmt->fmt.pix_mp.pixelformat != pixel || fmt->fmt.pix_mp.num_planes != 1 ||
        (stride && fmt->fmt.pix_mp.plane_fmt[0].bytesperline != stride) ||
        (convert && (fmt->fmt.pix_mp.colorspace != c->output_colorspace ||
                     fmt->fmt.pix_mp.ycbcr_enc != c->output_ycbcr_enc ||
                     fmt->fmt.pix_mp.quantization != c->output_quantization))) return -ENOTSUP;
    return 0;
}

int onekvm_v4l2_transform_create(const char *device,
    const struct onekvm_v4l2_transform_config *c, struct onekvm_v4l2_transform **out) {
    if (!out) return -EINVAL;
    *out = NULL;
    if (!device || !c || !c->width || !c->height || !c->stride ||
        !c->crop_width || !c->crop_height || !c->output_width || !c->output_height ||
        (uint64_t)c->left + c->crop_width > c->width ||
        (uint64_t)c->top + c->crop_height > c->height) return -EINVAL;
    struct onekvm_v4l2_transform *t = calloc(1, sizeof(*t));
    if (!t) return -ENOMEM;
    t->fd = -1;
    for (unsigned i = 0; i < SOURCE_SLOTS; ++i) t->source[i].fd = -1;
    t->config = *c;
    t->fd = open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int ret = t->fd < 0 ? -errno : 0;
    if (ret) goto fail;
    struct v4l2_capability cap = {0};
    ret = xioctl(t->fd, VIDIOC_QUERYCAP, &cap);
    if (ret) goto fail;
    uint32_t caps = cap.capabilities & V4L2_CAP_DEVICE_CAPS ? cap.device_caps : cap.capabilities;
    if (!(caps & V4L2_CAP_VIDEO_M2M_MPLANE) || !(caps & V4L2_CAP_STREAMING)) { ret = -ENOTSUP; goto fail; }
    struct v4l2_format fmt;
    ret = format(t->fd, OUTPUT, c->width, c->height, c->pixel_format, c->stride, c, &fmt);
    if (ret) goto fail;
    t->source_size = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    struct v4l2_selection selection = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .target = V4L2_SEL_TGT_CROP,
        .r = { c->left, c->top, c->crop_width, c->crop_height } };
    ret = xioctl(t->fd, VIDIOC_S_SELECTION, &selection);
    if (ret || selection.r.left != (int)c->left || selection.r.top != (int)c->top ||
        selection.r.width != c->crop_width || selection.r.height != c->crop_height) {
        ret = ret ? ret : -ENOTSUP; goto fail;
    }
    ret = format(t->fd, CAPTURE, c->output_width, c->output_height,
                 c->output_pixel_format ? c->output_pixel_format : V4L2_PIX_FMT_RGB565, 0, c, &fmt);
    if (ret) goto fail;
    t->stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    t->size = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    if (t->stride < (uint64_t)c->output_width * 2 || t->size < (uint64_t)t->stride * c->output_height) {
        ret = -EPROTO; goto fail;
    }
    struct v4l2_requestbuffers req = { .type = OUTPUT, .memory = V4L2_MEMORY_DMABUF, .count = SOURCE_SLOTS };
    ret = xioctl(t->fd, VIDIOC_REQBUFS, &req);
    if (ret) goto fail;
    t->slots = req.count < SOURCE_SLOTS ? req.count : SOURCE_SLOTS;
    if (!t->slots) { ret = -ENOMEM; goto fail; }
    req = (struct v4l2_requestbuffers){ .type = CAPTURE, .memory = V4L2_MEMORY_MMAP,
        .count = 1, .flags = c->output_pixel_format == V4L2_PIX_FMT_YUYV ?
            0 : V4L2_MEMORY_FLAG_NON_COHERENT };
    /* YUYV output is consumed by hardware (e.g. VC8000E), which needs one
     * physically contiguous buffer; RGB output is read by the CPU, so it is
     * cacheable. */
    ret = xioctl(t->fd, VIDIOC_REQBUFS, &req);
    if (ret == -EINVAL) { req.flags = 0; ret = xioctl(t->fd, VIDIOC_REQBUFS, &req); }
    if (ret) goto fail;
    if (!req.count) { ret = -ENOMEM; goto fail; }
    struct v4l2_plane plane = {0};
    struct v4l2_buffer buf = { .type = CAPTURE, .memory = V4L2_MEMORY_MMAP,
        .length = 1, .m.planes = &plane };
    ret = xioctl(t->fd, VIDIOC_QUERYBUF, &buf);
    if (ret) goto fail;
    if (plane.length < t->size) { ret = -EPROTO; goto fail; }
    t->size = plane.length;
    t->pixels = mmap(NULL, t->size, PROT_READ, MAP_SHARED, t->fd, plane.m.mem_offset);
    if (t->pixels == MAP_FAILED) { t->pixels = NULL; ret = -errno; goto fail; }
    enum v4l2_buf_type type = OUTPUT;
    ret = xioctl(t->fd, VIDIOC_STREAMON, &type);
    if (ret) goto fail;
    type = CAPTURE;
    ret = xioctl(t->fd, VIDIOC_STREAMON, &type);
    if (ret) goto fail;
    *out = t;
    return 0;
fail:
    onekvm_v4l2_transform_destroy(t);
    return ret;
}

int onekvm_v4l2_transform_matches(const struct onekvm_v4l2_transform *t,
    const struct onekvm_v4l2_transform_config *c) {
    return t && c && !t->failed && !memcmp(&t->config, c, sizeof(*c));
}

int onekvm_v4l2_transform_submit(struct onekvm_v4l2_transform *t, int fd, uint32_t offset) {
    if (!t || fd < 0 || (uint64_t)offset + t->source_size > UINT32_MAX) return -EINVAL;
    if (t->failed) return t->failed;
    if (t->held || t->pending) return -EBUSY;
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (st.st_size < 0 || (uint64_t)st.st_size < (uint64_t)offset + t->source_size ||
        (uint64_t)st.st_size > UINT32_MAX) return -EINVAL;
    unsigned index;
    for (index = 0; index < t->slots; ++index)
        if (t->source[index].fd >= 0 && t->source[index].ino == st.st_ino &&
            t->source[index].dev == st.st_dev) break;
    if (index == t->slots) {
        index = t->next_slot++ % t->slots;
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (copy < 0) return -errno;
        if (t->source[index].fd >= 0) close(t->source[index].fd);
        t->source[index] = (struct source_slot){ copy, st.st_dev, st.st_ino };
    }
    struct v4l2_plane plane = {0};
    struct v4l2_buffer buf = { .type = CAPTURE, .memory = V4L2_MEMORY_MMAP,
        .length = 1, .m.planes = &plane };
    int ret = xioctl(t->fd, VIDIOC_QBUF, &buf);
    if (ret) return t->failed = ret;
    plane = (struct v4l2_plane){ .m.fd = t->source[index].fd,
        .length = st.st_size, .bytesused = offset + t->source_size, .data_offset = offset };
    buf = (struct v4l2_buffer){ .type = OUTPUT, .memory = V4L2_MEMORY_DMABUF,
        .index = index, .length = 1, .m.planes = &plane, .field = V4L2_FIELD_NONE };
    ret = xioctl(t->fd, VIDIOC_QBUF, &buf);
    if (ret) return t->failed = ret;
    t->pending = 1;
    t->active_slot = index;
    return 0;
}

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

int onekvm_v4l2_transform_receive(struct onekvm_v4l2_transform *t,
    struct onekvm_v4l2_transform_frame *frame, uint32_t timeout) {
    if (!t || !frame || timeout > 1000) return -EINVAL;
    if (t->failed) return t->failed;
    if (t->held) return -EBUSY;
    if (!t->pending) return -EAGAIN;
    int64_t deadline = monotonic_ms() + timeout;
    struct v4l2_plane plane;
    struct v4l2_buffer buf;
    int ret;
    for (;;) {
        plane = (struct v4l2_plane){0};
        buf = (struct v4l2_buffer){ .type = CAPTURE, .memory = V4L2_MEMORY_MMAP,
            .length = 1, .m.planes = &plane };
        ret = xioctl(t->fd, VIDIOC_DQBUF, &buf);
        if (ret != -EAGAIN) break;
        int64_t remaining = deadline - monotonic_ms();
        if (!timeout || remaining <= 0) return -EAGAIN;
        struct pollfd pfd = { .fd = t->fd, .events = POLLIN | POLLERR };
        int ready = poll(&pfd, 1, remaining);
        if (!ready) return -EAGAIN;
        if (ready < 0 && errno != EINTR) return t->failed = -errno;
        if (ready > 0 && pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return t->failed = -EIO;
    }
    if (ret) return t->failed = ret;
    unsigned flags = buf.flags;
    plane = (struct v4l2_plane){0};
    buf = (struct v4l2_buffer){ .type = OUTPUT, .memory = V4L2_MEMORY_DMABUF,
        .length = 1, .m.planes = &plane };
    ret = xioctl(t->fd, VIDIOC_DQBUF, &buf);
    if (ret) return t->failed = ret;
    t->pending = 0;
    if ((flags | buf.flags) & V4L2_BUF_FLAG_ERROR || buf.index != t->active_slot)
        return t->failed = -EIO;
    t->held = 1;
    *frame = (struct onekvm_v4l2_transform_frame){ t->pixels,
        t->config.output_width, t->config.output_height, t->stride, t->size };
    return 0;
}

void onekvm_v4l2_transform_release(struct onekvm_v4l2_transform *t) {
    if (t) t->held = 0;
}

int onekvm_v4l2_transform_export_output(struct onekvm_v4l2_transform *t, int *fd) {
    if (!t || !fd) return -EINVAL;
    if (t->failed) return t->failed;
    struct v4l2_exportbuffer exp = { .type = CAPTURE, .index = 0,
        .flags = O_RDONLY | O_CLOEXEC };
    int ret = xioctl(t->fd, VIDIOC_EXPBUF, &exp);
    if (ret) return ret;
    *fd = exp.fd;
    return 0;
}
