/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "jpeg_encode.h"
#include "internal.h"

#include <math.h>
#include <stdlib.h>

static const uint8_t kStdLumQuant[64] = {
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const uint8_t kStdChrQuant[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
static const uint8_t kZigZag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22,
    15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
static const uint8_t kDcLumBits[17] = {0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t kDcLumVal[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t kAcLumBits[17] = {0, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125};
static const uint8_t kAcLumVal[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
    0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
    0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
    0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
    0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
    0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
    0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
    0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};
static const uint8_t kDcChrBits[17] = {0, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t kDcChrVal[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t kAcChrBits[17] = {0, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119};
static const uint8_t kAcChrVal[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
    0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
    0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
    0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
    0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63,
    0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
    0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
    0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

struct bit_writer {
    uint8_t *out;
    size_t capacity;
    size_t used;
    uint32_t bitbuf;
    int bitcount;
    int overflow;
};

static int put_byte(struct bit_writer *w, uint8_t value)
{
    if (w->used >= w->capacity) {
        w->overflow = 1;
        return -1;
    }
    w->out[w->used++] = value;
    return 0;
}

static int write_bits(struct bit_writer *w, uint32_t bits, int count)
{
    w->bitbuf = (w->bitbuf << count) | bits;
    w->bitcount += count;
    while (w->bitcount >= 8) {
        uint8_t byte = (uint8_t)(w->bitbuf >> (w->bitcount - 8));
        if (put_byte(w, byte) != 0) {
            return -1;
        }
        if (byte == 0xff && put_byte(w, 0x00) != 0) {
            return -1;
        }
        w->bitcount -= 8;
    }
    return 0;
}

static int flush_bits(struct bit_writer *w)
{
    if (w->bitcount > 0) {
        return write_bits(w, (1u << (8 - w->bitcount)) - 1u, 8 - w->bitcount);
    }
    return 0;
}

struct huff {
    uint16_t code[256];
    uint8_t size[256];
};

static void build_huff(struct huff *table, const uint8_t *bits, const uint8_t *values, int count)
{
    int i;
    int k = 0;
    uint16_t code = 0;

    memset(table, 0, sizeof(*table));
    for (i = 1; i <= 16; i++) {
        int j;
        for (j = 0; j < bits[i]; j++, k++) {
            table->code[values[k]] = code;
            table->size[values[k]] = (uint8_t)i;
            code++;
        }
        code <<= 1;
    }
    (void)count;
}

static void fdct(const int16_t *src, int16_t *dst)
{
    double tmp[64];
    int x;
    int y;
    int u;
    int v;

    int i;

    for (v = 0; v < 8; v++) {
        for (u = 0; u < 8; u++) {
            double sum = 0.0;
            double cu = (u == 0) ? 1.0 / sqrt(2.0) : 1.0;
            double cv = (v == 0) ? 1.0 / sqrt(2.0) : 1.0;
            for (y = 0; y < 8; y++) {
                for (x = 0; x < 8; x++) {
                    sum += (double)src[y * 8 + x] *
                           cos((2.0 * x + 1.0) * u * 3.141592653589793 / 16.0) *
                           cos((2.0 * y + 1.0) * v * 3.141592653589793 / 16.0);
                }
            }
            tmp[v * 8 + u] = 0.25 * cu * cv * sum;
        }
    }
    for (i = 0; i < 64; i++) {
        dst[i] = (int16_t)(tmp[i] < 0 ? tmp[i] - 0.5 : tmp[i] + 0.5);
    }
}

static int encode_block(struct bit_writer *w, const int16_t *src, const uint8_t *quant,
                        struct huff *dc, struct huff *ac, int16_t *pred)
{
    int16_t dct[64];
    int16_t zz[64];
    int i;
    int16_t diff;
    int absv;
    int nbits;
    int run = 0;

    fdct(src, dct);
    for (i = 0; i < 64; i++) {
        int q = quant[kZigZag[i]];
        int v = (int)dct[kZigZag[i]];
        if (v > 0) {
            zz[i] = (int16_t)((v + q / 2) / q);
        } else {
            zz[i] = (int16_t)((v - q / 2) / q);
        }
    }
    diff = (int16_t)(zz[0] - *pred);
    *pred = zz[0];
    absv = diff < 0 ? -diff : diff;
    nbits = 0;
    while (absv) {
        nbits++;
        absv >>= 1;
    }
    if (write_bits(w, dc->code[nbits], dc->size[nbits]) != 0) {
        return -1;
    }
    if (nbits) {
        uint32_t mag = (uint32_t)(diff < 0 ? diff - 1 : diff) & ((1u << nbits) - 1u);
        if (write_bits(w, mag, nbits) != 0) {
            return -1;
        }
    }
    for (i = 1; i < 64; i++) {
        if (zz[i] == 0) {
            run++;
            continue;
        }
        while (run >= 16) {
            if (write_bits(w, ac->code[0xf0], ac->size[0xf0]) != 0) {
                return -1;
            }
            run -= 16;
        }
        absv = zz[i] < 0 ? -zz[i] : zz[i];
        nbits = 0;
        while (absv) {
            nbits++;
            absv >>= 1;
        }
        if (write_bits(w, ac->code[(run << 4) | nbits], ac->size[(run << 4) | nbits]) != 0) {
            return -1;
        }
        {
            uint32_t mag = (uint32_t)(zz[i] < 0 ? zz[i] - 1 : zz[i]) & ((1u << nbits) - 1u);
            if (write_bits(w, mag, nbits) != 0) {
                return -1;
            }
        }
        run = 0;
    }
    if (run > 0 && write_bits(w, ac->code[0x00], ac->size[0x00]) != 0) {
        return -1;
    }
    return 0;
}

static uint8_t sample_y(const uint8_t *yuv, int width, int height, int x, int y)
{
    if (x < 0) {
        x = 0;
    }
    if (y < 0) {
        y = 0;
    }
    if (x >= width) {
        x = width - 1;
    }
    if (y >= height) {
        y = height - 1;
    }
    return yuv[y * width + x];
}

static void sample_uv(uint32_t pixel_format, const uint8_t *yuv, int width, int height,
                      int x, int y, uint8_t *u, uint8_t *v)
{
    int cx = x / 2;
    int cy = y / 2;
    const uint8_t *chroma = yuv + width * height;
    int chroma_w = width / 2;

    if (cx < 0) {
        cx = 0;
    }
    if (cy < 0) {
        cy = 0;
    }
    if (cx >= chroma_w) {
        cx = chroma_w - 1;
    }
    if (cy >= height / 2) {
        cy = height / 2 - 1;
    }
    if (pixel_format == ONEKVM_VIDEO_PIXEL_YUV420P) {
        *u = chroma[cy * chroma_w + cx];
        *v = chroma[chroma_w * (height / 2) + cy * chroma_w + cx];
        return;
    }
    {
        const uint8_t *uv = chroma + (size_t)cy * (size_t)width + (size_t)cx * 2u;
        if (pixel_format == ONEKVM_VIDEO_PIXEL_NV21) {
            *v = uv[0];
            *u = uv[1];
        } else {
            *u = uv[0];
            *v = uv[1];
        }
    }
}

static void scale_quant(const uint8_t *std, uint8_t *out, int quality)
{
    int i;
    int s = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (i = 0; i < 64; i++) {
        int v = (std[i] * s + 50) / 100;
        if (v < 1) {
            v = 1;
        }
        if (v > 255) {
            v = 255;
        }
        out[i] = (uint8_t)v;
    }
}

int32_t onekvm_jpeg_encode_yuv(uint32_t pixel_format, const uint8_t *yuv, int width,
                               int height, int quality, uint8_t *out, size_t capacity,
                               size_t *written, char *error, uint32_t error_capacity)
{
    struct bit_writer w = {out, capacity, 0, 0, 0, 0};
    struct huff dc_y;
    struct huff ac_y;
    struct huff dc_c;
    struct huff ac_c;
    uint8_t qy[64];
    uint8_t qc[64];
    int16_t pred_y = 0;
    int16_t pred_u = 0;
    int16_t pred_v = 0;
    int mx;
    int my;
    size_t need;

    if (written != NULL) {
        *written = 0;
    }
    if (yuv == NULL || out == NULL || width < 2 || height < 2 || (width & 1) || (height & 1) ||
        (pixel_format != ONEKVM_VIDEO_PIXEL_YUV420P && pixel_format != ONEKVM_VIDEO_PIXEL_NV12 &&
         pixel_format != ONEKVM_VIDEO_PIXEL_NV21)) {
        onekvm_set_error(error, error_capacity, "invalid JPEG snapshot frame");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    need = onekvm_yuv420_size(width, height);
    if (need == 0) {
        onekvm_set_error(error, error_capacity, "invalid JPEG snapshot geometry");
        return ONEKVM_VIDEO_RESOURCE_INVALID;
    }
    if (quality < 1) {
        quality = 1;
    }
    if (quality > 100) {
        quality = 100;
    }
    scale_quant(kStdLumQuant, qy, quality);
    scale_quant(kStdChrQuant, qc, quality);
    build_huff(&dc_y, kDcLumBits, kDcLumVal, 12);
    build_huff(&ac_y, kAcLumBits, kAcLumVal, 162);
    build_huff(&dc_c, kDcChrBits, kDcChrVal, 12);
    build_huff(&ac_c, kAcChrBits, kAcChrVal, 162);

#define PUT16(v)                                                                                   \
    do {                                                                                           \
        if (put_byte(&w, (uint8_t)((v) >> 8)) != 0 || put_byte(&w, (uint8_t)(v)) != 0) {           \
            onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");          \
            return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;                                         \
        }                                                                                          \
    } while (0)

    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xd8) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xdb) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(67);
    if (put_byte(&w, 0) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 0; i < 64; i++) {
            if (put_byte(&w, qy[kZigZag[i]]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xdb) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(67);
    if (put_byte(&w, 1) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 0; i < 64; i++) {
            if (put_byte(&w, qc[kZigZag[i]]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xc0) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(17);
    if (put_byte(&w, 8) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16((uint16_t)height);
    PUT16((uint16_t)width);
    if (put_byte(&w, 3) != 0 || put_byte(&w, 1) != 0 || put_byte(&w, 0x22) != 0 ||
        put_byte(&w, 0) != 0 || put_byte(&w, 2) != 0 || put_byte(&w, 0x11) != 0 ||
        put_byte(&w, 1) != 0 || put_byte(&w, 3) != 0 || put_byte(&w, 0x11) != 0 ||
        put_byte(&w, 1) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xc4) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(0x1f);
    if (put_byte(&w, 0x00) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 1; i <= 16; i++) {
            if (put_byte(&w, kDcLumBits[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
        for (i = 0; i < 12; i++) {
            if (put_byte(&w, kDcLumVal[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xc4) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(0xb5);
    if (put_byte(&w, 0x10) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 1; i <= 16; i++) {
            if (put_byte(&w, kAcLumBits[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
        for (i = 0; i < 162; i++) {
            if (put_byte(&w, kAcLumVal[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xc4) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(0x1f);
    if (put_byte(&w, 0x01) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 1; i <= 16; i++) {
            if (put_byte(&w, kDcChrBits[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
        for (i = 0; i < 12; i++) {
            if (put_byte(&w, kDcChrVal[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xc4) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(0xb5);
    if (put_byte(&w, 0x11) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    {
        int i;
        for (i = 1; i <= 16; i++) {
            if (put_byte(&w, kAcChrBits[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
        for (i = 0; i < 162; i++) {
            if (put_byte(&w, kAcChrVal[i]) != 0) {
                onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
            }
        }
    }
    if (put_byte(&w, 0xff) != 0 || put_byte(&w, 0xda) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    PUT16(12);
    if (put_byte(&w, 3) != 0 || put_byte(&w, 1) != 0 || put_byte(&w, 0x00) != 0 ||
        put_byte(&w, 2) != 0 || put_byte(&w, 0x11) != 0 || put_byte(&w, 3) != 0 ||
        put_byte(&w, 0x11) != 0 || put_byte(&w, 0) != 0 || put_byte(&w, 63) != 0 ||
        put_byte(&w, 0) != 0) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }

    for (my = 0; my < height; my += 16) {
        for (mx = 0; mx < width; mx += 16) {
            int by;
            int bx;
            for (by = 0; by < 16; by += 8) {
                for (bx = 0; bx < 16; bx += 8) {
                    int16_t block[64];
                    int y;
                    int x;
                    for (y = 0; y < 8; y++) {
                        for (x = 0; x < 8; x++) {
                            block[y * 8 + x] =
                                (int16_t)sample_y(yuv, width, height, mx + bx + x, my + by + y) -
                                128;
                        }
                    }
                    if (encode_block(&w, block, qy, &dc_y, &ac_y, &pred_y) != 0) {
                        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
                    }
                }
            }
            {
                int16_t ublock[64];
                int16_t vblock[64];
                int y;
                int x;
                for (y = 0; y < 8; y++) {
                    for (x = 0; x < 8; x++) {
                        uint8_t u;
                        uint8_t v;
                        sample_uv(pixel_format, yuv, width, height, mx + x * 2, my + y * 2, &u, &v);
                        ublock[y * 8 + x] = (int16_t)u - 128;
                        vblock[y * 8 + x] = (int16_t)v - 128;
                    }
                }
                if (encode_block(&w, ublock, qc, &dc_c, &ac_c, &pred_u) != 0 ||
                    encode_block(&w, vblock, qc, &dc_c, &ac_c, &pred_v) != 0) {
                    onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
                    return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
                }
            }
        }
    }
    if (flush_bits(&w) != 0 || put_byte(&w, 0xff) != 0 || put_byte(&w, 0xd9) != 0 || w.overflow) {
        onekvm_set_error(error, error_capacity, "JPEG snapshot buffer is too small");
        return ONEKVM_VIDEO_RESOURCE_BUFFER_TOO_SMALL;
    }
    if (written != NULL) {
        *written = w.used;
    }
    return ONEKVM_VIDEO_RESOURCE_OK;
#undef PUT16
}
