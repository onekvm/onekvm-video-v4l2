/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "v4l2_m2m_encoder.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define M2M_BUFFER_COUNT 2
#define M2M_MAX_PACKET (1024 * 1024)

struct m2m_slot {
    void *start;
    size_t length;
};

struct m2m_encoder {
    int kind;
    int fd;
    char device[64];
    struct onekvm_video_encoder_config_v1 config;
    int width;
    int height;
    uint32_t pixel_format;
    bool opened;
    bool force_keyframe;
    unsigned n_out;
    unsigned n_cap;
    struct m2m_slot out[M2M_BUFFER_COUNT];
    struct m2m_slot cap[M2M_BUFFER_COUNT];
    uint8_t *packet;
    size_t packet_capacity;
};

static int xioctl(int fd, unsigned long request, void *arg)
{
    int result;
    do {
        result = ioctl(fd, request, arg);
    } while (result == -1 && errno == EINTR);
    return result;
}

static bool enum_has(int fd, enum v4l2_buf_type type, uint32_t fourcc)
{
    struct v4l2_fmtdesc desc;

    memset(&desc, 0, sizeof(desc));
    desc.type = type;
    for (desc.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &desc) == 0; desc.index++) {
        if (desc.pixelformat == fourcc) {
            return true;
        }
    }
    return false;
}

static bool is_single_planar_m2m_h264(int fd)
{
    struct v4l2_capability cap;
    uint32_t caps;

    memset(&cap, 0, sizeof(cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        return false;
    }
    caps = cap.capabilities;
    if (caps & V4L2_CAP_DEVICE_CAPS) {
        caps = cap.device_caps;
    }
    if (caps & V4L2_CAP_VIDEO_M2M_MPLANE) {
        if (!(caps & V4L2_CAP_VIDEO_M2M)) {
            return false;
        }
    }
    if (!(caps & V4L2_CAP_VIDEO_M2M)) {
        if (!((caps & V4L2_CAP_VIDEO_CAPTURE) && (caps & V4L2_CAP_VIDEO_OUTPUT) &&
              (caps & V4L2_CAP_STREAMING))) {
            return false;
        }
    }
    if (!enum_has(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, V4L2_PIX_FMT_H264)) {
        return false;
    }
    return enum_has(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_PIX_FMT_NV12) ||
           enum_has(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, V4L2_PIX_FMT_YUV420);
}

static bool find_m2m_device(char *path, size_t path_size)
{
    unsigned i;

    for (i = 0; i < 64; i++) {
        int fd;
        int n = snprintf(path, path_size, "/dev/video%u", i);
        if (n < 0 || (size_t)n >= path_size) {
            return false;
        }
        fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            continue;
        }
        if (is_single_planar_m2m_h264(fd)) {
            close(fd);
            return true;
        }
        close(fd);
    }
    return false;
}

static uint32_t fourcc_for_pixel(uint32_t pixel_format)
{
    if (pixel_format == ONEKVM_VIDEO_PIXEL_NV12) {
        return V4L2_PIX_FMT_NV12;
    }
    if (pixel_format == ONEKVM_VIDEO_PIXEL_YUV420P) {
        return V4L2_PIX_FMT_YUV420;
    }
    return 0;
}

static void unmap_slots(struct m2m_slot *slots, unsigned count)
{
    unsigned i;
    for (i = 0; i < count; i++) {
        if (slots[i].start != NULL && slots[i].start != MAP_FAILED) {
            munmap(slots[i].start, slots[i].length);
        }
        slots[i].start = NULL;
        slots[i].length = 0;
    }
}

static void close_session(struct m2m_encoder *encoder)
{
    enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    struct v4l2_requestbuffers req;

    if (encoder->fd < 0) {
        encoder->opened = false;
        return;
    }
    xioctl(encoder->fd, VIDIOC_STREAMOFF, &out_type);
    xioctl(encoder->fd, VIDIOC_STREAMOFF, &cap_type);
    unmap_slots(encoder->out, encoder->n_out);
    unmap_slots(encoder->cap, encoder->n_cap);
    encoder->n_out = 0;
    encoder->n_cap = 0;
    memset(&req, 0, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    req.memory = V4L2_MEMORY_MMAP;
    xioctl(encoder->fd, VIDIOC_REQBUFS, &req);
    memset(&req, 0, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    xioctl(encoder->fd, VIDIOC_REQBUFS, &req);
    close(encoder->fd);
    encoder->fd = -1;
    encoder->opened = false;
    encoder->width = 0;
    encoder->height = 0;
}

static int32_t map_queue(int fd, enum v4l2_buf_type type, struct m2m_slot *slots,
                         unsigned *count, bool queue_now, char *error, uint32_t error_capacity)
{
    struct v4l2_requestbuffers req;
    unsigned i;

    memset(&req, 0, sizeof(req));
    req.count = M2M_BUFFER_COUNT;
    req.type = type;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
        onekvm_set_error(error, error_capacity, "M2M VIDIOC_REQBUFS: %s", strerror(errno));
        return -1;
    }
    if (req.count > M2M_BUFFER_COUNT) {
        req.count = M2M_BUFFER_COUNT;
    }
    for (i = 0; i < req.count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
            onekvm_set_error(error, error_capacity, "M2M VIDIOC_QUERYBUF: %s", strerror(errno));
            return -1;
        }
        slots[i].length = buf.length;
        slots[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                              buf.m.offset);
        if (slots[i].start == MAP_FAILED) {
            slots[i].start = NULL;
            onekvm_set_error(error, error_capacity, "M2M mmap: %s", strerror(errno));
            return -1;
        }
        *count = i + 1;
        if (queue_now && xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
            onekvm_set_error(error, error_capacity, "M2M VIDIOC_QBUF: %s", strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int32_t open_session(struct m2m_encoder *encoder, int width, int height,
                            uint32_t pixel_format, char *error, uint32_t error_capacity)
{
    struct v4l2_format fmt;
    struct v4l2_control ctrl;
    enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    uint32_t fourcc = fourcc_for_pixel(pixel_format);
    int bitrate;
    int fps;

    if (fourcc == 0 || onekvm_yuv420_size(width, height) == 0) {
        onekvm_set_error(error, error_capacity, "M2M encoder rejected %dx%d fmt %u", width, height,
                         pixel_format);
        return -1;
    }
    close_session(encoder);
    encoder->fd = open(encoder->device, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (encoder->fd < 0) {
        onekvm_set_error(error, error_capacity, "open %s: %s", encoder->device, strerror(errno));
        return -1;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    fmt.fmt.pix.width = (uint32_t)width;
    fmt.fmt.pix.height = (uint32_t)height;
    fmt.fmt.pix.pixelformat = fourcc;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    fmt.fmt.pix.sizeimage = (uint32_t)onekvm_yuv420_size(width, height);
    if (xioctl(encoder->fd, VIDIOC_S_FMT, &fmt) < 0) {
        onekvm_set_error(error, error_capacity, "M2M output S_FMT: %s", strerror(errno));
        close_session(encoder);
        return -1;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = (uint32_t)width;
    fmt.fmt.pix.height = (uint32_t)height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
    fmt.fmt.pix.sizeimage = M2M_MAX_PACKET;
    if (xioctl(encoder->fd, VIDIOC_S_FMT, &fmt) < 0) {
        onekvm_set_error(error, error_capacity, "M2M capture S_FMT: %s", strerror(errno));
        close_session(encoder);
        return -1;
    }

    fps = encoder->config.fps > 0 ? encoder->config.fps : 30;
    bitrate = encoder->config.bitrate_kbps > 0
                  ? encoder->config.bitrate_kbps
                  : onekvm_bitrate_kbps(width, height, encoder->config.quality_factor);
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = V4L2_CID_MPEG_VIDEO_BITRATE;
    ctrl.value = bitrate * 1000;
    xioctl(encoder->fd, VIDIOC_S_CTRL, &ctrl);
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = V4L2_CID_MPEG_VIDEO_GOP_SIZE;
    ctrl.value = onekvm_auto_gop(encoder->config.gop, fps);
    xioctl(encoder->fd, VIDIOC_S_CTRL, &ctrl);

    if (map_queue(encoder->fd, V4L2_BUF_TYPE_VIDEO_OUTPUT, encoder->out, &encoder->n_out, false,
                  error, error_capacity) != 0 ||
        map_queue(encoder->fd, V4L2_BUF_TYPE_VIDEO_CAPTURE, encoder->cap, &encoder->n_cap, true,
                  error, error_capacity) != 0) {
        close_session(encoder);
        return -1;
    }
    if (xioctl(encoder->fd, VIDIOC_STREAMON, &out_type) < 0 ||
        xioctl(encoder->fd, VIDIOC_STREAMON, &cap_type) < 0) {
        onekvm_set_error(error, error_capacity, "M2M STREAMON: %s", strerror(errno));
        close_session(encoder);
        return -1;
    }
    encoder->width = width;
    encoder->height = height;
    encoder->pixel_format = pixel_format;
    encoder->opened = true;
    return 0;
}

int32_t m2m_encoder_create(const struct onekvm_video_encoder_config_v1 *config,
                           void **encoder, char *error, uint32_t error_capacity)
{
    struct m2m_encoder *impl;
    char path[64];

    if (encoder != NULL) {
        *encoder = NULL;
    }
    if (config == NULL || encoder == NULL || config->struct_size < sizeof(*config)) {
        onekvm_set_error(error, error_capacity, "invalid M2M encoder config");
        return -1;
    }
    if (!onekvm_codec_supported(config->codec)) {
        onekvm_set_error(error, error_capacity, "v4l2 encoder supports AUTO and H264 only");
        return -1;
    }
    if (!find_m2m_device(path, sizeof(path))) {
        onekvm_set_error(error, error_capacity, "no V4L2 M2M H.264 encoder found");
        return -1;
    }
    impl = calloc(1, sizeof(*impl));
    if (impl == NULL) {
        onekvm_set_error(error, error_capacity, "allocate M2M encoder: out of memory");
        return -1;
    }
    impl->kind = ONEKVM_ENCODER_KIND_M2M;
    impl->fd = -1;
    impl->config = *config;
    impl->config.codec = onekvm_resolved_codec(config->codec);
    memcpy(impl->device, path, strlen(path) + 1);
    *encoder = impl;
    return 0;
}

int32_t m2m_encoder_reset(void *opaque, const struct onekvm_video_encoder_config_v1 *config,
                          char *error, uint32_t error_capacity)
{
    struct m2m_encoder *encoder = opaque;
    int width;
    int height;
    uint32_t pixel_format;

    if (encoder == NULL || config == NULL || config->struct_size < sizeof(*config)) {
        onekvm_set_error(error, error_capacity, "invalid M2M encoder reset");
        return -1;
    }
    if (!onekvm_codec_supported(config->codec)) {
        onekvm_set_error(error, error_capacity, "v4l2 encoder supports AUTO and H264 only");
        return -1;
    }
    encoder->config = *config;
    encoder->config.codec = onekvm_resolved_codec(config->codec);
    width = encoder->width;
    height = encoder->height;
    pixel_format = encoder->pixel_format;
    close_session(encoder);
    if (width > 0 && height > 0 && pixel_format != ONEKVM_VIDEO_PIXEL_UNKNOWN) {
        return open_session(encoder, width, height, pixel_format, error, error_capacity);
    }
    return 0;
}

int32_t m2m_encoder_encode(void *opaque, const struct onekvm_video_frame_v1 *frame,
                           struct onekvm_video_packet_v1 *packet,
                           char *error, uint32_t error_capacity)
{
    struct m2m_encoder *encoder = opaque;
    struct v4l2_buffer out_buf;
    struct v4l2_buffer cap_buf;
    struct pollfd pfd;
    struct v4l2_control ctrl;
    size_t need;
    int ready;

    if (encoder == NULL || frame == NULL || packet == NULL ||
        frame->struct_size < sizeof(*frame) || packet->struct_size < sizeof(*packet)) {
        onekvm_set_error(error, error_capacity, "invalid M2M encode arguments");
        return -1;
    }
    if (frame->data == NULL || frame->data_size == 0) {
        packet->data = NULL;
        packet->data_size = 0;
        packet->codec = ONEKVM_VIDEO_CODEC_H264;
        packet->key_frame = 0;
        packet->pts_ns = frame->pts_ns;
        return 0;
    }
    need = onekvm_yuv420_size(frame->width, frame->height);
    if (need == 0 || frame->data_size < need) {
        onekvm_set_error(error, error_capacity, "M2M frame is not packed YUV420");
        return -1;
    }
    if (!encoder->opened || encoder->width != frame->width || encoder->height != frame->height ||
        encoder->pixel_format != frame->pixel_format) {
        if (open_session(encoder, frame->width, frame->height, frame->pixel_format, error,
                         error_capacity) != 0) {
            return -1;
        }
    }
    if (encoder->force_keyframe) {
        memset(&ctrl, 0, sizeof(ctrl));
        ctrl.id = V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME;
        ctrl.value = 1;
        xioctl(encoder->fd, VIDIOC_S_CTRL, &ctrl);
        encoder->force_keyframe = false;
    }

    memset(&out_buf, 0, sizeof(out_buf));
    out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    out_buf.memory = V4L2_MEMORY_MMAP;
    out_buf.index = 0;
    if (need > encoder->out[0].length) {
        onekvm_set_error(error, error_capacity, "M2M output buffer is too small");
        return -1;
    }
    memcpy(encoder->out[0].start, frame->data, need);
    out_buf.bytesused = (uint32_t)need;
    if (xioctl(encoder->fd, VIDIOC_QBUF, &out_buf) < 0) {
        onekvm_set_error(error, error_capacity, "M2M output QBUF: %s", strerror(errno));
        return -1;
    }

    pfd.fd = encoder->fd;
    pfd.events = POLLIN;
    do {
        ready = poll(&pfd, 1, 2000);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0) {
        onekvm_set_error(error, error_capacity, "M2M encoder timed out");
        return -1;
    }

    memset(&cap_buf, 0, sizeof(cap_buf));
    cap_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    cap_buf.memory = V4L2_MEMORY_MMAP;
    if (xioctl(encoder->fd, VIDIOC_DQBUF, &cap_buf) < 0 || cap_buf.index >= encoder->n_cap) {
        onekvm_set_error(error, error_capacity, "M2M capture DQBUF: %s", strerror(errno));
        return -1;
    }
    if (encoder->packet_capacity < cap_buf.bytesused) {
        uint8_t *packet_buf = realloc(encoder->packet, cap_buf.bytesused);
        if (packet_buf == NULL) {
            xioctl(encoder->fd, VIDIOC_QBUF, &cap_buf);
            onekvm_set_error(error, error_capacity, "allocate M2M packet: out of memory");
            return -1;
        }
        encoder->packet = packet_buf;
        encoder->packet_capacity = cap_buf.bytesused;
    }
    memcpy(encoder->packet, encoder->cap[cap_buf.index].start, cap_buf.bytesused);
    packet->data = encoder->packet;
    packet->data_size = cap_buf.bytesused;
    packet->codec = ONEKVM_VIDEO_CODEC_H264;
    packet->key_frame = (cap_buf.flags & V4L2_BUF_FLAG_KEYFRAME) ? 1u : 0u;
    packet->pts_ns = frame->pts_ns;
    xioctl(encoder->fd, VIDIOC_QBUF, &cap_buf);

    memset(&out_buf, 0, sizeof(out_buf));
    out_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    out_buf.memory = V4L2_MEMORY_MMAP;
    xioctl(encoder->fd, VIDIOC_DQBUF, &out_buf);
    return 0;
}

int32_t m2m_encoder_set_quality(void *opaque, double quality_factor,
                                char *error, uint32_t error_capacity)
{
    struct m2m_encoder *encoder = opaque;
    struct v4l2_control ctrl;
    int bitrate;

    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    encoder->config.quality_factor = quality_factor;
    if (!encoder->opened) {
        return 0;
    }
    bitrate = onekvm_bitrate_kbps(encoder->width, encoder->height, quality_factor);
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = V4L2_CID_MPEG_VIDEO_BITRATE;
    ctrl.value = bitrate * 1000;
    if (xioctl(encoder->fd, VIDIOC_S_CTRL, &ctrl) < 0) {
        onekvm_set_error(error, error_capacity, "M2M bitrate control: %s", strerror(errno));
        return -1;
    }
    return 0;
}

int32_t m2m_encoder_request_keyframe(void *opaque, char *error, uint32_t error_capacity)
{
    struct m2m_encoder *encoder = opaque;
    if (encoder == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    encoder->force_keyframe = true;
    return 0;
}

uint32_t m2m_encoder_codec(void *opaque)
{
    struct m2m_encoder *encoder = opaque;
    return encoder ? encoder->config.codec : ONEKVM_VIDEO_CODEC_H264;
}

void m2m_encoder_destroy(void *opaque)
{
    struct m2m_encoder *encoder = opaque;
    if (encoder == NULL) {
        return;
    }
    close_session(encoder);
    free(encoder->packet);
    free(encoder);
}
