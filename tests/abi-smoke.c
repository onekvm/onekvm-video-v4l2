/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <onekvm/video_backend_v1.h>

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void fail(const char *operation, const char *detail)
{
    fprintf(stderr, "%s: %s\n", operation, detail && detail[0] ? detail : "failed");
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
    char error[512];
    struct onekvm_video_encoder_config_v1 encoder_config;
    struct onekvm_video_source_config_v1 source_config;
    void *encoder = NULL;
    void *source = NULL;
    size_t required_size;

    if (argc < 2) {
        fprintf(stderr, "usage: %s /path/to/v4l2.so\n", argv[0]);
        return 1;
    }

    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (library == NULL) {
        fail("dlopen", dlerror());
        return 1;
    }
    query = load_query(library);
    if (query == NULL) {
        fail("dlsym", dlerror());
        return 1;
    }
    if (query(99u, &raw_api) == 0 || raw_api != NULL) {
        fail("query", "ABI 99 must be rejected");
        return 1;
    }
    raw_api = NULL;
    if (query(ONEKVM_VIDEO_BACKEND_ABI_V1, &raw_api) != 0 || raw_api == NULL) {
        fail("query", "ABI v1 unavailable");
        return 1;
    }
    api = (const struct onekvm_video_backend_v1 *)raw_api;
    if (api->driver_id == NULL || strcmp(api->driver_id, "v4l2") != 0) {
        fail("driver_id", api->driver_id ? api->driver_id : "null");
        return 1;
    }
    if (api->abi_version != ONEKVM_VIDEO_BACKEND_ABI_V1) {
        fail("abi_version", "not v1");
        return 1;
    }
    required_size = offsetof(struct onekvm_video_backend_v1, encoder_destroy) +
                    sizeof(api->encoder_destroy);
    if (api->struct_size < required_size || !api->source_create || !api->source_reset ||
        !api->source_read || !api->source_release || !api->source_destroy ||
        !api->encoder_create || !api->encoder_reset || !api->encoder_encode ||
        !api->encoder_set_quality || !api->encoder_codec || !api->encoder_destroy) {
        fail("query", "incomplete ABI v1 table");
        return 1;
    }
    if ((api->codec_mask & (ONEKVM_VIDEO_CODEC_MASK_AUTO | ONEKVM_VIDEO_CODEC_MASK_H264)) !=
        (ONEKVM_VIDEO_CODEC_MASK_AUTO | ONEKVM_VIDEO_CODEC_MASK_H264)) {
        fail("codec_mask", "AUTO|H264 required");
        return 1;
    }
    if ((api->features & (ONEKVM_VIDEO_FEATURE_SIGNAL_PRESENT | ONEKVM_VIDEO_FEATURE_KEYFRAME |
                          ONEKVM_VIDEO_FEATURE_INTERRUPT_READ)) !=
        (ONEKVM_VIDEO_FEATURE_SIGNAL_PRESENT | ONEKVM_VIDEO_FEATURE_KEYFRAME |
         ONEKVM_VIDEO_FEATURE_INTERRUPT_READ)) {
        fail("features", "SIGNAL_PRESENT|KEYFRAME|INTERRUPT_READ required");
        return 1;
    }
    if (api->encoder_bind_source != NULL) {
        fail("encoder_bind_source", "must remain NULL for the software path");
        return 1;
    }
    if ((api->features & (ONEKVM_VIDEO_FEATURE_ENCODER_ALLOCATION |
                          ONEKVM_VIDEO_FEATURE_SOURCE_SNAPSHOT)) !=
        (ONEKVM_VIDEO_FEATURE_ENCODER_ALLOCATION | ONEKVM_VIDEO_FEATURE_SOURCE_SNAPSHOT)) {
        fail("features", "ENCODER_ALLOCATION|SOURCE_SNAPSHOT required");
        return 1;
    }
    if (api->struct_size < offsetof(struct onekvm_video_backend_v1, source_snapshot) +
            sizeof(api->source_snapshot) ||
        api->encoder_resources == NULL || api->encoder_allocate == NULL ||
        api->encoder_allocation == NULL || api->source_snapshot == NULL) {
        fail("query", "optional Recall ABI tail is missing");
        return 1;
    }
    {
        struct onekvm_video_encoder_resources_v1 resources;
        struct onekvm_video_encoder_allocation_request_v1 request;
        struct onekvm_video_encoder_allocation_v1 allocation;
        void *allocated = (void *)(uintptr_t)1;

        memset(&resources, 0, sizeof(resources));
        resources.struct_size = sizeof(resources);
        memset(error, 0, sizeof(error));
        if (api->encoder_resources(&resources, error, sizeof(error)) !=
                ONEKVM_VIDEO_RESOURCE_OK ||
            resources.policy_h26x_capacity != 1 || resources.policy_jpeg_capacity != 1) {
            fail("encoder_resources", error);
            return 1;
        }
        memset(&request, 0, sizeof(request));
        request.struct_size = sizeof(request);
        request.config.struct_size = sizeof(request.config);
        request.config.codec = ONEKVM_VIDEO_CODEC_H264;
        request.width = 64;
        request.height = 64;
        request.pixel_format = ONEKVM_VIDEO_PIXEL_YUV420P;
        request.input_mode = ONEKVM_VIDEO_ENCODER_INPUT_BOUND;
        request.purpose = ONEKVM_VIDEO_ENCODER_PURPOSE_BACKGROUND;
        memset(&allocation, 0, sizeof(allocation));
        allocation.struct_size = sizeof(allocation);
        if (api->encoder_allocate(&request, &allocated, &allocation, error, sizeof(error)) !=
                ONEKVM_VIDEO_RESOURCE_UNSUPPORTED ||
            allocated != NULL) {
            fail("encoder_allocate(bound)", "must remain unsupported");
            if (allocated != NULL) {
                api->encoder_destroy(allocated);
            }
            return 1;
        }
        request.input_mode = ONEKVM_VIDEO_ENCODER_INPUT_MANUAL;
        allocated = NULL;
        memset(&allocation, 0, sizeof(allocation));
        allocation.struct_size = sizeof(allocation);
        if (api->encoder_allocate(&request, &allocated, &allocation, error, sizeof(error)) !=
                ONEKVM_VIDEO_RESOURCE_OK ||
            allocated == NULL || allocation.allocation_id == 0) {
            fail("encoder_allocate(manual)", error);
            return 1;
        }
        api->encoder_destroy(allocated);
        if (api->source_snapshot(NULL, NULL, NULL, 0, NULL, error, sizeof(error)) ==
            ONEKVM_VIDEO_RESOURCE_OK) {
            fail("source_snapshot", "null request must fail");
            return 1;
        }
    }

    memset(&encoder_config, 0, sizeof(encoder_config));
    encoder_config.struct_size = sizeof(encoder_config);
    encoder_config.codec = ONEKVM_VIDEO_CODEC_AUTO;
    encoder_config.quality_factor = 0.5;
    encoder_config.fps = 30;
    memset(error, 0, sizeof(error));
    if (api->encoder_create(&encoder_config, &encoder, error, sizeof(error)) != 0 ||
        encoder == NULL) {
        fail("encoder_create", error);
        return 1;
    }
    if (api->encoder_codec(encoder) != ONEKVM_VIDEO_CODEC_H264) {
        fail("encoder_codec", "AUTO must resolve to H264");
        api->encoder_destroy(encoder);
        return 1;
    }
    api->encoder_destroy(encoder);

    memset(&source_config, 0, sizeof(source_config));
    source_config.struct_size = sizeof(source_config);
    source_config.device = "/dev/null";
    memset(error, 0, sizeof(error));
    source = NULL;
    if (api->source_create(&source_config, &source, error, sizeof(error)) == 0) {
        fail("source_create(/dev/null)", "expected failure");
        if (source != NULL) {
            api->source_destroy(source);
        }
        return 1;
    }
    if (source != NULL) {
        fail("source_create(/dev/null)", "returned a handle on failure");
        api->source_destroy(source);
        return 1;
    }
    if (error[0] == '\0') {
        fail("source_create(/dev/null)", "missing error string");
        return 1;
    }

    source_config.device = "/dev/onekvm-missing-v4l2-device";
    memset(error, 0, sizeof(error));
    if (api->source_create(&source_config, &source, error, sizeof(error)) == 0 || source != NULL) {
        fail("source_create(missing)", "expected failure without a handle");
        if (source != NULL) {
            api->source_destroy(source);
        }
        return 1;
    }

    printf("abi-smoke: driver=%s codecs=0x%llx features=0x%llx\n", api->driver_id,
           (unsigned long long)api->codec_mask, (unsigned long long)api->features);
    dlclose(library);
    return 0;
}
