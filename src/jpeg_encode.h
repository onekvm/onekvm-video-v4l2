#ifndef ONEKVM_GENERIC_V4L2_JPEG_ENCODE_H
#define ONEKVM_GENERIC_V4L2_JPEG_ENCODE_H

#include <onekvm/video_backend_v1.h>

#include <stddef.h>
#include <stdint.h>

int32_t onekvm_jpeg_encode_yuv(uint32_t pixel_format, const uint8_t *yuv,
                               int width, int height, int quality,
                               uint8_t *out, size_t capacity, size_t *written,
                               char *error, uint32_t error_capacity);

#endif
