/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <onekvm/video_backend_v1.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIDTH 64
#define HEIGHT 64

static int has_start_code(const uint8_t *data, uint64_t size)
{
    uint64_t i;
    for (i = 0; i + 3 < size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            return 1;
        }
        if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 &&
            data[i + 3] == 1) {
            return 1;
        }
    }
    return 0;
}

static void fill_yuv420p(uint8_t *data, int width, int height, int frame_index)
{
    int y;
    int x;
    int y_size = width * height;
    uint8_t *u = data + y_size;
    uint8_t *v = u + y_size / 4;

    for (y = 0; y < height; y++) {
        for (x = 0; x < width; x++) {
            data[y * width + x] = (uint8_t)((x + y + frame_index * 3) & 0xff);
        }
    }
    memset(u, 128, (size_t)(y_size / 4));
    memset(v, 128, (size_t)(y_size / 4));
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
    void *library;
    onekvm_video_backend_query_fn query;
    const void *raw_api = NULL;
    const struct onekvm_video_backend_v1 *api;
    struct onekvm_video_encoder_config_v1 encoder_config;
    void *encoder = NULL;
    char error[512];
    uint8_t *frame_data;
    size_t frame_size;
    int i;
    int found = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s /path/to/v4l2.so\n", argv[0]);
        return 1;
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

    memset(&encoder_config, 0, sizeof(encoder_config));
    encoder_config.struct_size = sizeof(encoder_config);
    encoder_config.codec = ONEKVM_VIDEO_CODEC_H264;
    encoder_config.quality_factor = 0.5;
    encoder_config.gop = 8;
    encoder_config.fps = 30;
    memset(error, 0, sizeof(error));
    if (api->encoder_create(&encoder_config, &encoder, error, sizeof(error)) != 0 ||
        encoder == NULL) {
        fprintf(stderr, "encoder_create: %s\n", error[0] ? error : "failed");
        return 1;
    }

    frame_size = (size_t)WIDTH * (size_t)HEIGHT * 3u / 2u;
    frame_data = malloc(frame_size);
    if (frame_data == NULL) {
        api->encoder_destroy(encoder);
        return 1;
    }

    for (i = 0; i < 8; i++) {
        struct onekvm_video_frame_v1 frame;
        struct onekvm_video_packet_v1 packet;

        fill_yuv420p(frame_data, WIDTH, HEIGHT, i);
        memset(&frame, 0, sizeof(frame));
        frame.struct_size = sizeof(frame);
        frame.data = frame_data;
        frame.data_size = frame_size;
        frame.width = WIDTH;
        frame.height = HEIGHT;
        frame.pixel_format = ONEKVM_VIDEO_PIXEL_YUV420P;
        frame.pts_ns = (uint64_t)i * 33333333ull;
        memset(&packet, 0, sizeof(packet));
        packet.struct_size = sizeof(packet);
        memset(error, 0, sizeof(error));
        if (api->encoder_encode(encoder, &frame, &packet, error, sizeof(error)) != 0) {
            fprintf(stderr, "encoder_encode: %s\n", error[0] ? error : "failed");
            free(frame_data);
            api->encoder_destroy(encoder);
            return 1;
        }
        if (packet.data != NULL && packet.data_size > 0 &&
            has_start_code(packet.data, packet.data_size)) {
            printf("x264-encode-test: packet=%llu codec=%u key=%u\n",
                   (unsigned long long)packet.data_size, packet.codec, packet.key_frame);
            found = 1;
            break;
        }
    }

    free(frame_data);
    api->encoder_destroy(encoder);
    dlclose(library);
    if (!found) {
        fprintf(stderr, "x264-encode-test: no Annex-B start code in encoded output\n");
        return 1;
    }
    return 0;
}
