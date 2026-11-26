#ifndef ONEKVM_GENERIC_V4L2_SOURCE_H
#define ONEKVM_GENERIC_V4L2_SOURCE_H

#include <onekvm/video_backend_v1.h>

#include <stddef.h>

int32_t v4l2_source_create(const struct onekvm_video_source_config_v1 *config,
                           void **source, char *error, uint32_t error_capacity);
int32_t v4l2_source_reset(void *source, const struct onekvm_video_source_config_v1 *config,
                          char *error, uint32_t error_capacity);
int32_t v4l2_source_read(void *source, struct onekvm_video_frame_v1 *frame,
                         char *error, uint32_t error_capacity);
void v4l2_source_release(void *source, uint64_t token);
int32_t v4l2_source_signal_present(void *source);
void v4l2_source_interrupt(void *source);
void v4l2_source_destroy(void *source);
int32_t v4l2_source_input_format(void *source, struct onekvm_video_format_v1 *format);
int32_t v4l2_source_capture_copy(void *source, uint32_t timeout_ms, uint8_t *yuv,
                                 size_t capacity, int32_t *width, int32_t *height,
                                 uint32_t *pixel_format, uint64_t *pts_ns, char *error,
                                 uint32_t error_capacity);

#endif
