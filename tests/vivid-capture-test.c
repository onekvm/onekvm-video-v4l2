/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <onekvm/video_backend_v1.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long request, void *arg)
{
    int result;
    do {
        result = ioctl(fd, request, arg);
    } while (result == -1 && errno == EINTR);
    return result;
}

static int is_capture_node(const char *path)
{
    struct v4l2_capability cap;
    uint32_t caps;
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return 0;
    }
    memset(&cap, 0, sizeof(cap));
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
        close(fd);
        return 0;
    }
    caps = cap.capabilities;
    if (caps & V4L2_CAP_DEVICE_CAPS) {
        caps = cap.device_caps;
    }
    close(fd);
    return (caps & V4L2_CAP_VIDEO_CAPTURE) ? 1 : 0;
}

static int find_capture_device(char *path, size_t path_size)
{
    unsigned i;
    for (i = 0; i < 64; i++) {
        int n = snprintf(path, path_size, "/dev/video%u", i);
        if (n < 0 || (size_t)n >= path_size) {
            return 0;
        }
        if (is_capture_node(path)) {
            return 1;
        }
    }
    return 0;
}

static onekvm_video_backend_query_fn load_query(void *library)
{
    union {
        void *symbol;
        onekvm_video_backend_query_fn fn;
    } loaded;
    loaded.symbol = dlsym(library, ONEKVM_VIDEO_BACKEND_QUERY_SYMBOL);
    return loaded.fn;
}

int main(int argc, char **argv)
{
    char device[64];
    void *library;
    onekvm_video_backend_query_fn query;
    const void *raw_api = NULL;
    const struct onekvm_video_backend_v1 *api;
    struct onekvm_video_source_config_v1 source_config;
    struct onekvm_video_frame_v1 frame;
    void *source = NULL;
    char error[512];
    int32_t present;
    struct onekvm_video_format_v1 format;

    if (argc < 2) {
        fprintf(stderr, "usage: %s /path/to/v4l2.so\n", argv[0]);
        return 1;
    }
    if (!find_capture_device(device, sizeof(device))) {
        printf("SKIP\n");
        return 0;
    }

    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    query = load_query(library);
    if (query == NULL || query(ONEKVM_VIDEO_BACKEND_ABI_V1, &raw_api) != 0 || raw_api == NULL) {
        fprintf(stderr, "query: ABI v1 unavailable\n");
        return 1;
    }
    api = (const struct onekvm_video_backend_v1 *)raw_api;

    memset(&source_config, 0, sizeof(source_config));
    source_config.struct_size = sizeof(source_config);
    source_config.device = device;
    source_config.resolution = 0;
    source_config.fps = 0;
    memset(error, 0, sizeof(error));
    if (api->source_create(&source_config, &source, error, sizeof(error)) != 0 || source == NULL) {
        fprintf(stderr, "source_create(%s): %s\n", device, error[0] ? error : "failed");
        return 1;
    }

    present = api->source_signal_present ? api->source_signal_present(source) : 0;
    memset(&format, 0, sizeof(format));
    format.struct_size = sizeof(format);
    if (api->source_input_format != NULL && api->source_input_format(source, &format) != 0) {
        api->source_destroy(source);
        fprintf(stderr, "source_input_format failed\n");
        return 1;
    }

    memset(&frame, 0, sizeof(frame));
    frame.struct_size = sizeof(frame);
    memset(error, 0, sizeof(error));
    alarm(8);
    if (api->source_read(source, &frame, error, sizeof(error)) != 0) {
        api->source_destroy(source);
        fprintf(stderr, "source_read: %s\n", error[0] ? error : "failed");
        return 1;
    }
    alarm(0);
    if (frame.data == NULL || frame.data_size == 0 || frame.token == 0) {
        api->source_destroy(source);
        fprintf(stderr, "source_read returned an empty or untokened frame\n");
        return 1;
    }
    printf("vivid-capture-test: device=%s %dx%d bytes=%llu token=%llu signal=%d\n", device,
           frame.width, frame.height, (unsigned long long)frame.data_size,
           (unsigned long long)frame.token, present);
    api->source_release(source, frame.token);
    api->source_destroy(source);
    dlclose(library);
    return 0;
}
