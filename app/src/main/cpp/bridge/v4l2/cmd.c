/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Translates incoming V4L2 IPC payloads per virtual node and provisions shared memory.
#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/mman.h>
#include <linux/memfd.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <dlfcn.h>
#include <errno.h>
#include <android/log.h>
#include <linux/videodev2.h>

#include "bridge/v4l2/v4l2.h"
#include "bridge/v4l2/internal.h"

#define TAG "vSouchi:V4L2Cmd"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#ifndef V4L2_PIX_FMT_MJPEG
#define V4L2_PIX_FMT_MJPEG v4l2_fourcc('M', 'J', 'P', 'G')
#endif
#ifndef V4L2_PIX_FMT_SRGGB16
#define V4L2_PIX_FMT_SRGGB16 v4l2_fourcc('R', 'G', '1', '6')
#endif

typedef struct {
    BridgeProviderChannel *channel;
    V4l2NodeContext *node;
    uint32_t subsystem_id;
    uint32_t node_index;
    uint32_t client_fd;
    uint32_t cmd;
    const uint8_t *payload;
    uint32_t payload_size;
    uint32_t kernel_version;
} V4l2CmdContext;

typedef int (*V4l2CmdHandlerFn)(const V4l2CmdContext *ctx);

typedef struct {
    uint32_t cmd;
    V4l2CmdHandlerFn handler;
} V4l2CmdHandlerEntry;

typedef struct V4l2ControlDescriptor {
    uint32_t id;
    uint32_t type;
    const char *name;
    int32_t minimum;
    int32_t maximum;
    int32_t step;
    uint32_t flags;
    int (*is_available)(const V4l2NodeContext *node);
    int32_t (*get_default)(const V4l2NodeContext *node);
    int (*get)(V4l2NodeContext *node, int32_t *out_val);
    int (*set)(V4l2NodeContext *node, int32_t *in_out_val);
} V4l2ControlDescriptor;

static void v4l2_send_reply(const V4l2CmdContext *ctx, int32_t status, const void *payload, uint32_t sz) {
    bridge_provider_send_reply(ctx->channel, ctx->subsystem_id, ctx->node_index,
                               ctx->client_fd, status, payload, sz);
}

static void v4l2_send_error(const V4l2CmdContext *ctx, int32_t error_code) {
    bridge_provider_send_error(ctx->channel, ctx->subsystem_id, ctx->node_index,
                               ctx->client_fd, error_code);
}

/* Tries Android's ASharedMemory first for zero-copy buffer sharing,
 * falling back to Linux memfd_create on older devices. */
static int create_shared_memory(const char *name, size_t size) {
    void *libandroid = dlopen("libandroid.so", RTLD_NOW);
    if (libandroid) {
        int (*ASharedMemory_create)(const char *, size_t) = dlsym(libandroid, "ASharedMemory_create");
        void (*ASharedMemory_setProt)(int, int) = dlsym(libandroid, "ASharedMemory_setProt");
        if (ASharedMemory_create && ASharedMemory_setProt) {
            int fd = ASharedMemory_create(name, size);
            if (fd >= 0) {
                ASharedMemory_setProt(fd, PROT_READ | PROT_WRITE);
                dlclose(libandroid);
                return fd;
            }
        }
        dlclose(libandroid);
    }
    int fd = (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) < 0) {
            close(fd);
            return -1;
        }
        return fd;
    }
    return -1;
}

static void v4l2_fill_ipc_format(IpcV4l2Format *fmt, uint32_t width, uint32_t height, uint32_t pixelformat) {
    fmt->width = width;
    fmt->height = height;
    fmt->pixelformat = pixelformat;
    fmt->field = V4L2_FIELD_NONE;

    switch (pixelformat) {
        case v4l2_fourcc('N', 'V', '1', '2'):
        case v4l2_fourcc('N', 'V', '2', '1'):
        case v4l2_fourcc('Y', 'U', '1', '2'):
        case v4l2_fourcc('Y', 'V', '1', '2'):
            fmt->bytesperline = width;
            fmt->sizeimage = (width * height * 3) / 2;
            break;

        case v4l2_fourcc('Y', 'U', 'Y', 'V'):
        case v4l2_fourcc('R', 'G', '1', '6'):
        case v4l2_fourcc('G', 'R', '1', '6'):
        case v4l2_fourcc('G', 'B', '1', '6'):
        case v4l2_fourcc('B', 'G', '1', '6'):
            fmt->bytesperline = width * 2;
            fmt->sizeimage = width * height * 2;
            break;

        case V4L2_PIX_FMT_MJPEG:
        default:
            fmt->bytesperline = 0; // Compressed bitstreams have no line stride
            fmt->sizeimage = width * height * 2; // Conservative buffer boundary
            break;
    }

    fmt->colorspace = get_correct_colorspace(width, height);
}

static void v4l2_negotiate_format(const V4l2NodeContext *node,
                                  uint32_t req_w, uint32_t req_h, uint32_t req_fmt,
                                  uint32_t *out_w, uint32_t *out_h, uint32_t *out_fmt, int *out_android_fmt) {
    const CameraProfile *cam = &node->profile;
    uint32_t chosen_fmt = 0;
    int chosen_android_fmt = 35;

    for (int i = 0; i < cam->supported_format_count; ++i) {
        if (cam->supported_formats[i].pixelformat == req_fmt) {
            chosen_fmt = req_fmt;
            chosen_android_fmt = cam->supported_formats[i].android_format;
            break;
        }
    }

    /* V4L2 spec: Drivers must silently override unsupported formats with a default, never return an error */
    if (chosen_fmt == 0) {
        chosen_fmt = (cam->supported_format_count > 0) ? cam->supported_formats[0].pixelformat : v4l2_fourcc('N', 'V', '1', '2');
        chosen_android_fmt = (cam->supported_format_count > 0) ? cam->supported_formats[0].android_format : 35;
    }

    if (cam->res_count == 0) {
        *out_w = req_w;
        *out_h = req_h;
        *out_fmt = chosen_fmt;
        *out_android_fmt = chosen_android_fmt;
        return;
    }

    /* Map requested client dimensions into sensor orientation space for matching */
    uint32_t target_sensor_w = is_node_rotated_90_270(node) ? req_h : req_w;
    uint32_t target_sensor_h = is_node_rotated_90_270(node) ? req_w : req_h;

    int chosen_idx = -1;
    uint32_t min_diff = UINT32_MAX;

    for (int i = 0; i < cam->res_count; ++i) {
        if (cam->resolutions[i].android_format == chosen_android_fmt) {
            if (cam->resolutions[i].width == target_sensor_w && cam->resolutions[i].height == target_sensor_h) {
                chosen_idx = i;
                break;
            }

            int dw = (int)cam->resolutions[i].width - (int)target_sensor_w;
            int dh = (int)cam->resolutions[i].height - (int)target_sensor_h;
            uint32_t diff = (uint32_t)(abs(dw) + abs(dh));

            if (diff < min_diff) {
                min_diff = diff;
                chosen_idx = i;
            }
        }
    }

    if (chosen_idx == -1) {
        chosen_idx = 0;
    }

    /* Transpose sensor dimensions back to client representation if rotated */
    if (is_node_rotated_90_270(node)) {
        *out_w = cam->resolutions[chosen_idx].height;
        *out_h = cam->resolutions[chosen_idx].width;
    } else {
        *out_w = cam->resolutions[chosen_idx].width;
        *out_h = cam->resolutions[chosen_idx].height;
    }
    *out_fmt = chosen_fmt;
    *out_android_fmt = chosen_android_fmt;
}

static int avail_always(const V4l2NodeContext *node) { (void)node; return 1; }
static int avail_exposure(const V4l2NodeContext *node) { return node->profile.has_exposure != 0; }
static int avail_focus(const V4l2NodeContext *node) { return node->profile.has_focus != 0; }

static int32_t def_zero(const V4l2NodeContext *node) { (void)node; return 0; }
static int32_t def_one(const V4l2NodeContext *node) { (void)node; return 1; }
static int32_t def_hflip(const V4l2NodeContext *node) { return node->profile.hflip; }
static int32_t def_exposure_abs(const V4l2NodeContext *node) { (void)node; return 156; }

static int ctrl_get_hflip(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_hflip; return 0; }
static int ctrl_set_hflip(V4l2NodeContext *node, int32_t *val) {
    if (*val < 0 || *val > 1) return -ERANGE;
    node->current_hflip = *val;
    return 0;
}

static int ctrl_get_vflip(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_vflip; return 0; }
static int ctrl_set_vflip(V4l2NodeContext *node, int32_t *val) {
    if (*val < 0 || *val > 1) return -ERANGE;
    node->current_vflip = *val;
    return 0;
}

static int ctrl_get_rotate(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_rotate; return 0; }
static int ctrl_set_rotate(V4l2NodeContext *node, int32_t *val) {
    if (node->is_streaming) return -EBUSY;
    if (*val < 0 || *val > 270) return -ERANGE;

    int rounded = ((*val + 45) / 90) * 90;
    if (rounded > 270) rounded = 270;

    int was_orthogonal = (node->current_rotate == 90 || node->current_rotate == 270);
    int now_orthogonal = (rounded == 90 || rounded == 270);
    if (was_orthogonal != now_orthogonal) {
        uint32_t tmp = node->current_width;
        node->current_width = node->current_height;
        node->current_height = tmp;
    }
    node->current_rotate = rounded;
    *val = rounded;
    return 0;
}

static int ctrl_get_exp_auto(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_exposure_auto; return 0; }
static int ctrl_set_exp_auto(V4l2NodeContext *node, int32_t *val) {
    if (*val < 0 || *val > 1) return -ERANGE;
    node->current_exposure_auto = *val;
    return 0;
}

static int ctrl_get_exp_abs(V4l2NodeContext *node, int32_t *out_val) {
    *out_val = node->current_exposure_abs ? node->current_exposure_abs : 156;
    return 0;
}
static int ctrl_set_exp_abs(V4l2NodeContext *node, int32_t *val) {
    if (*val < 1 || *val > 5000) return -ERANGE;
    node->current_exposure_abs = *val;
    return 0;
}

static int ctrl_get_focus_abs(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_focus_abs; return 0; }
static int ctrl_set_focus_abs(V4l2NodeContext *node, int32_t *val) {
    if (*val < 0 || *val > 100) return -ERANGE;
    node->current_focus_abs = *val;
    return 0;
}

static int ctrl_get_focus_auto(V4l2NodeContext *node, int32_t *out_val) { *out_val = node->current_focus_auto; return 0; }
static int ctrl_set_focus_auto(V4l2NodeContext *node, int32_t *val) {
    if (*val < 0 || *val > 1) return -ERANGE;
    node->current_focus_auto = *val;
    return 0;
}

static const V4l2ControlDescriptor kControlDescriptors[] = {
    {
        .id = V4L2_CID_USER_CLASS,
        .type = V4L2_CTRL_TYPE_CTRL_CLASS,
        .name = "User Controls",
        .flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_WRITE_ONLY,
        .is_available = avail_always,
        .get_default = def_zero,
    },
    {
        .id = V4L2_CID_HFLIP,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Horizontal Flip",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .is_available = avail_always,
        .get_default = def_hflip,
        .get = ctrl_get_hflip,
        .set = ctrl_set_hflip,
    },
    {
        .id = V4L2_CID_VFLIP,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Vertical Flip",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .is_available = avail_always,
        .get_default = def_zero,
        .get = ctrl_get_vflip,
        .set = ctrl_set_vflip,
    },
    {
        .id = V4L2_CID_ROTATE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Rotate",
        .minimum = 0,
        .maximum = 270,
        .step = 90,
        .is_available = avail_always,
        .get_default = def_zero,
        .get = ctrl_get_rotate,
        .set = ctrl_set_rotate,
    },
    {
        .id = V4L2_CID_CAMERA_CLASS,
        .type = V4L2_CTRL_TYPE_CTRL_CLASS,
        .name = "Camera Controls",
        .flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_WRITE_ONLY,
        .is_available = avail_always,
        .get_default = def_zero,
    },
    {
        .id = V4L2_CID_EXPOSURE_AUTO,
        .type = V4L2_CTRL_TYPE_MENU,
        .name = "Exposure, Auto",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .is_available = avail_exposure,
        .get_default = def_zero,
        .get = ctrl_get_exp_auto,
        .set = ctrl_set_exp_auto,
    },
    {
        .id = V4L2_CID_EXPOSURE_ABSOLUTE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Exposure (Absolute)",
        .minimum = 1,
        .maximum = 5000,
        .step = 1,
        .is_available = avail_exposure,
        .get_default = def_exposure_abs,
        .get = ctrl_get_exp_abs,
        .set = ctrl_set_exp_abs,
    },
    {
        .id = V4L2_CID_FOCUS_ABSOLUTE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Focus (Absolute)",
        .minimum = 0,
        .maximum = 100,
        .step = 1,
        .is_available = avail_focus,
        .get_default = def_zero,
        .get = ctrl_get_focus_abs,
        .set = ctrl_set_focus_abs,
    },
    {
        .id = V4L2_CID_FOCUS_AUTO,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Focus, Automatic",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .is_available = avail_focus,
        .get_default = def_one,
        .get = ctrl_get_focus_auto,
        .set = ctrl_set_focus_auto,
    },
};

#define CONTROL_DESCRIPTOR_COUNT (sizeof(kControlDescriptors) / sizeof(kControlDescriptors[0]))

static const V4l2ControlDescriptor *find_control_descriptor(const V4l2NodeContext *node, uint32_t ctrl_id) {
    for (size_t i = 0; i < CONTROL_DESCRIPTOR_COUNT; i++) {
        if (kControlDescriptors[i].id == ctrl_id &&
            (!kControlDescriptors[i].is_available || kControlDescriptors[i].is_available(node))) {
            return &kControlDescriptors[i];
        }
    }
    return NULL;
}

static int handle_get_caps(const V4l2CmdContext *ctx) {
    V4l2NodeContext *node = ctx->node;
    IpcV4l2Caps caps;
    memset(&caps, 0, sizeof(IpcV4l2Caps));
    snprintf(caps.driver, sizeof(caps.driver), "vsouchi");

    pthread_mutex_lock(&node->mutex);
    snprintf(caps.card, sizeof(caps.card), "%s", node->profile.name);
    snprintf(caps.bus_info, sizeof(caps.bus_info), "%s", node->profile.bus_info);
    pthread_mutex_unlock(&node->mutex);

    if ((ctx->kernel_version >> 16) >= 3) {
        caps.version = ctx->kernel_version;
    } else {
        caps.version = (((5) << 16) + ((10) << 8) + (0));
    }

    caps.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_EXT_PIX_FORMAT | V4L2_CAP_STREAMING;
    caps.capabilities = caps.device_caps | V4L2_CAP_DEVICE_CAPS;

    v4l2_send_reply(ctx, 0, &caps, sizeof(IpcV4l2Caps));
    return 0;
}

static int handle_enum_fmt(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2FmtDesc)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2FmtDesc req;
    memcpy(&req, ctx->payload, sizeof(req));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);
    if (req.index >= (uint32_t)node->profile.supported_format_count ||
        req.type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2FmtDesc reply;
    memset(&reply, 0, sizeof(IpcV4l2FmtDesc));
    reply.index = req.index;
    reply.type = req.type;
    reply.flags = node->profile.supported_formats[req.index].flags;
    reply.pixelformat = node->profile.supported_formats[req.index].pixelformat;
    snprintf(reply.description, sizeof(reply.description), "%s",
             node->profile.supported_formats[req.index].description);
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &reply, sizeof(IpcV4l2FmtDesc));
    return 0;
}

static int handle_g_fmt(const V4l2CmdContext *ctx) {
    V4l2NodeContext *node = ctx->node;
    IpcV4l2Format reply;
    memset(&reply, 0, sizeof(IpcV4l2Format));

    pthread_mutex_lock(&node->mutex);
    v4l2_fill_ipc_format(&reply, node->current_width, node->current_height, node->current_format);
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &reply, sizeof(IpcV4l2Format));
    return 0;
}

static int handle_set_or_try_fmt(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2Format)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2Format req_fmt;
    memcpy(&req_fmt, ctx->payload, sizeof(req_fmt));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    uint32_t best_w, best_h, best_fmt;
    int best_android_fmt;
    v4l2_negotiate_format(node, req_fmt.width, req_fmt.height, req_fmt.pixelformat,
                          &best_w, &best_h, &best_fmt, &best_android_fmt);

    if (ctx->cmd == CMD_S_FMT) {
        if (node->is_streaming) {
            pthread_mutex_unlock(&node->mutex);
            v4l2_send_error(ctx, EBUSY);
            return 0;
        }
        node->current_width = best_w;
        node->current_height = best_h;
        node->current_format = best_fmt;
        node->current_android_format = best_android_fmt;
        node->current_fps = get_max_fps_for_res(node, node->current_width, node->current_height);
    }

    IpcV4l2Format reply;
    memset(&reply, 0, sizeof(IpcV4l2Format));
    v4l2_fill_ipc_format(&reply, best_w, best_h, best_fmt);
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &reply, sizeof(IpcV4l2Format));
    return 0;
}

static int handle_enum_framesizes(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2FrmSizeEnum)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2FrmSizeEnum req;
    memcpy(&req, ctx->payload, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    int target_android_fmt = -1;
    for (int i = 0; i < node->profile.supported_format_count; i++) {
        if (node->profile.supported_formats[i].pixelformat == req.pixel_format) {
            target_android_fmt = node->profile.supported_formats[i].android_format;
            break;
        }
    }

    int match_count = 0;
    int found_idx = -1;
    for (int i = 0; i < node->profile.res_count; i++) {
        if (node->profile.resolutions[i].android_format == target_android_fmt) {
            if (match_count == (int)req.index) {
                found_idx = i;
                break;
            }
            match_count++;
        }
    }

    if (found_idx != -1) {
        if (is_node_rotated_90_270(node)) {
            req.width = node->profile.resolutions[found_idx].height;
            req.height = node->profile.resolutions[found_idx].width;
        } else {
            req.width = node->profile.resolutions[found_idx].width;
            req.height = node->profile.resolutions[found_idx].height;
        }
    } else {
        req.pixel_format = 0xFFFFFFFF;
        req.width = 0;
        req.height = 0;
    }
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &req, sizeof(IpcV4l2FrmSizeEnum));
    return 0;
}

static int handle_enum_frameintervals(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2FrmIvalEnum)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2FrmIvalEnum req;
    memcpy(&req, ctx->payload, sizeof(req));
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.fps_numerator = 0;

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    int target_android_fmt = -1;
    for (int i = 0; i < node->profile.supported_format_count; i++) {
        if (node->profile.supported_formats[i].pixelformat == req.pixel_format) {
            target_android_fmt = node->profile.supported_formats[i].android_format;
            break;
        }
    }

    uint32_t match_w = is_node_rotated_90_270(node) ? req.height : req.width;
    uint32_t match_h = is_node_rotated_90_270(node) ? req.width : req.height;

    for (int i = 0; i < node->profile.res_count; i++) {
        if (node->profile.resolutions[i].android_format == target_android_fmt &&
            node->profile.resolutions[i].width == match_w &&
            node->profile.resolutions[i].height == match_h) {
            if (req.index < node->profile.resolutions[i].fps_count) {
                req.fps_numerator = 1;
                req.fps_denominator = node->profile.resolutions[i].fps_list[req.index];
            }
            break;
        }
    }
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &req, sizeof(IpcV4l2FrmIvalEnum));
    return 0;
}

static int handle_cropcap(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2CropCap)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2CropCap crop;
    memcpy(&crop, ctx->payload, sizeof(crop));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);
    crop.bounds_left = 0;
    crop.bounds_top = 0;
    crop.bounds_width = (int32_t)node->current_width;
    crop.bounds_height = (int32_t)node->current_height;
    crop.defrect_left = 0;
    crop.defrect_top = 0;
    crop.defrect_width = (int32_t)node->current_width;
    crop.defrect_height = (int32_t)node->current_height;
    crop.pixelaspect_num = 1;
    crop.pixelaspect_denom = 1;
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &crop, sizeof(IpcV4l2CropCap));
    return 0;
}

static int handle_queryctrl(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(uint32_t)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    uint32_t req_id = 0;
    memcpy(&req_id, ctx->payload, sizeof(uint32_t));

    if ((req_id & V4L2_CTRL_FLAG_NEXT_COMPOUND) && !(req_id & V4L2_CTRL_FLAG_NEXT_CTRL)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    const V4l2ControlDescriptor *target = NULL;
    if (req_id & V4L2_CTRL_FLAG_NEXT_CTRL) {
        uint32_t start_id = req_id & 0x0fffffff;
        for (size_t i = 0; i < CONTROL_DESCRIPTOR_COUNT; i++) {
            if ((!kControlDescriptors[i].is_available || kControlDescriptors[i].is_available(node)) &&
                kControlDescriptors[i].id > start_id) {
                target = &kControlDescriptors[i];
                break;
            }
        }
    } else {
        target = find_control_descriptor(node, req_id);
    }

    if (!target) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    struct v4l2_queryctrl qc;
    memset(&qc, 0, sizeof(qc));
    qc.id = target->id;
    qc.type = target->type;
    snprintf((char *)qc.name, sizeof(qc.name), "%s", target->name);
    qc.minimum = target->minimum;
    qc.maximum = target->maximum;
    qc.step = target->step;
    qc.default_value = target->get_default ? target->get_default(node) : 0;
    qc.flags = target->flags;
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &qc, sizeof(struct v4l2_queryctrl));
    return 0;
}

static int handle_g_ctrl(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(uint32_t)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    uint32_t ctrl_id = 0;
    memcpy(&ctrl_id, ctx->payload, sizeof(uint32_t));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    const V4l2ControlDescriptor *desc = find_control_descriptor(node, ctrl_id);
    if (!desc || !desc->get) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcControlPayload resp = { .id = ctrl_id, .value = 0 };
    int rc = desc->get(node, &resp.value);
    pthread_mutex_unlock(&node->mutex);

    if (rc < 0) {
        v4l2_send_error(ctx, -rc);
        return 0;
    }

    v4l2_send_reply(ctx, 0, &resp, sizeof(resp));
    return 0;
}

static int handle_s_ctrl(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcControlPayload)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcControlPayload payload;
    memcpy(&payload, ctx->payload, sizeof(payload));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    const V4l2ControlDescriptor *desc = find_control_descriptor(node, payload.id);
    if (!desc || !desc->set) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    int rc = desc->set(node, &payload.value);
    if (rc < 0) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, -rc);
        return 0;
    }

    node->last_ctrl_id = (int)payload.id;
    node->last_ctrl_val = payload.value;
    int32_t ack = payload.value;
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &ack, sizeof(ack));
    return 4;
}

static int handle_get_or_set_parm(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2StreamParm)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2StreamParm req;
    memcpy(&req, ctx->payload, sizeof(req));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    if (ctx->cmd == CMD_S_PARM && req.fps_denominator > 0) {
        uint32_t requested_fps = req.fps_denominator;
        if (req.fps_numerator > 1) requested_fps = req.fps_denominator / req.fps_numerator;

        uint32_t max_fps = get_max_fps_for_res(node, node->current_width, node->current_height);
        if (requested_fps > max_fps) requested_fps = max_fps;
        // Prevent Android Image Signal Processor crashes caused by excessively slow frame requests
        if (requested_fps < 7) requested_fps = 7;

        node->current_fps = requested_fps;
    }

    req.fps_numerator = 1;
    req.fps_denominator = node->current_fps;
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &req, sizeof(IpcV4l2StreamParm));
    return 0;
}

static int handle_reqbufs(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2ReqBufs)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2ReqBufs req;
    memcpy(&req, ctx->payload, sizeof(req));

    V4l2NodeContext *node = ctx->node;
    v4l2_free_buffers(node);

    pthread_mutex_lock(&node->mutex);
    node->buffer_count = (req.count > MAX_BUFFERS) ? MAX_BUFFERS : req.count;
    uint32_t sz = v4l2_get_current_frame_size(node);

    for (uint32_t i = 0; i < node->buffer_count; i++) {
        node->buffer_fds[i] = create_shared_memory("vsouchi_frame", sz);
        node->buffer_lengths[i] = sz;
        node->buffer_bytesused[i] = 0;
        node->buffer_ptrs[i] = (node->buffer_fds[i] >= 0)
                ? mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, node->buffer_fds[i], 0)
                : NULL;
        node->buffer_state[i] = 0;
    }

    if (node->buffer_count > 0) {
        node->event_fd = eventfd(0, EFD_CLOEXEC | EFD_SEMAPHORE);
    }
    req.count = node->buffer_count;

    int total_fds = (int)node->buffer_count + (node->event_fd >= 0 ? 1 : 0);
    int send_fds[MAX_BUFFERS + 1];
    for (uint32_t i = 0; i < node->buffer_count; i++) {
        send_fds[i] = node->buffer_fds[i];
    }
    if (node->event_fd >= 0) {
        send_fds[node->buffer_count] = node->event_fd;
    }
    pthread_mutex_unlock(&node->mutex);

    bridge_provider_send_reply_fds(ctx->channel, ctx->subsystem_id, ctx->node_index,
                                   ctx->client_fd, 0, &req, sizeof(IpcV4l2ReqBufs),
                                   send_fds, total_fds);
    return 0;
}

static int handle_querybuf(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2Buffer)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2Buffer req;
    memcpy(&req, ctx->payload, sizeof(req));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    if (req.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || req.memory != V4L2_MEMORY_MMAP ||
        req.index >= node->buffer_count) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    req.length = node->buffer_lengths[req.index];
    req.offset = req.index * 0x1000000;

    uint32_t flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    if (node->buffer_state[req.index] == 1) flags |= V4L2_BUF_FLAG_QUEUED;
    else if (node->buffer_state[req.index] == 2) flags |= V4L2_BUF_FLAG_DONE;
    req.flags = flags;
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &req, sizeof(IpcV4l2Buffer));
    return 0;
}

static int handle_qbuf(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2Buffer)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2Buffer buf;
    memcpy(&buf, ctx->payload, sizeof(buf));

    V4l2NodeContext *node = ctx->node;
    pthread_mutex_lock(&node->mutex);

    if (buf.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || buf.memory != V4L2_MEMORY_MMAP ||
        buf.index >= node->buffer_count) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    if (node->buffer_state[buf.index] != 0) {
        pthread_mutex_unlock(&node->mutex);
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }
    node->buffer_state[buf.index] = 1;
    pthread_mutex_unlock(&node->mutex);

    buf.flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    v4l2_send_reply(ctx, 0, &buf, sizeof(IpcV4l2Buffer));
    return 0;
}

static int handle_stream_on_off(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(int)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    int type = 0;
    memcpy(&type, ctx->payload, sizeof(int));

    if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    V4l2NodeContext *node = ctx->node;
    int signal = 0;

    pthread_mutex_lock(&node->mutex);
    if (ctx->cmd == CMD_STREAMON) {
        /* V4L2 spec: reject streaming without allocated buffers */
        if (node->buffer_count == 0) {
            pthread_mutex_unlock(&node->mutex);
            v4l2_send_error(ctx, EINVAL);
            return 0;
        }

        /* Repeated STREAMON calls while already streaming must succeed as a no-op */
        if (node->is_streaming) {
            pthread_mutex_unlock(&node->mutex);
            char ack = 'A';
            v4l2_send_reply(ctx, 0, &ack, 1);
            return 0;
        }

        node->is_streaming = 1;
        node->frame_sequence = 0;

        if (node->event_fd >= 0) {
            struct pollfd pfd = { .fd = node->event_fd, .events = POLLIN };
            while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                uint64_t drain_val;
                ssize_t ignored = read(node->event_fd, &drain_val, sizeof(drain_val));
                (void)ignored;
            }
        }
        pthread_mutex_unlock(&node->mutex);

        int start_rc = v4l2_jni_notify_stream_on(node);
        if (start_rc < 0) {
            pthread_mutex_lock(&node->mutex);
            node->is_streaming = 0;
            pthread_cond_broadcast(&node->cond);
            pthread_mutex_unlock(&node->mutex);
            if (ctx->client_fd != 0) {
                v4l2_send_error(ctx, -start_rc);
            }
            return 0;
        }

        if (ctx->client_fd != 0) {
            char ack = 'A';
            v4l2_send_reply(ctx, 0, &ack, 1);
        }
        return 0;
    }

    node->is_streaming = 0;
    signal = 2;
    for (uint32_t i = 0; i < node->buffer_count; i++) {
        node->buffer_state[i] = 0;
    }
    if (node->event_fd >= 0) {
        uint64_t wake_val = 1;
        ssize_t ignored = write(node->event_fd, &wake_val, sizeof(wake_val));
        (void)ignored;
    }
    pthread_cond_broadcast(&node->cond);
    pthread_mutex_unlock(&node->mutex);

    if (ctx->client_fd != 0) {
        char ack = 'A';
        v4l2_send_reply(ctx, 0, &ack, 1);
    }
    return signal;
}

static int handle_poll(const V4l2CmdContext *ctx) {
    V4l2NodeContext *node = ctx->node;
    int ready = 0;

    pthread_mutex_lock(&node->mutex);
    for (uint32_t i = 0; i < node->buffer_count; i++) {
        if (node->buffer_state[i] == 2) {
            ready = 1;
            break;
        }
    }
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &ready, sizeof(int));
    return 0;
}

static int handle_disconnect(const V4l2CmdContext *ctx) {
    V4l2NodeContext *node = ctx->node;

    pthread_mutex_lock(&node->mutex);
    node->is_streaming = 0;
    pthread_cond_broadcast(&node->cond);
    pthread_mutex_unlock(&node->mutex);

    v4l2_free_buffers(node);

    if (ctx->client_fd != 0) {
        char ack[4] = {(char)0xDE, (char)0xAD, (char)0xBE, (char)0xEF};
        v4l2_send_reply(ctx, 0, ack, 4);
    }
    return 3;
}

static int handle_enum_input(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(IpcV4l2Input)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    IpcV4l2Input req;
    memcpy(&req, ctx->payload, sizeof(req));

    if (req.index != 0) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    V4l2NodeContext *node = ctx->node;
    IpcV4l2Input reply;
    memset(&reply, 0, sizeof(IpcV4l2Input));
    reply.index = 0;
    reply.type = V4L2_INPUT_TYPE_CAMERA;

    pthread_mutex_lock(&node->mutex);
    snprintf(reply.name, sizeof(reply.name), "%s", node->profile.name);
    pthread_mutex_unlock(&node->mutex);

    v4l2_send_reply(ctx, 0, &reply, sizeof(IpcV4l2Input));
    return 0;
}

static int handle_g_input(const V4l2CmdContext *ctx) {
    uint32_t active = 0;
    v4l2_send_reply(ctx, 0, &active, sizeof(uint32_t));
    return 0;
}

static int handle_s_input(const V4l2CmdContext *ctx) {
    if (!ctx->payload || ctx->payload_size < sizeof(uint32_t)) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    uint32_t target_idx = 0;
    memcpy(&target_idx, ctx->payload, sizeof(uint32_t));

    if (target_idx != 0) {
        v4l2_send_error(ctx, EINVAL);
        return 0;
    }

    int32_t ack = 0;
    v4l2_send_reply(ctx, 0, &ack, sizeof(ack));
    return 0;
}

static const V4l2CmdHandlerEntry kCmdHandlers[] = {
    { CMD_GET_CAPS,            handle_get_caps },
    { CMD_ENUM_FMT,            handle_enum_fmt },
    { CMD_G_FMT,               handle_g_fmt },
    { CMD_TRY_FMT,             handle_set_or_try_fmt },
    { CMD_S_FMT,               handle_set_or_try_fmt },
    { CMD_ENUM_FRAMESIZES,     handle_enum_framesizes },
    { CMD_ENUM_FRAMEINTERVALS, handle_enum_frameintervals },
    { CMD_CROPCAP,             handle_cropcap },
    { CMD_QUERYCTRL,           handle_queryctrl },
    { CMD_G_CTRL,              handle_g_ctrl },
    { CMD_S_CTRL,              handle_s_ctrl },
    { CMD_G_PARM,              handle_get_or_set_parm },
    { CMD_S_PARM,              handle_get_or_set_parm },
    { CMD_REQBUFS,             handle_reqbufs },
    { CMD_QUERYBUF,            handle_querybuf },
    { CMD_QBUF,                handle_qbuf },
    { CMD_STREAMON,            handle_stream_on_off },
    { CMD_STREAMOFF,           handle_stream_on_off },
    { CMD_POLL,                handle_poll },
    { CMD_DISCONNECT,          handle_disconnect },
    { CMD_ENUM_INPUT,          handle_enum_input },
    { CMD_G_INPUT,             handle_g_input },
    { CMD_S_INPUT,             handle_s_input },
};

int v4l2_is_supported_command(uint32_t cmd) {
    if (cmd == CMD_DQBUF) return 1;
    for (size_t i = 0; i < sizeof(kCmdHandlers) / sizeof(kCmdHandlers[0]); i++) {
        if (kCmdHandlers[i].cmd == cmd) {
            return 1;
        }
    }
    return 0;
}

int v4l2_handle_command(BridgeProviderChannel *channel, V4l2NodeContext *node,
                        const IpcOutboundHeader *hdr, const void *payload,
                        uint32_t kernel_version) {
    if (!channel || !node || !hdr) return -EINVAL;

    V4l2CmdContext ctx = {
        .channel        = channel,
        .node           = node,
        .subsystem_id   = hdr->subsystem_id,
        .node_index     = hdr->node_index,
        .client_fd      = hdr->client_fd,
        .cmd            = hdr->cmd,
        .payload        = (const uint8_t *)payload,
        .payload_size   = hdr->payload_size,
        .kernel_version = kernel_version,
    };

    for (size_t i = 0; i < sizeof(kCmdHandlers) / sizeof(kCmdHandlers[0]); i++) {
        if (kCmdHandlers[i].cmd == hdr->cmd) {
            return kCmdHandlers[i].handler(&ctx);
        }
    }

    v4l2_send_error(&ctx, ENOSYS);
    return 0;
}
