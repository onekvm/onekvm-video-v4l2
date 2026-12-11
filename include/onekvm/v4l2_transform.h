/* SPDX-License-Identifier: MIT */
#ifndef ONEKVM_V4L2_TRANSFORM_H
#define ONEKVM_V4L2_TRANSFORM_H
#include <stdint.h>

/* Standard V4L2 mem2mem colour conversion/scaling. The platform supplies a
 * device alias; the implementation contains no platform registers or ioctls.
 * One outstanding job/frame per instance. All functions return negative errno.
 */
struct onekvm_v4l2_transform;
struct onekvm_v4l2_transform_config {
    uint32_t width, height, stride, pixel_format;
    uint32_t left, top, crop_width, crop_height;
    uint32_t output_width, output_height;
    uint32_t colorspace, ycbcr_enc, quantization, xfer_func;
    /* CAPTURE pixel format: 0 selects RGB565. YUYV keeps the source colour
     * space unless output_colorspace requests an explicit conversion. */
    uint32_t output_pixel_format;
    uint32_t output_colorspace, output_ycbcr_enc, output_quantization;
};
struct onekvm_v4l2_transform_frame {
    const uint8_t *data;
    uint32_t width, height, stride, size;
};
int onekvm_v4l2_transform_create(const char *device,
    const struct onekvm_v4l2_transform_config *config,
    struct onekvm_v4l2_transform **out);
void onekvm_v4l2_transform_destroy(struct onekvm_v4l2_transform *transform);
int onekvm_v4l2_transform_matches(const struct onekvm_v4l2_transform *transform,
    const struct onekvm_v4l2_transform_config *config);
/* The caller keeps the source storage unchanged until receive succeeds or
 * destroy returns. DMA-BUF attachments and the capture mapping are reused.
 */
int onekvm_v4l2_transform_submit(struct onekvm_v4l2_transform *transform,
    int dma_buf_fd, uint32_t offset);
/* timeout_ms == 0 is nonblocking. A successful frame is borrowed until release
 * or destroy. No CPU colour conversion or software fallback is performed.
 */
int onekvm_v4l2_transform_receive(struct onekvm_v4l2_transform *transform,
    struct onekvm_v4l2_transform_frame *frame, uint32_t timeout_ms);
void onekvm_v4l2_transform_release(struct onekvm_v4l2_transform *transform);
/* Export the single CAPTURE buffer as a DMA-BUF (read-only, close-on-exec) so a
 * hardware consumer such as a video encoder can read the output in place. The
 * caller closes the descriptor; the buffer's lifetime stays with the transform. */
int onekvm_v4l2_transform_export_output(struct onekvm_v4l2_transform *transform, int *dma_buf_fd);
#endif
