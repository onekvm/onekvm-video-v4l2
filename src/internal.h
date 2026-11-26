#ifndef ONEKVM_GENERIC_V4L2_INTERNAL_H
#define ONEKVM_GENERIC_V4L2_INTERNAL_H

#include <onekvm/video_backend_v1.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ONEKVM_VIDEO_INTERNAL __attribute__((visibility("hidden")))

#define ONEKVM_V4L2_DEFAULT_DEVICE "/dev/video0"
#define ONEKVM_V4L2_DRIVER_ID "v4l2"

#define ONEKVM_ENCODER_KIND_X264 1
#define ONEKVM_ENCODER_KIND_M2M 2

static inline void onekvm_set_error(char *error, uint32_t capacity, const char *fmt, ...)
{
    if (error == NULL || capacity == 0) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(error, capacity, fmt, args);
    va_end(args);
    error[capacity - 1] = '\0';
}

/* Map OneKVM height codes to a capture size. 0 means "keep the device current
 * format"; the caller should G_FMT instead of using these outputs. */
static inline bool onekvm_map_resolution(int32_t resolution, int32_t *width, int32_t *height)
{
    if (width == NULL || height == NULL) {
        return false;
    }
    switch (resolution) {
    case 1080:
        *width = 1920;
        *height = 1080;
        return true;
    case 720:
        *width = 1280;
        *height = 720;
        return true;
    case 480:
        *width = 640;
        *height = 480;
        return true;
    default:
        return false;
    }
}

static inline double onekvm_clamp_quality(double quality)
{
    if (quality <= 0.0) {
        return 0.5;
    }
    if (quality > 1.0) {
        return 1.0;
    }
    return quality;
}

/* CRF 40 at quality 0, CRF 18 at quality 1. */
static inline double onekvm_quality_to_crf(double quality)
{
    return 40.0 - onekvm_clamp_quality(quality) * 22.0;
}

/* Approximate ABR from the former generic Go plugin: base = pixels/500. */
static inline int onekvm_bitrate_kbps(int width, int height, double quality)
{
    int64_t pixels;
    int bitrate;

    if (width <= 0 || height <= 0) {
        width = 1920;
        height = 1080;
    }
    pixels = (int64_t)width * (int64_t)height;
    bitrate = (int)((double)(pixels / 500) * onekvm_clamp_quality(quality) * 2.0);
    if (bitrate < 100) {
        bitrate = 100;
    }
    return bitrate;
}

static inline int32_t onekvm_auto_gop(int32_t gop, int32_t fps)
{
    if (gop > 0) {
        return gop;
    }
    if (fps > 1) {
        return fps / 2;
    }
    return 30;
}

static inline uint32_t onekvm_resolved_codec(uint32_t codec)
{
    if (codec == ONEKVM_VIDEO_CODEC_AUTO) {
        return ONEKVM_VIDEO_CODEC_H264;
    }
    return codec;
}

static inline bool onekvm_codec_supported(uint32_t codec)
{
    return codec == ONEKVM_VIDEO_CODEC_AUTO || codec == ONEKVM_VIDEO_CODEC_H264;
}

static inline size_t onekvm_yuv420_size(int width, int height)
{
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) {
        return 0;
    }
    return (size_t)width * (size_t)height * 3u / 2u;
}

#endif
