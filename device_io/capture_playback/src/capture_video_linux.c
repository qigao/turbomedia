/**
 * Linux Video Capture Implementation
 *
 * Exact native camera modes through V4L2.
 */
#include <turbomedia/capture.h>
#include "capture_video_backend.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <dirent.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/videodev2.h>
#include <libyuv/convert.h>

/* =============================================================================
 * Backend Type Enumeration
 * ============================================================================= */

typedef struct {
    int fd;
    char path[256];
} linux_video_device_ctx_t;

/* =============================================================================
 * Common Helpers
 * ============================================================================= */

static uint64_t get_timestamp_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

/* =============================================================================
 * V4L2 Backend Implementation
 * ============================================================================= */

#define V4L2_BUFFER_COUNT   4
#define V4L2_POLL_TIMEOUT   1000  /* ms */

typedef struct {
    void *start;
    size_t length;
} v4l2_buffer_t;

typedef struct {
    int fd;
    v4l2_buffer_t *buffers;
    int buffer_count;

    pthread_t capture_thread;
    atomic_int running;

    int width;
    int height;
    int framerate;
    int format;  /* turbo format: 0=I420, 1=NV12, 2=RGB24, 3=BGRA */
    uint32_t v4l2_pixfmt;  /* V4L2 pixel format */

    /* Conversion buffer if needed */
    uint8_t *convert_buf;
    size_t convert_buf_size;

    /* Parent capture */
    capture_t *capture;
} v4l2_ctx_t;

static int xioctl(int fd, unsigned long request, void *arg) {
    int r;
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

static int v4l2_pixfmt_to_format(uint32_t pixfmt) {
    switch (pixfmt) {
        case V4L2_PIX_FMT_YUV420:
        case V4L2_PIX_FMT_YUYV:
            return SALTS_VIDEO_CAPTURE_FORMAT_I420;
        case V4L2_PIX_FMT_NV12:
            return SALTS_VIDEO_CAPTURE_FORMAT_NV12;
        case V4L2_PIX_FMT_RGB24:
            return SALTS_VIDEO_CAPTURE_FORMAT_RGB24;
        case V4L2_PIX_FMT_BGR32:
            return SALTS_VIDEO_CAPTURE_FORMAT_BGRA;
        case V4L2_PIX_FMT_MJPEG:
        case V4L2_PIX_FMT_JPEG:
            return SALTS_VIDEO_CAPTURE_FORMAT_MJPEG;
        default:
            return -1;
    }
}

static uint64_t v4l2_mode_id(uint32_t format_index,
                             uint32_t size_index,
                             uint32_t interval_index) {
    return ((uint64_t)format_index << 32) |
           ((uint64_t)size_index << 16) |
           interval_index;
}

static int v4l2_read_mode(int fd,
                          uint64_t mode_id,
                          video_native_mode_t *mode,
                          uint32_t *out_pixfmt) {
    uint32_t format_index = (uint32_t)(mode_id >> 32);
    uint32_t size_index = (uint32_t)((mode_id >> 16) & 0xffffu);
    uint32_t interval_index = (uint32_t)(mode_id & 0xffffu);
    struct v4l2_fmtdesc format_desc = {0};
    struct v4l2_frmsizeenum frame_size = {0};
    struct v4l2_frmivalenum frame_interval = {0};
    int format;

    if (!mode || format_index > 0xffffu) return SALTS_CAPTURE_ERR_FORMAT;

    format_desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    format_desc.index = format_index;
    if (xioctl(fd, VIDIOC_ENUM_FMT, &format_desc) == -1) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    format = v4l2_pixfmt_to_format(format_desc.pixelformat);
    if (format < 0) return SALTS_CAPTURE_ERR_UNSUPPORTED;

    frame_size.index = size_index;
    frame_size.pixel_format = format_desc.pixelformat;
    if (xioctl(fd, VIDIOC_ENUM_FRAMESIZES, &frame_size) == -1 ||
        frame_size.type != V4L2_FRMSIZE_TYPE_DISCRETE) {
        return SALTS_CAPTURE_ERR_UNSUPPORTED;
    }

    frame_interval.index = interval_index;
    frame_interval.pixel_format = format_desc.pixelformat;
    frame_interval.width = frame_size.discrete.width;
    frame_interval.height = frame_size.discrete.height;
    if (xioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &frame_interval) == -1 ||
        frame_interval.type != V4L2_FRMIVAL_TYPE_DISCRETE ||
        frame_interval.discrete.numerator == 0 ||
        frame_interval.discrete.denominator == 0) {
        return SALTS_CAPTURE_ERR_UNSUPPORTED;
    }

    mode->width = (int)frame_size.discrete.width;
    mode->height = (int)frame_size.discrete.height;
    mode->framerate_numerator = frame_interval.discrete.denominator;
    mode->framerate_denominator = frame_interval.discrete.numerator;
    mode->format = format;
    mode->mode_id = mode_id;
    if (out_pixfmt) *out_pixfmt = format_desc.pixelformat;
    return SALTS_CAPTURE_OK;
}

static int video_native_modes_equal(const video_native_mode_t *lhs,
                                    const video_native_mode_t *rhs) {
    return lhs->width == rhs->width && lhs->height == rhs->height &&
           lhs->framerate_numerator == rhs->framerate_numerator &&
           lhs->framerate_denominator == rhs->framerate_denominator &&
           lhs->format == rhs->format && lhs->mode_id == rhs->mode_id;
}

static int v4l2_min_frame_bytes(uint32_t pixfmt, int width, int height,
                                size_t *out_min_bytes) {
    size_t w, h, pixels;
    if (width <= 0 || height <= 0 || !out_min_bytes) return -1;
    w = (size_t)width;
    h = (size_t)height;
    if (w > SIZE_MAX / h) return -1;
    pixels = w * h;

    switch (pixfmt) {
        case V4L2_PIX_FMT_YUV420:
        case V4L2_PIX_FMT_NV12:
            if (pixels > SIZE_MAX - pixels / 2u) return -1;
            *out_min_bytes = pixels + pixels / 2u;
            return 0;
        case V4L2_PIX_FMT_YUYV:
            if (pixels > SIZE_MAX / 2u) return -1;
            *out_min_bytes = pixels * 2u;
            return 0;
        case V4L2_PIX_FMT_RGB24:
            if (pixels > SIZE_MAX / 3u) return -1;
            *out_min_bytes = pixels * 3u;
            return 0;
        case V4L2_PIX_FMT_BGR32:
            if (pixels > SIZE_MAX / 4u) return -1;
            *out_min_bytes = pixels * 4u;
            return 0;
        case V4L2_PIX_FMT_MJPEG:
        case V4L2_PIX_FMT_JPEG:
            *out_min_bytes = 1u;
            return 0;
        default:
            return -1;
    }
}

static int v4l2_init_mmap(v4l2_ctx_t *ctx) {
    struct v4l2_requestbuffers req = {0};
    req.count = V4L2_BUFFER_COUNT;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(ctx->fd, VIDIOC_REQBUFS, &req) == -1) {
        return -1;
    }

    if (req.count < 2) {
        return -1;
    }

    ctx->buffers = calloc(req.count, sizeof(v4l2_buffer_t));
    if (!ctx->buffers) {
        return -1;
    }
    ctx->buffer_count = req.count;

    for (int i = 0; i < (int)req.count; i++) {
        struct v4l2_buffer buf = {0};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (xioctl(ctx->fd, VIDIOC_QUERYBUF, &buf) == -1) {
            return -1;
        }

        ctx->buffers[i].length = buf.length;
        ctx->buffers[i].start = mmap(NULL, buf.length,
                                      PROT_READ | PROT_WRITE,
                                      MAP_SHARED, ctx->fd, buf.m.offset);

        if (ctx->buffers[i].start == MAP_FAILED) {
            return -1;
        }
    }

    return 0;
}

static void v4l2_cleanup_mmap(v4l2_ctx_t *ctx) {
    if (ctx->buffers) {
        for (int i = 0; i < ctx->buffer_count; i++) {
            if (ctx->buffers[i].start && ctx->buffers[i].start != MAP_FAILED) {
                munmap(ctx->buffers[i].start, ctx->buffers[i].length);
            }
        }
        free(ctx->buffers);
        ctx->buffers = NULL;
    }
}

static void *v4l2_capture_thread(void *arg) {
    v4l2_ctx_t *ctx = (v4l2_ctx_t *)arg;
    capture_t *capture = ctx->capture;

    struct pollfd pfd = {
        .fd = ctx->fd,
        .events = POLLIN
    };

    while (atomic_load_explicit(&ctx->running, memory_order_acquire)) {
        int ret = poll(&pfd, 1, V4L2_POLL_TIMEOUT);
        if (ret <= 0) {
            if (ret == 0) continue;  /* Timeout */
            if (errno == EINTR) continue;
            break;  /* Error */
        }

        struct v4l2_buffer buf = {0};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;

        if (xioctl(ctx->fd, VIDIOC_DQBUF, &buf) == -1) {
            if (errno == EAGAIN) continue;
            break;
        }

        /* Get frame data */
        if (buf.index >= (uint32_t)ctx->buffer_count ||
            buf.bytesused > ctx->buffers[buf.index].length) {
            break;
        }

        size_t min_bytes = 0u;
        if ((buf.flags & V4L2_BUF_FLAG_ERROR) != 0u ||
            v4l2_min_frame_bytes(ctx->v4l2_pixfmt, ctx->width, ctx->height,
                                 &min_bytes) != 0 ||
            (size_t)buf.bytesused < min_bytes) {
            if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) == -1) {
                break;
            }
            continue;
        }

        uint8_t *frame_data = ctx->buffers[buf.index].start;
        size_t frame_len = (ctx->format == SALTS_VIDEO_CAPTURE_FORMAT_MJPEG)
                               ? (size_t)buf.bytesused
                               : min_bytes;

        /* Convert YUYV to I420 using libyuv SIMD if needed */
        if (ctx->v4l2_pixfmt == V4L2_PIX_FMT_YUYV &&
            ctx->format == SALTS_VIDEO_CAPTURE_FORMAT_I420) {
            if (!ctx->convert_buf) {
                if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) == -1) break;
                continue;
            }
            size_t y_size = (size_t)ctx->width * (size_t)ctx->height;
            uint8_t *dst_y = ctx->convert_buf;
            uint8_t *dst_u = dst_y + y_size;
            uint8_t *dst_v = dst_u + y_size / 4u;
            if (YUY2ToI420(frame_data, ctx->width * 2,
                           dst_y, ctx->width,
                           dst_u, ctx->width / 2,
                           dst_v, ctx->width / 2,
                           ctx->width, ctx->height) != 0) {
                if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) == -1) break;
                continue;
            }
            frame_data = ctx->convert_buf;
            frame_len = ctx->convert_buf_size;
        }

        uint64_t timestamp = get_timestamp_us();

        /* Deliver frame */
        if (capture->video_cb) {
            capture->video_cb(capture, frame_data, frame_len,
                              ctx->width, ctx->height,
                              timestamp, capture->user_data);
        }

        /* Re-queue buffer */
        if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) == -1) {
            break;
        }
    }

    return NULL;
}

static int v4l2_backend_init_exact(
    capture_t *capture,
    const char *device,
    const video_native_mode_t *mode) {
    video_native_mode_t actual_mode;
    uint32_t pixfmt = 0;

    int fd = open(device, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }

    /* Check capabilities */
    struct v4l2_capability cap;
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) {
        close(fd);
        return -1;
    }

    uint32_t capabilities =
        (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
            ? cap.device_caps
            : cap.capabilities;
    if (!(capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        close(fd);
        return -1;
    }

    if (!(capabilities & V4L2_CAP_STREAMING)) {
        close(fd);
        return -1;
    }

    if (v4l2_read_mode(fd, mode->mode_id, &actual_mode, &pixfmt) !=
            SALTS_CAPTURE_OK ||
        !video_native_modes_equal(&actual_mode, mode)) {
        close(fd);
        return -1;
    }

    v4l2_ctx_t *ctx = calloc(1, sizeof(v4l2_ctx_t));
    if (!ctx) {
        close(fd);
        return -1;
    }

    atomic_init(&ctx->running, 0);
    capture->platform_ctx = ctx;
    ctx->capture = capture;
    ctx->fd = fd;
    ctx->width = mode->width;
    ctx->height = mode->height;
    ctx->framerate = (int)(((uint64_t)mode->framerate_numerator +
                            mode->framerate_denominator / 2u) /
                           mode->framerate_denominator);
    ctx->format = mode->format;

    /* Set format */
    struct v4l2_format fmt = {0};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = ctx->width;
    fmt.fmt.pix.height = ctx->height;
    fmt.fmt.pix.pixelformat = pixfmt;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (xioctl(fd, VIDIOC_S_FMT, &fmt) == -1 ||
        fmt.fmt.pix.pixelformat != pixfmt ||
        fmt.fmt.pix.width != (uint32_t)ctx->width ||
        fmt.fmt.pix.height != (uint32_t)ctx->height) {
        goto error;
    }

    ctx->v4l2_pixfmt = fmt.fmt.pix.pixelformat;
    ctx->width = fmt.fmt.pix.width;
    ctx->height = fmt.fmt.pix.height;

    /* Allocate conversion buffer if YUYV and we want I420 */
    if (ctx->v4l2_pixfmt == V4L2_PIX_FMT_YUYV && ctx->format == 0) {
        size_t pixels;
        if ((ctx->width & 1) != 0 || (ctx->height & 1) != 0 ||
            (size_t)ctx->width > SIZE_MAX / (size_t)ctx->height) {
            goto error;
        }
        pixels = (size_t)ctx->width * (size_t)ctx->height;
        if (pixels > SIZE_MAX - pixels / 2u) goto error;
        ctx->convert_buf_size = pixels + pixels / 2u;
        ctx->convert_buf = malloc(ctx->convert_buf_size);
        if (!ctx->convert_buf) {
            goto error;
        }
    }

    /* Set framerate */
    struct v4l2_streamparm parm = {0};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = mode->framerate_denominator;
    parm.parm.capture.timeperframe.denominator = mode->framerate_numerator;
    if (xioctl(fd, VIDIOC_S_PARM, &parm) == -1 ||
        parm.parm.capture.timeperframe.numerator == 0 ||
        parm.parm.capture.timeperframe.denominator == 0 ||
        (uint64_t)parm.parm.capture.timeperframe.denominator *
                mode->framerate_denominator !=
            (uint64_t)mode->framerate_numerator *
                parm.parm.capture.timeperframe.numerator) {
        goto error;
    }

    /* Initialize mmap buffers */
    if (v4l2_init_mmap(ctx) != 0) {
        goto error;
    }

    return 0;

error:
    v4l2_cleanup_mmap(ctx);
    if (ctx->convert_buf) free(ctx->convert_buf);
    free(ctx);
    close(fd);
    capture->platform_ctx = NULL;
    return -1;
}

static int v4l2_backend_start(capture_t *capture) {
    if (!capture || !capture->platform_ctx) return -1;
    v4l2_ctx_t *ctx = (v4l2_ctx_t *)capture->platform_ctx;

    /* Queue all buffers */
    for (int i = 0; i < ctx->buffer_count; i++) {
        struct v4l2_buffer buf = {0};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (xioctl(ctx->fd, VIDIOC_QBUF, &buf) == -1) {
            return -1;
        }
    }

    /* Start streaming */
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(ctx->fd, VIDIOC_STREAMON, &type) == -1) {
        return -1;
    }

    atomic_store_explicit(&ctx->running, 1, memory_order_release);

    if (pthread_create(&ctx->capture_thread, NULL,
                       v4l2_capture_thread, ctx) != 0) {
        atomic_store_explicit(&ctx->running, 0, memory_order_release);
        xioctl(ctx->fd, VIDIOC_STREAMOFF, &type);
        return -1;
    }

    return 0;
}

static void v4l2_backend_stop(capture_t *capture) {
    if (!capture || !capture->platform_ctx) return;
    v4l2_ctx_t *ctx = (v4l2_ctx_t *)capture->platform_ctx;

    if (atomic_exchange_explicit(&ctx->running, 0, memory_order_acq_rel)) {
        pthread_join(ctx->capture_thread, NULL);

        enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(ctx->fd, VIDIOC_STREAMOFF, &type);
    }
}

static void v4l2_backend_destroy(capture_t *capture) {
    if (!capture || !capture->platform_ctx) return;

    v4l2_backend_stop(capture);

    v4l2_ctx_t *ctx = (v4l2_ctx_t *)capture->platform_ctx;
    v4l2_cleanup_mmap(ctx);
    if (ctx->convert_buf) free(ctx->convert_buf);
    if (ctx->fd >= 0) close(ctx->fd);
    free(ctx);
    capture->platform_ctx = NULL;
}

/* =============================================================================
 * Device Enumeration (V4L2-based for compatibility)
 * ============================================================================= */

int capture_list_video_devices(capture_device_t *devices, int max_count) {
    if (!devices || max_count <= 0) return -1;

    int count = 0;
    char path[64];

    for (int i = 0; i < 64 && count < max_count; i++) {
        snprintf(path, sizeof(path), "/dev/video%d", i);

        int fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;

        struct v4l2_capability cap;
        if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            uint32_t capabilities =
                (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                    ? cap.device_caps
                    : cap.capabilities;
            /* Check if it's a video capture device */
            if (capabilities & V4L2_CAP_VIDEO_CAPTURE) {
                capture_device_t *dev = &devices[count];
                memset(dev, 0, sizeof(*dev));

                dev->index = count;
                dev->type = SALTS_CAPTURE_TYPE_VIDEO;
                dev->is_default = (count == 0) ? 1 : 0;

                snprintf(dev->name, sizeof(dev->name), "%s", cap.card);
                snprintf(dev->id, sizeof(dev->id), "/dev/video%d", i);

                count++;
            }
        }

        close(fd);
    }

    return count;
}

static int linux_video_device_open(const char *device_id, void **backend_ctx) {
    const char *path = (device_id && device_id[0]) ? device_id : "/dev/video0";
    linux_video_device_ctx_t *ctx;
    struct v4l2_capability cap = {0};
    int fd;

    if (!backend_ctx || strlen(path) >= sizeof(ctx->path)) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }
    *backend_ctx = NULL;

    fd = open(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) return SALTS_CAPTURE_ERR_DEVICE;
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) {
        close(fd);
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    uint32_t capabilities =
        (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
            ? cap.device_caps
            : cap.capabilities;
    if (!(capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
        !(capabilities & V4L2_CAP_STREAMING)) {
        close(fd);
        return SALTS_CAPTURE_ERR_DEVICE;
    }

    ctx = (linux_video_device_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        close(fd);
        return SALTS_CAPTURE_ERR_NOMEM;
    }
    ctx->fd = fd;
    memcpy(ctx->path, path, strlen(path) + 1);
    *backend_ctx = ctx;
    return SALTS_CAPTURE_OK;
}

static void linux_video_device_close(void *backend_ctx) {
    linux_video_device_ctx_t *ctx = (linux_video_device_ctx_t *)backend_ctx;
    if (!ctx) return;
    if (ctx->fd >= 0) close(ctx->fd);
    free(ctx);
}

static int linux_video_device_list_modes(
    void *backend_ctx,
    int standard_fps_only,
    video_native_mode_t *modes,
    size_t capacity,
    size_t *out_count) {
    linux_video_device_ctx_t *ctx = (linux_video_device_ctx_t *)backend_ctx;
    size_t count = 0;

    if (!ctx || !modes || capacity == 0 || !out_count) {
        return SALTS_CAPTURE_ERR_FORMAT;
    }
    memset(modes, 0, sizeof(*modes) * capacity);

    for (uint32_t format_index = 0; format_index < 0x10000u; ++format_index) {
        struct v4l2_fmtdesc format_desc = {0};
        int format;

        format_desc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        format_desc.index = format_index;
        if (xioctl(ctx->fd, VIDIOC_ENUM_FMT, &format_desc) == -1) break;
        format = v4l2_pixfmt_to_format(format_desc.pixelformat);
        if (format < 0) continue;

        for (uint32_t size_index = 0; size_index < 0x10000u; ++size_index) {
            struct v4l2_frmsizeenum frame_size = {0};

            frame_size.index = size_index;
            frame_size.pixel_format = format_desc.pixelformat;
            if (xioctl(ctx->fd, VIDIOC_ENUM_FRAMESIZES, &frame_size) == -1) break;
            if (frame_size.type != V4L2_FRMSIZE_TYPE_DISCRETE) continue;

            for (uint32_t interval_index = 0;
                 interval_index < 0x10000u;
                 ++interval_index) {
                struct v4l2_frmivalenum interval = {0};
                video_native_mode_t *mode;

                interval.index = interval_index;
                interval.pixel_format = format_desc.pixelformat;
                interval.width = frame_size.discrete.width;
                interval.height = frame_size.discrete.height;
                if (xioctl(ctx->fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval) == -1) {
                    break;
                }
                if (interval.type != V4L2_FRMIVAL_TYPE_DISCRETE ||
                    interval.discrete.numerator == 0 ||
                    interval.discrete.denominator == 0) {
                    continue;
                }

                video_native_mode_t candidate = {0};
                candidate.width = (int)frame_size.discrete.width;
                candidate.height = (int)frame_size.discrete.height;
                candidate.framerate_numerator = interval.discrete.denominator;
                candidate.framerate_denominator = interval.discrete.numerator;
                candidate.format = format;
                candidate.mode_id = v4l2_mode_id(format_index, size_index,
                                                 interval_index);
                if (standard_fps_only && !video_mode_is_standard_fps(&candidate)) {
                    continue;
                }
                mode = &modes[count++];
                *mode = candidate;
                if (count == capacity) {
                    *out_count = count;
                    return SALTS_CAPTURE_OK;
                }
            }
        }
    }

    *out_count = count;
    return SALTS_CAPTURE_OK;
}

static int linux_video_device_create_capture(
    void *backend_ctx,
    const video_native_mode_t *mode,
    capture_t **out_capture) {
    linux_video_device_ctx_t *device =
        (linux_video_device_ctx_t *)backend_ctx;
    capture_t *capture;

    if (!device || !mode || !out_capture) return SALTS_CAPTURE_ERR_FORMAT;
    *out_capture = NULL;
    capture = (capture_t *)calloc(1, sizeof(*capture));
    if (!capture) return SALTS_CAPTURE_ERR_NOMEM;
    capture->type = SALTS_CAPTURE_TYPE_VIDEO;
    capture->state = SALTS_CAPTURE_STATE_STOPPED;

    if (v4l2_backend_init_exact(capture, device->path, mode) != 0) {
        free(capture);
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    *out_capture = capture;
    return SALTS_CAPTURE_OK;
}

const video_backend_ops_t *video_platform_backend(void) {
    static const video_backend_ops_t ops = {
        linux_video_device_open,
        linux_video_device_close,
        linux_video_device_list_modes,
        linux_video_device_create_capture
    };
    return &ops;
}

void video_capture_set_callback(capture_t *capture,
                                       video_capture_cb cb,
                                       void *user_data) {
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO) return;
    capture->video_cb = cb;
    capture->user_data = user_data;
}

int video_capture_get_control_range(capture_t *capture,
                                           camera_control_t control,
                                           camera_control_range_t *range) {
    (void)control;
    if (!capture || !range || capture->type != SALTS_CAPTURE_TYPE_VIDEO ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    memset(range, 0, sizeof(*range));
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_set_control(capture_t *capture,
                                     camera_control_t control,
                                     int value) {
    (void)control;
    (void)value;
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_get_control(capture_t *capture,
                                     camera_control_t control,
                                     int *value) {
    (void)control;
    if (!capture || !value || capture->type != SALTS_CAPTURE_TYPE_VIDEO ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_set_crop(capture_t *capture,
                                  const video_crop_t *crop) {
    (void)crop;
    if (!capture || capture->type != SALTS_CAPTURE_TYPE_VIDEO ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

int video_capture_get_crop(capture_t *capture,
                                  video_crop_t *crop) {
    if (!capture || !crop || capture->type != SALTS_CAPTURE_TYPE_VIDEO ||
        !capture->platform_ctx) {
        return SALTS_CAPTURE_ERR_DEVICE;
    }
    memset(crop, 0, sizeof(*crop));
    return SALTS_CAPTURE_ERR_UNSUPPORTED;
}

/* =============================================================================
 * Platform Hooks - Dispatcher
 * ============================================================================= */

int v4l2_video_start(capture_t *capture) {
    return v4l2_backend_start(capture);
}

void v4l2_video_stop(capture_t *capture) {
    v4l2_backend_stop(capture);
}

void v4l2_video_destroy(capture_t *capture) {
    if (!capture) return;

    if (!capture->platform_ctx) {
        free(capture);
        return;
    }

    v4l2_backend_destroy(capture);
    free(capture);
}

#endif /* __linux__ && !__ANDROID__ */
