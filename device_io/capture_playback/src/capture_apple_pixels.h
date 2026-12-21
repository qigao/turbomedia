#ifndef SALTS_CAPTURE_APPLE_PIXELS_H
#define SALTS_CAPTURE_APPLE_PIXELS_H

#include <CoreVideo/CoreVideo.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t *data;
    size_t capacity;
} capture_pixel_storage_t;

static inline uint8_t *capture_pixel_reserve(capture_pixel_storage_t *storage,
                                             size_t size) {
    if (size > storage->capacity) {
        uint8_t *data = realloc(storage->data, size);
        if (!data) return NULL;
        storage->data = data;
        storage->capacity = size;
    }
    return storage->data;
}

static inline int capture_pixel_row_span(size_t stride, size_t row_bytes,
                                         size_t rows) {
    return rows != 0 && row_bytes != 0 && stride >= row_bytes &&
           (rows - 1) <= (SIZE_MAX - row_bytes) / stride;
}

/* The caller locks the pixel buffer and serializes access to its scratch
 * storage. The returned data is borrowed until unlock or the next copy. */
static inline const uint8_t *capture_pixel_bgra(
    CVPixelBufferRef pixel, capture_pixel_storage_t *storage, size_t *size) {
    size_t width = CVPixelBufferGetWidth(pixel);
    size_t height = CVPixelBufferGetHeight(pixel);
    if (width == 0 || height == 0 || width > INT_MAX || height > INT_MAX ||
        width > SIZE_MAX / 4 ||
        CVPixelBufferGetPixelFormatType(pixel) != kCVPixelFormatType_32BGRA) {
        return NULL;
    }

    size_t row_bytes = width * 4;
    size_t stride = CVPixelBufferGetBytesPerRow(pixel);
    const uint8_t *src = CVPixelBufferGetBaseAddress(pixel);
    if (!src || !capture_pixel_row_span(stride, row_bytes, height) ||
        (height - 1) * stride + row_bytes > CVPixelBufferGetDataSize(pixel)) {
        return NULL;
    }

    *size = row_bytes * height;
    if (stride == row_bytes) return src;

    uint8_t *dst = capture_pixel_reserve(storage, *size);
    if (!dst) return NULL;
    for (size_t row = 0; row < height; ++row) {
        memcpy(dst + row * row_bytes, src + row * stride, row_bytes);
    }
    return dst;
}

static inline const uint8_t *capture_pixel_nv12(
    CVPixelBufferRef pixel, capture_pixel_storage_t *storage, size_t *size) {
    size_t width = CVPixelBufferGetWidth(pixel);
    size_t height = CVPixelBufferGetHeight(pixel);
    OSType format = CVPixelBufferGetPixelFormatType(pixel);
    if (width == 0 || height == 0 || width > INT_MAX || height > INT_MAX ||
        (format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange &&
         format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) ||
        CVPixelBufferGetPlaneCount(pixel) != 2) {
        return NULL;
    }

    size_t uv_width = (width + 1) / 2;
    size_t uv_height = (height + 1) / 2;
    size_t uv_row_bytes = uv_width * 2;
    size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0);
    size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 1);
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixel, 0);
    const uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pixel, 1);
    if (!y || !uv ||
        CVPixelBufferGetWidthOfPlane(pixel, 0) != width ||
        CVPixelBufferGetHeightOfPlane(pixel, 0) != height ||
        CVPixelBufferGetWidthOfPlane(pixel, 1) != uv_width ||
        CVPixelBufferGetHeightOfPlane(pixel, 1) != uv_height ||
        !capture_pixel_row_span(y_stride, width, height) ||
        !capture_pixel_row_span(uv_stride, uv_row_bytes, uv_height)) {
        return NULL;
    }

    size_t y_size = width * height;
    if (uv_height > (SIZE_MAX - y_size) / uv_row_bytes) return NULL;

    *size = y_size + uv_row_bytes * uv_height;
    uint8_t *dst = capture_pixel_reserve(storage, *size);
    if (!dst) return NULL;
    for (size_t row = 0; row < height; ++row) {
        memcpy(dst + row * width, y + row * y_stride, width);
    }
    for (size_t row = 0; row < uv_height; ++row) {
        memcpy(dst + y_size + row * uv_row_bytes, uv + row * uv_stride,
               uv_row_bytes);
    }
    return dst;
}

#endif
