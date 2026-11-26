#ifndef ONEKVM_GENERIC_V4L2_M2M_ENCODER_H
#define ONEKVM_GENERIC_V4L2_M2M_ENCODER_H

#include <onekvm/video_backend_v1.h>

/* Optional V4L2 memory-to-memory H.264 encoder. Open fails (and the caller
 * must fall back to libx264) when no M2M node is present. */
int32_t m2m_encoder_create(const struct onekvm_video_encoder_config_v1 *config,
                           void **encoder, char *error, uint32_t error_capacity);
int32_t m2m_encoder_reset(void *encoder, const struct onekvm_video_encoder_config_v1 *config,
                          char *error, uint32_t error_capacity);
int32_t m2m_encoder_encode(void *encoder, const struct onekvm_video_frame_v1 *frame,
                           struct onekvm_video_packet_v1 *packet,
                           char *error, uint32_t error_capacity);
int32_t m2m_encoder_set_quality(void *encoder, double quality_factor,
                                char *error, uint32_t error_capacity);
int32_t m2m_encoder_request_keyframe(void *encoder, char *error, uint32_t error_capacity);
uint32_t m2m_encoder_codec(void *encoder);
void m2m_encoder_destroy(void *encoder);

#endif
