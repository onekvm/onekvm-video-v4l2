/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "v4l2_source.h"
#include "internal.h"

#include <errno.h>
#include <stddef.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define V4L2_BUFFER_COUNT 4

struct v4l2_slot {
    void *start;
    size_t length;
    uint8_t *packed;
    size_t packed_size;
    bool outstanding;
};

struct v4l2_source {
    pthread_mutex_t mutex;
    int fd;
    int interrupt_fd;
    char device[256];
    int32_t width;
    int32_t height;
    int32_t fps;
    uint32_t pixel_format;
    uint32_t bytesperline;
    unsigned n_buffers;
    bool streaming;
    bool packed_layout;
    struct v4l2_slot buffers[V4L2_BUFFER_COUNT];
};

static int xioctl(int fd, unsigned long request, void *arg)
{
    int result;
    do {
        result = ioctl(fd, request, arg);
    } while (result == -1 && errno == EINTR);
    return result;
}

static uint64_t monotonic_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *device_path(const struct onekvm_video_source_config_v1 *config)
{
    if (config->device == NULL || config->device[0] == '\0') {
        return ONEKVM_V4L2_DEFAULT_DEVICE;
    }
    return config->device;
}

static void unmap_buffers(struct v4l2_source *source)
{
    unsigned i;

    for (i = 0; i < V4L2_BUFFER_COUNT; i++) {
        if (source->buffers[i].start != NULL && source->buffers[i].start != MAP_FAILED) {
            munmap(source->buffers[i].start, source->buffers[i].length);
        }
        free(source->buffers[i].packed);
        source->buffers[i].start = NULL;
        source->buffers[i].length = 0;
        source->buffers[i].packed = NULL;
        source->buffers[i].packed_size = 0;
        source->buffers[i].outstanding = false;
    }
    source->n_buffers = 0;
}

static void stop_capture(struct v4l2_source *source)
{
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    struct v4l2_requestbuffers req;

    if (source->fd < 0) {
        return;
    }
    if (source->streaming) {
        xioctl(source->fd, VIDIOC_STREAMOFF, &type);
        source->streaming = false;
    }
    unmap_buffers(source);
    memset(&req, 0, sizeof(req));
    req.count = 0;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    xioctl(source->fd, VIDIOC_REQBUFS, &req);
    close(source->fd);
    source->fd = -1;
}

static bool format_available(int fd, uint32_t fourcc)
{
    struct v4l2_fmtdesc desc;

    memset(&desc, 0, sizeof(desc));
    desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (desc.index = 0; xioctl(fd, VIDIOC_ENUM_FMT, &desc) == 0; desc.index++) {
        if (desc.pixelformat == fourcc) {
            return true;
        }
    }
    return false;
}

static uint32_t choose_fourcc(int fd)
{
    bool have_enum = false;
    struct v4l2_fmtdesc desc;

    memset(&desc, 0, sizeof(desc));
    desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_ENUM_FMT, &desc) == 0) {
        have_enum = true;
    }
    if (!have_enum) {
        return V4L2_PIX_FMT_NV12;
    }
    if (format_available(fd, V4L2_PIX_FMT_NV12)) {
        return V4L2_PIX_FMT_NV12;
    }
    if (format_available(fd, V4L2_PIX_FMT_YUV420)) {
        return V4L2_PIX_FMT_YUV420;
    }
    return 0;
}

static uint32_t fourcc_to_pixel(uint32_t fourcc)
{
    if (fourcc == V4L2_PIX_FMT_NV12) {
        return ONEKVM_VIDEO_PIXEL_NV12;
    }
    if (fourcc == V4L2_PIX_FMT_YUV420) {
        return ONEKVM_VIDEO_PIXEL_YUV420P;
    }
    return ONEKVM_VIDEO_PIXEL_UNKNOWN;
}

static bool pack_frame(struct v4l2_source *source, struct v4l2_slot *slot, size_t bytesused)
{
    size_t need = onekvm_yuv420_size(source->width, source->height);
    const uint8_t *src;
    uint8_t *dst;
    int y;
    uint32_t bpl = source->bytesperline;
    int width = source->width;
    int height = source->height;

    if (need == 0 || slot->start == NULL) {
        return false;
    }
    if (slot->packed == NULL || slot->packed_size < need) {
        uint8_t *copy = realloc(slot->packed, need);
        if (copy == NULL) {
            return false;
        }
        slot->packed = copy;
        slot->packed_size = need;
    }
    src = slot->start;
    dst = slot->packed;
    if (bytesused < (size_t)bpl * (size_t)height) {
        return false;
    }
    if (source->pixel_format == ONEKVM_VIDEO_PIXEL_NV12) {
        for (y = 0; y < height; y++) {
            memcpy(dst + (size_t)y * (size_t)width, src + (size_t)y * bpl, (size_t)width);
        }
        src += (size_t)bpl * (size_t)height;
        dst += (size_t)width * (size_t)height;
        for (y = 0; y < height / 2; y++) {
            memcpy(dst + (size_t)y * (size_t)width, src + (size_t)y * bpl, (size_t)width);
        }
        return true;
    }
    for (y = 0; y < height; y++) {
        memcpy(dst + (size_t)y * (size_t)width, src + (size_t)y * bpl, (size_t)width);
    }
    src += (size_t)bpl * (size_t)height;
    dst += (size_t)width * (size_t)height;
    for (y = 0; y < height / 2; y++) {
        memcpy(dst + (size_t)y * (size_t)(width / 2), src + (size_t)y * (bpl / 2),
               (size_t)(width / 2));
    }
    src += (size_t)(bpl / 2) * (size_t)(height / 2);
    dst += (size_t)(width / 2) * (size_t)(height / 2);
    for (y = 0; y < height / 2; y++) {
        memcpy(dst + (size_t)y * (size_t)(width / 2), src + (size_t)y * (bpl / 2),
               (size_t)(width / 2));
    }
    return true;
}

static int32_t start_capture(struct v4l2_source *source,
                             const struct onekvm_video_source_config_v1 *config,
                             char *error, uint32_t error_capacity)
{
    const char *path = device_path(config);
    struct v4l2_capability cap;
    struct v4l2_format fmt;
    struct v4l2_requestbuffers req;
    struct v4l2_streamparm parm;
    uint32_t caps;
    uint32_t fourcc;
    int32_t width = 0;
    int32_t height = 0;
    unsigned i;
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    if (strlen(path) >= sizeof(source->device)) {
        onekvm_set_error(error, error_capacity, "device path is too long");
        return -1;
    }
    memcpy(source->device, path, strlen(path) + 1);

    source->fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (source->fd < 0) {
        onekvm_set_error(error, error_capacity, "open %s: %s", path, strerror(errno));
        return -1;
    }

    memset(&cap, 0, sizeof(cap));
    if (xioctl(source->fd, VIDIOC_QUERYCAP, &cap) < 0) {
        onekvm_set_error(error, error_capacity, "VIDIOC_QUERYCAP on %s: %s", path, strerror(errno));
        stop_capture(source);
        return -1;
    }
    caps = cap.capabilities;
    if (caps & V4L2_CAP_DEVICE_CAPS) {
        caps = cap.device_caps;
    }
    if (!(caps & V4L2_CAP_VIDEO_CAPTURE)) {
        onekvm_set_error(error, error_capacity, "%s is not a V4L2 capture device", path);
        stop_capture(source);
        return -1;
    }
    if (!(caps & V4L2_CAP_STREAMING)) {
        onekvm_set_error(error, error_capacity, "%s does not support streaming I/O", path);
        stop_capture(source);
        return -1;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(source->fd, VIDIOC_G_FMT, &fmt) < 0) {
        onekvm_set_error(error, error_capacity, "VIDIOC_G_FMT on %s: %s", path, strerror(errno));
        stop_capture(source);
        return -1;
    }

    fourcc = choose_fourcc(source->fd);
    if (fourcc == 0) {
        onekvm_set_error(error, error_capacity,
                         "%s does not advertise NV12 or YUV420P capture", path);
        stop_capture(source);
        return -1;
    }

    if (onekvm_map_resolution(config->resolution, &width, &height)) {
        fmt.fmt.pix.width = (uint32_t)width;
        fmt.fmt.pix.height = (uint32_t)height;
    }
    fmt.fmt.pix.pixelformat = fourcc;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (xioctl(source->fd, VIDIOC_S_FMT, &fmt) < 0) {
        onekvm_set_error(error, error_capacity, "VIDIOC_S_FMT on %s: %s", path, strerror(errno));
        stop_capture(source);
        return -1;
    }
    if (xioctl(source->fd, VIDIOC_G_FMT, &fmt) < 0) {
        onekvm_set_error(error, error_capacity, "VIDIOC_G_FMT on %s: %s", path, strerror(errno));
        stop_capture(source);
        return -1;
    }
    if (fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_NV12 &&
        fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_YUV420) {
        onekvm_set_error(error, error_capacity,
                         "%s selected pixel format %08x, need NV12 or YUV420P",
                         path, fmt.fmt.pix.pixelformat);
        stop_capture(source);
        return -1;
    }
    if (fmt.fmt.pix.width == 0 || fmt.fmt.pix.height == 0 ||
        (fmt.fmt.pix.width & 1u) || (fmt.fmt.pix.height & 1u)) {
        onekvm_set_error(error, error_capacity, "%s returned an unusable capture size %ux%u",
                         path, fmt.fmt.pix.width, fmt.fmt.pix.height);
        stop_capture(source);
        return -1;
    }

    if (config->fps > 0) {
        memset(&parm, 0, sizeof(parm));
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = (uint32_t)config->fps;
        xioctl(source->fd, VIDIOC_S_PARM, &parm);
        memset(&parm, 0, sizeof(parm));
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (xioctl(source->fd, VIDIOC_G_PARM, &parm) == 0 &&
            parm.parm.capture.timeperframe.numerator > 0) {
            source->fps = (int32_t)(parm.parm.capture.timeperframe.denominator /
                                    parm.parm.capture.timeperframe.numerator);
        } else {
            source->fps = config->fps;
        }
    } else {
        source->fps = 0;
    }

    source->width = (int32_t)fmt.fmt.pix.width;
    source->height = (int32_t)fmt.fmt.pix.height;
    source->bytesperline = fmt.fmt.pix.bytesperline;
    if (source->bytesperline == 0) {
        source->bytesperline = (uint32_t)source->width;
    }
    source->pixel_format = fourcc_to_pixel(fmt.fmt.pix.pixelformat);
    source->packed_layout = (source->bytesperline == (uint32_t)source->width);

    memset(&req, 0, sizeof(req));
    req.count = V4L2_BUFFER_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(source->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
        onekvm_set_error(error, error_capacity, "VIDIOC_REQBUFS on %s: %s", path,
                         req.count < 2 ? "not enough mmap buffers" : strerror(errno));
        stop_capture(source);
        return -1;
    }
    if (req.count > V4L2_BUFFER_COUNT) {
        req.count = V4L2_BUFFER_COUNT;
    }

    for (i = 0; i < req.count; i++) {
        struct v4l2_buffer buf;

        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(source->fd, VIDIOC_QUERYBUF, &buf) < 0) {
            onekvm_set_error(error, error_capacity, "VIDIOC_QUERYBUF %u on %s: %s", i, path,
                             strerror(errno));
            stop_capture(source);
            return -1;
        }
        source->buffers[i].length = buf.length;
        source->buffers[i].start = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                        source->fd, buf.m.offset);
        if (source->buffers[i].start == MAP_FAILED) {
            source->buffers[i].start = NULL;
            onekvm_set_error(error, error_capacity, "mmap buffer %u on %s: %s", i, path,
                             strerror(errno));
            stop_capture(source);
            return -1;
        }
        source->n_buffers = i + 1;
        if (xioctl(source->fd, VIDIOC_QBUF, &buf) < 0) {
            onekvm_set_error(error, error_capacity, "VIDIOC_QBUF %u on %s: %s", i, path,
                             strerror(errno));
            stop_capture(source);
            return -1;
        }
    }

    if (xioctl(source->fd, VIDIOC_STREAMON, &type) < 0) {
        onekvm_set_error(error, error_capacity, "VIDIOC_STREAMON on %s: %s", path, strerror(errno));
        stop_capture(source);
        return -1;
    }
    source->streaming = true;
    return 0;
}

static struct v4l2_source *alloc_source(char *error, uint32_t error_capacity)
{
    struct v4l2_source *source = calloc(1, sizeof(*source));
    if (source == NULL) {
        onekvm_set_error(error, error_capacity, "allocate V4L2 source: out of memory");
        return NULL;
    }
    source->fd = -1;
    source->interrupt_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (source->interrupt_fd < 0) {
        onekvm_set_error(error, error_capacity, "eventfd: %s", strerror(errno));
        free(source);
        return NULL;
    }
    if (pthread_mutex_init(&source->mutex, NULL) != 0) {
        onekvm_set_error(error, error_capacity, "pthread_mutex_init failed");
        close(source->interrupt_fd);
        free(source);
        return NULL;
    }
    return source;
}

int32_t v4l2_source_create(const struct onekvm_video_source_config_v1 *config,
                           void **source, char *error, uint32_t error_capacity)
{
    struct v4l2_source *impl;

    if (source != NULL) {
        *source = NULL;
    }
    if (config == NULL || source == NULL ||
        config->struct_size < sizeof(struct onekvm_video_source_config_v1)) {
        onekvm_set_error(error, error_capacity, "invalid video source config");
        return -1;
    }
    impl = alloc_source(error, error_capacity);
    if (impl == NULL) {
        return -1;
    }
    if (start_capture(impl, config, error, error_capacity) != 0) {
        pthread_mutex_destroy(&impl->mutex);
        close(impl->interrupt_fd);
        free(impl);
        return -1;
    }
    *source = impl;
    return 0;
}

int32_t v4l2_source_reset(void *opaque, const struct onekvm_video_source_config_v1 *config,
                          char *error, uint32_t error_capacity)
{
    struct v4l2_source *source = opaque;

    if (source == NULL || config == NULL ||
        config->struct_size < sizeof(struct onekvm_video_source_config_v1)) {
        onekvm_set_error(error, error_capacity, "invalid video source reset");
        return -1;
    }
    pthread_mutex_lock(&source->mutex);
    stop_capture(source);
    if (start_capture(source, config, error, error_capacity) != 0) {
        pthread_mutex_unlock(&source->mutex);
        return -1;
    }
    pthread_mutex_unlock(&source->mutex);
    return 0;
}

int32_t v4l2_source_read(void *opaque, struct onekvm_video_frame_v1 *frame,
                         char *error, uint32_t error_capacity)
{
    struct v4l2_source *source = opaque;
    struct pollfd fds[2];
    struct v4l2_buffer buf;
    struct v4l2_slot *slot;
    size_t logical;
    int ready;

    if (source == NULL || frame == NULL ||
        frame->struct_size < sizeof(struct onekvm_video_frame_v1)) {
        onekvm_set_error(error, error_capacity, "invalid video frame");
        return -1;
    }

    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || !source->streaming) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "V4L2 source is closed");
        return -1;
    }

    fds[0].fd = source->fd;
    fds[0].events = POLLIN;
    fds[1].fd = source->interrupt_fd;
    fds[1].events = POLLIN;
    pthread_mutex_unlock(&source->mutex);

    do {
        ready = poll(fds, 2, -1);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
        onekvm_set_error(error, error_capacity, "poll: %s", strerror(errno));
        return -1;
    }
    if (fds[1].revents & POLLIN) {
        uint64_t value = 0;
        (void)read(source->interrupt_fd, &value, sizeof(value));
        onekvm_set_error(error, error_capacity, "V4L2 read interrupted");
        return -1;
    }

    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || !source->streaming) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "V4L2 source is closed");
        return -1;
    }
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (xioctl(source->fd, VIDIOC_DQBUF, &buf) < 0) {
        int err = errno;
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "VIDIOC_DQBUF: %s", strerror(err));
        return -1;
    }
    if (buf.index >= source->n_buffers) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "VIDIOC_DQBUF returned invalid index %u", buf.index);
        return -1;
    }
    slot = &source->buffers[buf.index];
    logical = onekvm_yuv420_size(source->width, source->height);
    if (source->packed_layout) {
        frame->data = slot->start;
        frame->data_size = logical != 0 ? logical : buf.bytesused;
    } else if (!pack_frame(source, slot, buf.bytesused)) {
        xioctl(source->fd, VIDIOC_QBUF, &buf);
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "failed to pack padded V4L2 frame");
        return -1;
    } else {
        frame->data = slot->packed;
        frame->data_size = slot->packed_size;
    }
    slot->outstanding = true;
    frame->width = source->width;
    frame->height = source->height;
    frame->pixel_format = source->pixel_format;
    frame->token = (uint64_t)buf.index + 1u;
    if (buf.timestamp.tv_sec != 0 || buf.timestamp.tv_usec != 0) {
        frame->pts_ns = (uint64_t)buf.timestamp.tv_sec * 1000000000ull +
                        (uint64_t)buf.timestamp.tv_usec * 1000ull;
    } else {
        frame->pts_ns = monotonic_ns();
    }
    pthread_mutex_unlock(&source->mutex);
    return 0;
}

void v4l2_source_release(void *opaque, uint64_t token)
{
    struct v4l2_source *source = opaque;
    struct v4l2_buffer buf;
    unsigned index;

    if (source == NULL || token == 0) {
        return;
    }
    index = (unsigned)(token - 1u);
    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || index >= source->n_buffers || !source->buffers[index].outstanding) {
        pthread_mutex_unlock(&source->mutex);
        return;
    }
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    xioctl(source->fd, VIDIOC_QBUF, &buf);
    source->buffers[index].outstanding = false;
    pthread_mutex_unlock(&source->mutex);
}

int32_t v4l2_source_signal_present(void *opaque)
{
    struct v4l2_source *source = opaque;
    int32_t present;

    if (source == NULL) {
        return 0;
    }
    pthread_mutex_lock(&source->mutex);
    present = (source->fd >= 0 && source->streaming) ? 1 : 0;
    pthread_mutex_unlock(&source->mutex);
    return present;
}

void v4l2_source_interrupt(void *opaque)
{
    struct v4l2_source *source = opaque;
    uint64_t value = 1;

    if (source == NULL || source->interrupt_fd < 0) {
        return;
    }
    (void)write(source->interrupt_fd, &value, sizeof(value));
}

void v4l2_source_destroy(void *opaque)
{
    struct v4l2_source *source = opaque;

    if (source == NULL) {
        return;
    }
    v4l2_source_interrupt(source);
    pthread_mutex_lock(&source->mutex);
    stop_capture(source);
    pthread_mutex_unlock(&source->mutex);
    if (source->interrupt_fd >= 0) {
        close(source->interrupt_fd);
        source->interrupt_fd = -1;
    }
    pthread_mutex_destroy(&source->mutex);
    free(source);
}

int32_t v4l2_source_input_format(void *opaque, struct onekvm_video_format_v1 *format)
{
    struct v4l2_source *source = opaque;

    if (source == NULL || format == NULL ||
        format->struct_size < ONEKVM_VIDEO_FORMAT_V1_BASE_SIZE) {
        return -1;
    }
    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || source->width <= 0 || source->height <= 0) {
        pthread_mutex_unlock(&source->mutex);
        return -1;
    }
    format->width = source->width;
    format->height = source->height;
    format->fps = source->fps;
    format->pixel_format = source->pixel_format;
    if (format->struct_size >= offsetof(struct onekvm_video_format_v1, flags) +
            sizeof(format->flags))
        format->flags = 0;
    pthread_mutex_unlock(&source->mutex);
    return 0;
}

int32_t v4l2_source_capture_copy(void *opaque, uint32_t timeout_ms, uint8_t *yuv,
                                 size_t capacity, int32_t *width, int32_t *height,
                                 uint32_t *pixel_format, uint64_t *pts_ns, char *error,
                                 uint32_t error_capacity)
{
    struct v4l2_source *source = opaque;
    struct pollfd fds[2];
    struct v4l2_buffer buf;
    struct v4l2_slot *slot;
    size_t logical;
    unsigned i;
    int ready;
    const uint8_t *src;
    uint64_t pts;

    if (source == NULL || yuv == NULL || width == NULL || height == NULL ||
        pixel_format == NULL || pts_ns == NULL) {
        onekvm_set_error(error, error_capacity, "invalid snapshot capture request");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }

    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || !source->streaming) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "snapshot source is not initialized");
        return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    for (i = 0; i < source->n_buffers; i++) {
        if (source->buffers[i].outstanding) {
            pthread_mutex_unlock(&source->mutex);
            onekvm_set_error(error, error_capacity, "snapshot source frame is already borrowed");
            return ONEKVM_VIDEO_RESOURCE_BUSY;
        }
    }
    fds[0].fd = source->fd;
    fds[0].events = POLLIN;
    fds[1].fd = source->interrupt_fd;
    fds[1].events = POLLIN;
    pthread_mutex_unlock(&source->mutex);

    do {
        ready = poll(fds, 2, timeout_ms == 0 ? -1 : (int)timeout_ms);
    } while (ready < 0 && errno == EINTR);
    if (ready < 0) {
        onekvm_set_error(error, error_capacity, "snapshot poll: %s", strerror(errno));
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }
    if (ready == 0) {
        onekvm_set_error(error, error_capacity, "snapshot timed out");
        return ONEKVM_VIDEO_RESOURCE_TIMEOUT;
    }
    if (fds[1].revents & POLLIN) {
        uint64_t value = 0;
        (void)read(source->interrupt_fd, &value, sizeof(value));
        onekvm_set_error(error, error_capacity, "snapshot interrupted");
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }

    pthread_mutex_lock(&source->mutex);
    if (source->fd < 0 || !source->streaming) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "snapshot source is not initialized");
        return ONEKVM_VIDEO_RESOURCE_UNINITIALIZED;
    }
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (xioctl(source->fd, VIDIOC_DQBUF, &buf) < 0) {
        int err = errno;
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "snapshot DQBUF: %s", strerror(err));
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }
    if (buf.index >= source->n_buffers) {
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "snapshot DQBUF returned invalid index");
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    }
    slot = &source->buffers[buf.index];
    logical = onekvm_yuv420_size(source->width, source->height);
    if (logical == 0 || logical > capacity) {
        xioctl(source->fd, VIDIOC_QBUF, &buf);
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    if (source->packed_layout) {
        src = slot->start;
    } else if (!pack_frame(source, slot, buf.bytesused)) {
        xioctl(source->fd, VIDIOC_QBUF, &buf);
        pthread_mutex_unlock(&source->mutex);
        onekvm_set_error(error, error_capacity, "failed to pack snapshot frame");
        return ONEKVM_VIDEO_RESOURCE_INTERNAL;
    } else {
        src = slot->packed;
    }
    memcpy(yuv, src, logical);
    *width = source->width;
    *height = source->height;
    *pixel_format = source->pixel_format;
    if (buf.timestamp.tv_sec != 0 || buf.timestamp.tv_usec != 0) {
        pts = (uint64_t)buf.timestamp.tv_sec * 1000000000ull +
              (uint64_t)buf.timestamp.tv_usec * 1000ull;
    } else {
        pts = monotonic_ns();
    }
    *pts_ns = pts;
    xioctl(source->fd, VIDIOC_QBUF, &buf);
    pthread_mutex_unlock(&source->mutex);
    return ONEKVM_VIDEO_RESOURCE_OK;
}
