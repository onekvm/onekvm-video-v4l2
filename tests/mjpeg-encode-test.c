/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <onekvm/video_backend_v1.h>

#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { WIDTH = 64, HEIGHT = 64, SIZE = WIDTH * HEIGHT * 3 / 2 };

static void encode(const struct onekvm_video_backend_v1 *api, void *encoder, uint32_t codec)
{
    uint8_t data[SIZE];
    memset(data, 128, sizeof(data));
    struct onekvm_video_frame_v1 frame = {
        .struct_size = sizeof(frame),
        .data = data,
        .data_size = sizeof(data),
        .width = WIDTH,
        .height = HEIGHT,
        .pixel_format = ONEKVM_VIDEO_PIXEL_YUV420P,
    };
    struct onekvm_video_packet_v1 packet = { .struct_size = sizeof(packet) };
    char error[256] = "";

    assert(api->encoder_codec(encoder) == codec);
    if (codec == ONEKVM_VIDEO_CODEC_MJPEG) {
        frame.data_size--;
        assert(api->encoder_encode(encoder, &frame, &packet, error, sizeof(error)) != 0);
        ++frame.data_size;
    }
    for (unsigned i = 0; i < 8; ++i) {
        assert(api->encoder_encode(encoder, &frame, &packet, error, sizeof(error)) == 0);
        if (packet.data_size)
            break;
    }
    assert(packet.codec == codec && packet.data && packet.data_size > 4);
    if (codec == ONEKVM_VIDEO_CODEC_MJPEG) {
        assert(packet.data[0] == 0xff && packet.data[1] == 0xd8);
        assert(packet.data[packet.data_size - 2] == 0xff && packet.data[packet.data_size - 1] == 0xd9);
        assert(packet.key_frame);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    assert(library);
    union {
        void *symbol;
        onekvm_video_backend_query_fn query;
    } query = { .symbol = dlsym(library, ONEKVM_VIDEO_BACKEND_QUERY_SYMBOL) };
    const void *raw = NULL;
    assert(query.query && query.query(ONEKVM_VIDEO_BACKEND_ABI_V1, &raw) == 0);
    assert(raw);
    const struct onekvm_video_backend_v1 *api = raw;
    struct onekvm_video_encoder_config_v1 config = {
        .struct_size = sizeof(config),
        .codec = ONEKVM_VIDEO_CODEC_MJPEG,
        .quality_factor = 0.5,
        .fps = 30,
    };
    void *encoder = NULL;
    char error[256] = "";

    assert(api->encoder_create(&config, &encoder, error, sizeof(error)) == 0);
    encode(api, encoder, config.codec);
    config.codec = ONEKVM_VIDEO_CODEC_H264;
    assert(api->encoder_reset(encoder, &config, error, sizeof(error)) == 0);
    encode(api, encoder, config.codec);
    config.codec = ONEKVM_VIDEO_CODEC_MJPEG;
    assert(api->encoder_reset(encoder, &config, error, sizeof(error)) == 0);
    encode(api, encoder, config.codec);
    api->encoder_destroy(encoder);
    dlclose(library);
    puts("generic V4L2: primary JPEG creation, frame bounds and H.264/MJPEG transitions PASS");
}
