/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "internal.h"
#include "jpeg_encode.h"
#include "v4l2_m2m_encoder.h"
#include "v4l2_source.h"
#include "x264_encoder.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>

#define ONEKVM_ENCODER_KIND_JPEG 3
#define JPEG_PACKET_LIMIT ((4u << 20) - 1)

struct v4l2_encoder {
    int kind;
    void *impl;
    struct onekvm_video_encoder_config_v1 config;
    bool managed;
    uint64_t allocation_id;
    uint32_t input_mode;
    uint32_t purpose;
    int32_t alloc_width;
    int32_t alloc_height;
    uint32_t alloc_pixel_format;
    uint8_t *jpeg_packet;
    size_t jpeg_capacity;
    int jpeg_width;
    int jpeg_height;
    int jpeg_quality_limit;
    unsigned jpeg_quality_frames;
};

static pthread_mutex_t g_resource_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_active_h26x;
static unsigned g_active_jpeg;
static uint64_t g_next_allocation_id = 1;

static const struct onekvm_video_format_v1 kFormats[] = {
    {sizeof(struct onekvm_video_format_v1), 1920, 1080, 60, ONEKVM_VIDEO_PIXEL_YUV420P, 0},
    {sizeof(struct onekvm_video_format_v1), 1280, 720, 60, ONEKVM_VIDEO_PIXEL_YUV420P, 0},
    {sizeof(struct onekvm_video_format_v1), 640, 480, 30, ONEKVM_VIDEO_PIXEL_YUV420P, 0},
};

static void encoder_release(struct v4l2_encoder *wrapper);

static void configure_jpeg_encoder(struct v4l2_encoder *wrapper,
                                   const struct onekvm_video_encoder_config_v1 *config)
{
    wrapper->kind = ONEKVM_ENCODER_KIND_JPEG;
    wrapper->config = *config;
}

static int32_t encoder_create(const struct onekvm_video_encoder_config_v1 *config,
                              void **encoder, char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper;
    char ignored[160];

    if (encoder != NULL) {
        *encoder = NULL;
    }
    if (config == NULL || encoder == NULL ||
        config->struct_size < sizeof(struct onekvm_video_encoder_config_v1)) {
        onekvm_set_error(error, error_capacity, "invalid video encoder config");
        return -1;
    }
    if (!onekvm_codec_supported(config->codec) && config->codec != ONEKVM_VIDEO_CODEC_MJPEG) {
        onekvm_set_error(error, error_capacity, "v4l2 encoder supports AUTO, H264 and MJPEG");
        return -1;
    }
    wrapper = calloc(1, sizeof(*wrapper));
    if (wrapper == NULL) {
        onekvm_set_error(error, error_capacity, "allocate encoder: out of memory");
        return -1;
    }
    if (config->codec == ONEKVM_VIDEO_CODEC_MJPEG) {
        configure_jpeg_encoder(wrapper, config);
        pthread_mutex_lock(&g_resource_lock);
        g_active_jpeg++;
        pthread_mutex_unlock(&g_resource_lock);
        *encoder = wrapper;
        return 0;
    }
    wrapper->config = *config;
    wrapper->config.codec = onekvm_resolved_codec(config->codec);
    if (m2m_encoder_create(config, &wrapper->impl, ignored, sizeof(ignored)) == 0) {
        wrapper->kind = ONEKVM_ENCODER_KIND_M2M;
        pthread_mutex_lock(&g_resource_lock);
        g_active_h26x++;
        pthread_mutex_unlock(&g_resource_lock);
        *encoder = wrapper;
        return 0;
    }
    if (onekvm_x264_encoder_create(config, &wrapper->impl, error, error_capacity) != 0) {
        free(wrapper);
        return -1;
    }
    wrapper->kind = ONEKVM_ENCODER_KIND_X264;
    pthread_mutex_lock(&g_resource_lock);
    g_active_h26x++;
    pthread_mutex_unlock(&g_resource_lock);
    *encoder = wrapper;
    return 0;
}

static int32_t fallback_to_x264(struct v4l2_encoder *wrapper, char *error, uint32_t error_capacity)
{
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M && wrapper->impl != NULL) {
        m2m_encoder_destroy(wrapper->impl);
        wrapper->impl = NULL;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_X264 && wrapper->impl != NULL) {
        return 0;
    }
    if (onekvm_x264_encoder_create(&wrapper->config, &wrapper->impl, error, error_capacity) != 0) {
        return -1;
    }
    wrapper->kind = ONEKVM_ENCODER_KIND_X264;
    return 0;
}

static int32_t encoder_reset(void *opaque, const struct onekvm_video_encoder_config_v1 *config,
                             char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper = opaque;

    if (wrapper == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (config == NULL || config->struct_size < sizeof(*config) ||
        (!onekvm_codec_supported(config->codec) && config->codec != ONEKVM_VIDEO_CODEC_MJPEG)) {
        onekvm_set_error(error, error_capacity, "invalid video encoder config");
        return -1;
    }
    uint32_t codec = config->codec;
    if (wrapper->managed && wrapper->kind == ONEKVM_ENCODER_KIND_JPEG &&
        codec == ONEKVM_VIDEO_CODEC_AUTO) {
        codec = ONEKVM_VIDEO_CODEC_MJPEG;
    }
    if ((wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) !=
        (codec == ONEKVM_VIDEO_CODEC_MJPEG)) {
        void *replacement;
        int32_t status;

        if (wrapper->managed) {
            onekvm_set_error(error, error_capacity, "cannot change the codec of a managed encoder");
            return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
        }
        status = encoder_create(config, &replacement, error, error_capacity);
        if (status != 0) {
            return status;
        }
        encoder_release(wrapper);
        *wrapper = *(struct v4l2_encoder *)replacement;
        free(replacement);
        return 0;
    }
    wrapper->config = *config;
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        wrapper->config.codec = ONEKVM_VIDEO_CODEC_MJPEG;
        return 0;
    }
    if (wrapper->impl == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    wrapper->config.codec = onekvm_resolved_codec(config->codec);
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M) {
        if (m2m_encoder_reset(wrapper->impl, config, error, error_capacity) == 0) {
            return 0;
        }
        if (fallback_to_x264(wrapper, error, error_capacity) != 0) {
            return -1;
        }
    }
    return onekvm_x264_encoder_reset(wrapper->impl, config, error, error_capacity);
}

static int32_t encoder_encode(void *opaque, const struct onekvm_video_frame_v1 *frame,
                              struct onekvm_video_packet_v1 *packet,
                              char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper = opaque;
    char ignored[160];

    if (wrapper == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        size_t written = 0;
        size_t expected;
        int32_t status;

        if (frame == NULL || packet == NULL || frame->data == NULL ||
            frame->struct_size < sizeof(*frame) || packet->struct_size < sizeof(*packet)) {
            onekvm_set_error(error, error_capacity, "invalid JPEG encode request");
            return ONEKVM_VIDEO_RESOURCE_INVALID;
        }
        if (frame->width > UINT16_MAX || frame->height > UINT16_MAX) {
            onekvm_set_error(error, error_capacity, "JPEG dimensions are out of range");
            return ONEKVM_VIDEO_RESOURCE_INVALID;
        }
        expected = onekvm_yuv420_size(frame->width, frame->height);
        if (expected == 0 || frame->data_size < expected) {
            onekvm_set_error(error, error_capacity, "JPEG input frame is too small");
            return ONEKVM_VIDEO_RESOURCE_INVALID;
        }
        /* Two bytes per pixel plus header space. Tight and Web multipart
         * share the packet, so respect the smaller transport limit. */
        const uint64_t budget = (uint64_t)frame->width * frame->height * 2 + 4096;
        const size_t capacity = budget < JPEG_PACKET_LIMIT ? budget : JPEG_PACKET_LIMIT;
        if (capacity > wrapper->jpeg_capacity) {
            uint8_t *new_packet = realloc(wrapper->jpeg_packet, capacity);
            if (new_packet == NULL) {
                onekvm_set_error(error, error_capacity, "allocate JPEG packet");
                return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
            }
            wrapper->jpeg_packet = new_packet;
            wrapper->jpeg_capacity = capacity;
        }
        if (frame->width != wrapper->jpeg_width || frame->height != wrapper->jpeg_height) {
            wrapper->jpeg_width = frame->width;
            wrapper->jpeg_height = frame->height;
            wrapper->jpeg_quality_limit = 90;
            wrapper->jpeg_quality_frames = 0;
        }
        const int requested =
            55 + (int)(onekvm_clamp_quality(wrapper->config.quality_factor) * 35.0);
        int quality = requested < wrapper->jpeg_quality_limit
            ? requested : wrapper->jpeg_quality_limit;

        for (;;) {
            status = onekvm_jpeg_encode_yuv(frame->pixel_format, frame->data, frame->width,
                                            frame->height, quality, wrapper->jpeg_packet,
                                            capacity, &written, ignored, sizeof(ignored));
            if (status != ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL || quality == 1)
                break;
            quality = quality > 5 ? quality - 5 : 1;
            wrapper->jpeg_quality_limit = quality;
            wrapper->jpeg_quality_frames = 0;
        }
        if (status != ONEKVM_VIDEO_RESOURCE_OK) {
            wrapper->jpeg_quality_frames = 0;
            onekvm_set_error(error, error_capacity, ignored);
            return status;
        }
        if (wrapper->jpeg_quality_limit < requested && ++wrapper->jpeg_quality_frames >= 120) {
            wrapper->jpeg_quality_limit++;
            wrapper->jpeg_quality_frames = 0;
        }
        packet->data = wrapper->jpeg_packet;
        packet->data_size = written;
        packet->codec = ONEKVM_VIDEO_CODEC_MJPEG;
        packet->key_frame = 1;
        packet->pts_ns = frame->pts_ns;
        return ONEKVM_VIDEO_RESOURCE_OK;
    }
    if (wrapper->impl == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M) {
        if (m2m_encoder_encode(wrapper->impl, frame, packet, ignored, sizeof(ignored)) == 0) {
            return 0;
        }
        if (fallback_to_x264(wrapper, error, error_capacity) != 0) {
            return -1;
        }
    }
    return onekvm_x264_encoder_encode(wrapper->impl, frame, packet, error, error_capacity);
}

static int32_t encoder_set_quality(void *opaque, double quality_factor,
                                   char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper = opaque;
    if (wrapper == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    wrapper->config.quality_factor = quality_factor;
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        return 0;
    }
    if (wrapper->impl == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M) {
        return m2m_encoder_set_quality(wrapper->impl, quality_factor, error, error_capacity);
    }
    return onekvm_x264_encoder_set_quality(wrapper->impl, quality_factor, error, error_capacity);
}

static int32_t encoder_request_keyframe(void *opaque, char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper = opaque;
    if (wrapper == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        return 0;
    }
    if (wrapper->impl == NULL) {
        onekvm_set_error(error, error_capacity, "encoder is closed");
        return -1;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M) {
        return m2m_encoder_request_keyframe(wrapper->impl, error, error_capacity);
    }
    return onekvm_x264_encoder_request_keyframe(wrapper->impl, error, error_capacity);
}

static uint32_t encoder_codec(void *opaque)
{
    struct v4l2_encoder *wrapper = opaque;
    if (wrapper == NULL) {
        return ONEKVM_VIDEO_CODEC_H264;
    }
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        return ONEKVM_VIDEO_CODEC_MJPEG;
    }
    return wrapper->config.codec;
}

static int32_t encoder_resources(struct onekvm_video_encoder_resources_v1 *resources,
                                 char *error, uint32_t error_capacity)
{
    (void)error;
    (void)error_capacity;
    if (resources == NULL || resources->struct_size < sizeof(*resources)) {
        onekvm_set_error(error, error_capacity, "invalid encoder resource query");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    pthread_mutex_lock(&g_resource_lock);
    resources->policy_h26x_capacity = 1;
    resources->policy_jpeg_capacity = 1;
    resources->active_h26x = g_active_h26x;
    resources->active_jpeg = g_active_jpeg;
    resources->hardware_channel_capacity = 2;
    resources->input_mode_mask = ONEKVM_VIDEO_ENCODER_INPUT_MASK_MANUAL;
    resources->purpose_mask = ONEKVM_VIDEO_ENCODER_PURPOSE_MASK_REALTIME |
                              ONEKVM_VIDEO_ENCODER_PURPOSE_MASK_BACKGROUND;
    resources->flags = 0;
    pthread_mutex_unlock(&g_resource_lock);
    return ONEKVM_VIDEO_RESOURCE_OK;
}

static void fill_allocation(const struct v4l2_encoder *encoder,
                            struct onekvm_video_encoder_allocation_v1 *allocation)
{
    allocation->struct_size = sizeof(*allocation);
    allocation->allocation_id = encoder->allocation_id;
    allocation->codec = encoder->config.codec;
    allocation->input_mode = encoder->input_mode;
    allocation->purpose = encoder->purpose;
    allocation->width = encoder->alloc_width;
    allocation->height = encoder->alloc_height;
    allocation->pixel_format = encoder->alloc_pixel_format;
    allocation->flags = 0;
}

static int32_t encoder_allocate(const struct onekvm_video_encoder_allocation_request_v1 *request,
                                void **out, struct onekvm_video_encoder_allocation_v1 *allocation,
                                char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper;
    uint32_t codec;

    if (out != NULL) {
        *out = NULL;
    }
    if (request == NULL || out == NULL || allocation == NULL ||
        request->struct_size < sizeof(*request) ||
        request->config.struct_size < sizeof(request->config) ||
        allocation->struct_size < sizeof(*allocation) || request->flags != 0 ||
        request->width <= 0 || request->height <= 0 || (request->width & 1) ||
        (request->height & 1) ||
        (request->pixel_format != ONEKVM_VIDEO_PIXEL_YUV420P &&
         request->pixel_format != ONEKVM_VIDEO_PIXEL_NV12 &&
         request->pixel_format != ONEKVM_VIDEO_PIXEL_NV21) ||
        (request->input_mode != ONEKVM_VIDEO_ENCODER_INPUT_MANUAL &&
         request->input_mode != ONEKVM_VIDEO_ENCODER_INPUT_BOUND) ||
        (request->purpose != ONEKVM_VIDEO_ENCODER_PURPOSE_REALTIME &&
         request->purpose != ONEKVM_VIDEO_ENCODER_PURPOSE_BACKGROUND)) {
        onekvm_set_error(error, error_capacity, "invalid encoder allocation request");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    if (request->input_mode == ONEKVM_VIDEO_ENCODER_INPUT_BOUND) {
        onekvm_set_error(error, error_capacity, "v4l2 does not support bound encoder allocation");
        return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
    }
    codec = onekvm_resolved_codec(request->config.codec);
    if (codec != ONEKVM_VIDEO_CODEC_H264 && codec != ONEKVM_VIDEO_CODEC_MJPEG) {
        onekvm_set_error(error, error_capacity, "v4l2 allocation supports H264 and MJPEG only");
        return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
    }
    pthread_mutex_lock(&g_resource_lock);
    if (codec == ONEKVM_VIDEO_CODEC_MJPEG) {
        if (g_active_jpeg >= 1) {
            pthread_mutex_unlock(&g_resource_lock);
            onekvm_set_error(error, error_capacity, "requested encoder resource is busy");
            return ONEKVM_VIDEO_RESOURCE_BUSY;
        }
        g_active_jpeg++;
    } else if (g_active_h26x >= 1) {
        pthread_mutex_unlock(&g_resource_lock);
        onekvm_set_error(error, error_capacity, "requested encoder resource is busy");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    } else {
        /* encoder_create also increments; keep the lock until create returns. */
    }
    pthread_mutex_unlock(&g_resource_lock);

    if (codec == ONEKVM_VIDEO_CODEC_MJPEG) {
        wrapper = calloc(1, sizeof(*wrapper));
        if (wrapper == NULL) {
            pthread_mutex_lock(&g_resource_lock);
            g_active_jpeg--;
            pthread_mutex_unlock(&g_resource_lock);
            onekvm_set_error(error, error_capacity, "allocate JPEG encoder");
            return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
        }
        configure_jpeg_encoder(wrapper, &request->config);
    } else {
        if (encoder_create(&request->config, (void **)&wrapper, error, error_capacity) != 0) {
            return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
        }
    }
    wrapper->managed = true;
    pthread_mutex_lock(&g_resource_lock);
    wrapper->allocation_id = g_next_allocation_id++;
    pthread_mutex_unlock(&g_resource_lock);
    wrapper->input_mode = request->input_mode;
    wrapper->purpose = request->purpose;
    wrapper->alloc_width = request->width;
    wrapper->alloc_height = request->height;
    wrapper->alloc_pixel_format = request->pixel_format;
    fill_allocation(wrapper, allocation);
    *out = wrapper;
    return ONEKVM_VIDEO_RESOURCE_OK;
}

static int32_t encoder_allocation(void *opaque,
                                  struct onekvm_video_encoder_allocation_v1 *allocation,
                                  char *error, uint32_t error_capacity)
{
    struct v4l2_encoder *wrapper = opaque;
    if (wrapper == NULL || allocation == NULL ||
        allocation->struct_size < sizeof(*allocation)) {
        onekvm_set_error(error, error_capacity, "invalid encoder allocation query");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    if (!wrapper->managed) {
        onekvm_set_error(error, error_capacity, "encoder was not explicitly allocated");
        return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
    }
    fill_allocation(wrapper, allocation);
    return ONEKVM_VIDEO_RESOURCE_OK;
}

static int32_t source_snapshot(void *opaque, const struct onekvm_video_snapshot_request_v1 *request,
                               uint8_t *data, uint64_t capacity,
                               struct onekvm_video_snapshot_result_v1 *result, char *error,
                               uint32_t error_capacity)
{
    uint8_t *yuv = NULL;
    int32_t width = 0;
    int32_t height = 0;
    uint32_t pixel_format = 0;
    uint64_t pts_ns = 0;
    size_t written = 0;
    int32_t status;
    uint32_t timeout_ms;
    int quality;

    if (result != NULL) {
        result->data_size = 0;
        result->width = 0;
        result->height = 0;
        result->pts_ns = 0;
    }
    if (opaque == NULL || request == NULL || result == NULL ||
        request->struct_size < sizeof(*request) || result->struct_size < sizeof(*result) ||
        request->flags != 0 || request->width < 0 || request->height < 0 ||
        ((request->width == 0) != (request->height == 0)) ||
        (request->width != 0 && ((request->width & 1) != 0 || (request->height & 1) != 0)) ||
        !isfinite(request->quality_factor) || request->quality_factor < 0.0 ||
        request->quality_factor > 1.0 || request->timeout_ms > 1000 ||
        (data == NULL && capacity != 0)) {
        onekvm_set_error(error, error_capacity, "invalid snapshot request");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    timeout_ms = request->timeout_ms == 0 ? 250 : request->timeout_ms;
    pthread_mutex_lock(&g_resource_lock);
    if (g_active_jpeg >= 1) {
        pthread_mutex_unlock(&g_resource_lock);
        onekvm_set_error(error, error_capacity, "requested encoder resource is busy");
        return ONEKVM_VIDEO_RESOURCE_BUSY;
    }
    g_active_jpeg++;
    pthread_mutex_unlock(&g_resource_lock);

    yuv = malloc(onekvm_yuv420_size(1920, 1080));
    if (yuv == NULL) {
        pthread_mutex_lock(&g_resource_lock);
        g_active_jpeg--;
        pthread_mutex_unlock(&g_resource_lock);
        onekvm_set_error(error, error_capacity, "allocate snapshot frame");
        return ONEKVM_VIDEO_RESOURCE_NO_MEMORY;
    }
    status = v4l2_source_capture_copy(opaque, timeout_ms, yuv, onekvm_yuv420_size(1920, 1080),
                                      &width, &height, &pixel_format, &pts_ns, error,
                                      error_capacity);
    if (status != ONEKVM_VIDEO_RESOURCE_OK) {
        free(yuv);
        pthread_mutex_lock(&g_resource_lock);
        g_active_jpeg--;
        pthread_mutex_unlock(&g_resource_lock);
        return status;
    }
    if ((request->width != 0 && (width != request->width || height != request->height))) {
        free(yuv);
        pthread_mutex_lock(&g_resource_lock);
        g_active_jpeg--;
        pthread_mutex_unlock(&g_resource_lock);
        onekvm_set_error(error, error_capacity, "snapshot size must match the live output");
        return ONEKVM_VIDEO_RESOURCE_UNSUPPORTED;
    }
    quality = 55 + (int)(onekvm_clamp_quality(request->quality_factor) * 35.0);
    status = onekvm_jpeg_encode_yuv(pixel_format, yuv, width, height, quality, data,
                                    (size_t)capacity, &written, error, error_capacity);
    free(yuv);
    pthread_mutex_lock(&g_resource_lock);
    g_active_jpeg--;
    pthread_mutex_unlock(&g_resource_lock);
    if (status != ONEKVM_VIDEO_RESOURCE_OK) {
        return status;
    }
    result->struct_size = sizeof(*result);
    result->data_size = written;
    result->width = width;
    result->height = height;
    result->pts_ns = pts_ns;
    return ONEKVM_VIDEO_RESOURCE_OK;
}

static void encoder_release(struct v4l2_encoder *wrapper)
{
    pthread_mutex_lock(&g_resource_lock);
    if (wrapper->kind == ONEKVM_ENCODER_KIND_JPEG) {
        if (g_active_jpeg > 0) {
            g_active_jpeg--;
        }
    } else if (g_active_h26x > 0) {
        g_active_h26x--;
    }
    pthread_mutex_unlock(&g_resource_lock);
    if (wrapper->kind == ONEKVM_ENCODER_KIND_M2M) {
        m2m_encoder_destroy(wrapper->impl);
    } else if (wrapper->kind == ONEKVM_ENCODER_KIND_X264) {
        onekvm_x264_encoder_destroy(wrapper->impl);
    }
    free(wrapper->jpeg_packet);
}

static void encoder_destroy(void *opaque)
{
    struct v4l2_encoder *wrapper = opaque;
    if (wrapper != NULL) {
        encoder_release(wrapper);
        free(wrapper);
    }
}

static const struct onekvm_video_backend_v1 kBackend = {
    .struct_size = sizeof(struct onekvm_video_backend_v1),
    .abi_version = ONEKVM_VIDEO_BACKEND_ABI_V1,
    .driver_id = ONEKVM_V4L2_DRIVER_ID,
    .codec_mask = ONEKVM_VIDEO_CODEC_MASK_AUTO | ONEKVM_VIDEO_CODEC_MASK_H264 |
                  ONEKVM_VIDEO_CODEC_MASK_MJPEG,
    .features = ONEKVM_VIDEO_FEATURE_SIGNAL_PRESENT | ONEKVM_VIDEO_FEATURE_KEYFRAME |
                ONEKVM_VIDEO_FEATURE_INTERRUPT_READ |
                ONEKVM_VIDEO_FEATURE_ENCODER_ALLOCATION |
                ONEKVM_VIDEO_FEATURE_SOURCE_SNAPSHOT,
    .formats = kFormats,
    .format_count = (uint32_t)(sizeof(kFormats) / sizeof(kFormats[0])),
    .source_create = v4l2_source_create,
    .source_reset = v4l2_source_reset,
    .source_read = v4l2_source_read,
    .source_release = v4l2_source_release,
    .source_signal_present = v4l2_source_signal_present,
    .source_interrupt = v4l2_source_interrupt,
    .source_destroy = v4l2_source_destroy,
    .encoder_create = encoder_create,
    .encoder_reset = encoder_reset,
    .encoder_encode = encoder_encode,
    .encoder_set_quality = encoder_set_quality,
    .encoder_request_keyframe = encoder_request_keyframe,
    .encoder_codec = encoder_codec,
    .encoder_destroy = encoder_destroy,
    .encoder_release_packet = NULL,
    .encoder_prepare = NULL,
    .encoder_bind_source = NULL,
    .encoder_read_packet = NULL,
    .encoder_unbind_source = NULL,
    .source_input_format = v4l2_source_input_format,
    .source_latency = NULL,
    .encoder_latency = NULL,
    .edid_capabilities = NULL,
    .edid_get = NULL,
    .edid_set = NULL,
    .encoder_resources = encoder_resources,
    .encoder_allocate = encoder_allocate,
    .encoder_allocation = encoder_allocation,
    .source_snapshot = source_snapshot,
};

ONEKVM_VIDEO_EXPORT int32_t onekvm_video_backend_query(uint32_t requested_abi,
                                                       const void **backend_api)
{
    if (backend_api == NULL) {
        return -1;
    }
    *backend_api = NULL;
    if (requested_abi != ONEKVM_VIDEO_BACKEND_ABI_V1) {
        return -1;
    }
    *backend_api = &kBackend;
    return 0;
}
