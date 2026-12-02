/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Translates incoming V4L2 IPC commands, manages format negotiation, and provisions shared memory.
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
#include <sys/socket.h>
#include <sys/uio.h>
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

// Externs mapped from jni.c
extern char g_bus_info[32];
extern int g_has_focus, g_has_exposure;
extern float g_min_focus_dist;
extern long g_min_exposure, g_max_exposure;
extern int g_current_focus_auto, g_current_focus_abs;
extern int g_current_exposure_auto, g_current_exposure_abs;
extern int g_last_ctrl_id, g_last_ctrl_val;
extern int g_sensor_orientation, g_sensor_hflip, g_sensor_vflip;

typedef struct {
    int socket_fd;
    uint32_t client_fd;
    uint32_t cmd;
    const char *device_name;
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
    int32_t default_value;
    const int *default_value_ptr;
    uint32_t flags;
    const int *availability_flag;
    int *value_ptr;
    int (*get)(const struct V4l2ControlDescriptor *desc, int32_t *out_val);
    int (*set)(const struct V4l2ControlDescriptor *desc, int32_t *in_out_val);
} V4l2ControlDescriptor;

// Bypasses standard malloc. Tries Android's ASharedMemory first for zero-copy buffer sharing,
// falling back to Linux memfd_create on older devices.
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
    int fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd >= 0) {
        ftruncate(fd, size);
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

static void v4l2_negotiate_format(uint32_t req_w, uint32_t req_h, uint32_t req_fmt,
                                  uint32_t *out_w, uint32_t *out_h, uint32_t *out_fmt, int *out_android_fmt) {
    uint32_t chosen_fmt = 0;
    int chosen_android_fmt = 35;

    for (int i = 0; i < g_supported_format_count; ++i) {
        if (g_supported_formats[i].pixelformat == req_fmt) {
            chosen_fmt = req_fmt;
            chosen_android_fmt = g_supported_formats[i].android_format;
            break;
        }
    }

    /* V4L2 spec: Drivers must silently override unsupported formats with a default, never return an error */
    if (chosen_fmt == 0) {
        chosen_fmt = (g_supported_format_count > 0) ? g_supported_formats[0].pixelformat : v4l2_fourcc('N', 'V', '1', '2');
        chosen_android_fmt = (g_supported_format_count > 0) ? g_supported_formats[0].android_format : 35;
    }

    if (g_res_count == 0) {
        *out_w = req_w;
        *out_h = req_h;
        *out_fmt = chosen_fmt;
        *out_android_fmt = chosen_android_fmt;
        return;
    }

    /* Map requested client dimensions into sensor orientation space for matching */
    uint32_t target_sensor_w = is_rotated_90_270() ? req_h : req_w;
    uint32_t target_sensor_h = is_rotated_90_270() ? req_w : req_h;

    int chosen_idx = -1;
    uint32_t min_diff = UINT32_MAX;

    for (int i = 0; i < g_res_count; ++i) {
        if (g_resolutions[i].android_format == chosen_android_fmt) {
            if (g_resolutions[i].width == target_sensor_w && g_resolutions[i].height == target_sensor_h) {
                chosen_idx = i;
                break;
            }

            int dw = (int)g_resolutions[i].width - (int)target_sensor_w;
            int dh = (int)g_resolutions[i].height - (int)target_sensor_h;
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
    if (is_rotated_90_270()) {
        *out_w = g_resolutions[chosen_idx].height;
        *out_h = g_resolutions[chosen_idx].width;
    } else {
        *out_w = g_resolutions[chosen_idx].width;
        *out_h = g_resolutions[chosen_idx].height;
    }
    *out_fmt = chosen_fmt;
    *out_android_fmt = chosen_android_fmt;
}

static int ctrl_get_standard(const V4l2ControlDescriptor *desc, int32_t *out_val) {
    if (!desc->value_ptr) return -EINVAL;
    *out_val = *desc->value_ptr;
    return 0;
}

static int ctrl_get_exposure_abs(const V4l2ControlDescriptor *desc, int32_t *out_val) {
    (void)desc;
    *out_val = g_current_exposure_abs ? g_current_exposure_abs : 156;
    return 0;
}

static int ctrl_set_standard(const V4l2ControlDescriptor *desc, int32_t *in_out_val) {
    if (!desc->value_ptr) return -EINVAL;
    if (*in_out_val < desc->minimum || *in_out_val > desc->maximum) return -ERANGE;
    *desc->value_ptr = *in_out_val;
    return 0;
}

static int ctrl_set_rotate(const V4l2ControlDescriptor *desc, int32_t *in_out_val) {
    if (g_is_streaming) return -EBUSY;
    if (*in_out_val < desc->minimum || *in_out_val > desc->maximum) return -ERANGE;

    int rounded = ((*in_out_val + 45) / 90) * 90;
    if (rounded > 270) rounded = 270;

    int was_orthogonal = (g_current_rotate == 90 || g_current_rotate == 270);
    int now_orthogonal = (rounded == 90 || rounded == 270);
    if (was_orthogonal != now_orthogonal) {
        uint32_t tmp = g_current_width;
        g_current_width = g_current_height;
        g_current_height = tmp;
    }
    g_current_rotate = rounded;
    *in_out_val = rounded;
    return 0;
}

static const V4l2ControlDescriptor kControlDescriptors[] = {
    {
        .id = V4L2_CID_USER_CLASS,
        .type = V4L2_CTRL_TYPE_CTRL_CLASS,
        .name = "User Controls",
        .flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_WRITE_ONLY,
    },
    {
        .id = V4L2_CID_HFLIP,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Horizontal Flip",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .default_value_ptr = &g_sensor_hflip,
        .value_ptr = &g_sensor_hflip,
        .get = ctrl_get_standard,
        .set = ctrl_set_standard,
    },
    {
        .id = V4L2_CID_VFLIP,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Vertical Flip",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .default_value = 0,
        .value_ptr = &g_sensor_vflip,
        .get = ctrl_get_standard,
        .set = ctrl_set_standard,
    },
    {
        .id = V4L2_CID_ROTATE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Rotate",
        .minimum = 0,
        .maximum = 270,
        .step = 90,
        .default_value = 0,
        .value_ptr = &g_current_rotate,
        .get = ctrl_get_standard,
        .set = ctrl_set_rotate,
    },
    {
        .id = V4L2_CID_CAMERA_CLASS,
        .type = V4L2_CTRL_TYPE_CTRL_CLASS,
        .name = "Camera Controls",
        .flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_WRITE_ONLY,
    },
    {
        .id = V4L2_CID_EXPOSURE_AUTO,
        .type = V4L2_CTRL_TYPE_MENU,
        .name = "Exposure, Auto",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .default_value = 0,
        .availability_flag = &g_has_exposure,
        .value_ptr = &g_current_exposure_auto,
        .get = ctrl_get_standard,
        .set = ctrl_set_standard,
    },
    {
        .id = V4L2_CID_EXPOSURE_ABSOLUTE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Exposure (Absolute)",
        .minimum = 1,
        .maximum = 5000,
        .step = 1,
        .default_value = 156,
        .availability_flag = &g_has_exposure,
        .value_ptr = &g_current_exposure_abs,
        .get = ctrl_get_exposure_abs,
        .set = ctrl_set_standard,
    },
    {
        .id = V4L2_CID_FOCUS_ABSOLUTE,
        .type = V4L2_CTRL_TYPE_INTEGER,
        .name = "Focus (Absolute)",
        .minimum = 0,
        .maximum = 100,
        .step = 1,
        .default_value = 0,
        .availability_flag = &g_has_focus,
        .value_ptr = &g_current_focus_abs,
        .get = ctrl_get_standard,
        .set = ctrl_set_standard,
    },
    {
        .id = V4L2_CID_FOCUS_AUTO,
        .type = V4L2_CTRL_TYPE_BOOLEAN,
        .name = "Focus, Automatic",
        .minimum = 0,
        .maximum = 1,
        .step = 1,
        .default_value = 1,
        .availability_flag = &g_has_focus,
        .value_ptr = &g_current_focus_auto,
        .get = ctrl_get_standard,
        .set = ctrl_set_standard,
    },
};

#define CONTROL_DESCRIPTOR_COUNT (sizeof(kControlDescriptors) / sizeof(kControlDescriptors[0]))

static int is_control_available(const V4l2ControlDescriptor *desc) {
    return (!desc->availability_flag || *desc->availability_flag != 0);
}

static const V4l2ControlDescriptor *find_control_descriptor(uint32_t ctrl_id) {
    for (size_t i = 0; i < CONTROL_DESCRIPTOR_COUNT; i++) {
        if (kControlDescriptors[i].id == ctrl_id) {
            return &kControlDescriptors[i];
        }
    }
    return NULL;
}

static int handle_get_caps(const V4l2CmdContext *ctx) {
    IpcV4l2Caps caps;
    memset(&caps, 0, sizeof(IpcV4l2Caps));
    snprintf(caps.driver, sizeof(caps.driver), "vsouchi");
    snprintf(caps.card, sizeof(caps.card), "%s", ctx->device_name);
    snprintf(caps.bus_info, sizeof(caps.bus_info), "%s", g_bus_info);

    if ((ctx->kernel_version >> 16) >= 3) {
        caps.version = ctx->kernel_version;
    } else {
        caps.version = (((5) << 16) + ((10) << 8) + (0));
    }

    caps.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_EXT_PIX_FORMAT | V4L2_CAP_STREAMING;
    caps.capabilities = caps.device_caps | V4L2_CAP_DEVICE_CAPS;

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &caps, sizeof(IpcV4l2Caps));
    return 0;
}

static int handle_enum_fmt(const V4l2CmdContext *ctx) {
    IpcV4l2FmtDesc req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2FmtDesc)) != 0) return -1;

    if (req.index >= (uint32_t)g_supported_format_count || req.type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    IpcV4l2FmtDesc reply;
    memset(&reply, 0, sizeof(IpcV4l2FmtDesc));
    reply.index = req.index;
    reply.type = req.type;
    reply.flags = g_supported_formats[req.index].flags;
    reply.pixelformat = g_supported_formats[req.index].pixelformat;
    snprintf(reply.description, sizeof(reply.description), "%s", g_supported_formats[req.index].description);

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &reply, sizeof(IpcV4l2FmtDesc));
    return 0;
}

static int handle_g_fmt(const V4l2CmdContext *ctx) {
    IpcV4l2Format reply;
    memset(&reply, 0, sizeof(IpcV4l2Format));
    v4l2_fill_ipc_format(&reply, g_current_width, g_current_height, g_current_format);
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &reply, sizeof(IpcV4l2Format));
    return 0;
}

static int handle_set_or_try_fmt(const V4l2CmdContext *ctx) {
    IpcV4l2Format req_fmt;
    if (read_exact(ctx->socket_fd, &req_fmt, sizeof(IpcV4l2Format)) != 0) return -1;

    uint32_t best_w, best_h, best_fmt;
    int best_android_fmt;
    v4l2_negotiate_format(req_fmt.width, req_fmt.height, req_fmt.pixelformat,
                          &best_w, &best_h, &best_fmt, &best_android_fmt);

    if (ctx->cmd == CMD_S_FMT) {
        if (g_is_streaming) {
            v4l2_send_error(ctx->socket_fd, ctx->client_fd, EBUSY);
            return 0;
        }
        g_current_width = best_w;
        g_current_height = best_h;
        g_current_format = best_fmt;
        g_current_android_format = best_android_fmt;
        g_current_fps = get_max_fps_for_res(g_current_width, g_current_height);
    }

    IpcV4l2Format reply;
    memset(&reply, 0, sizeof(IpcV4l2Format));
    v4l2_fill_ipc_format(&reply, best_w, best_h, best_fmt);
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &reply, sizeof(IpcV4l2Format));
    return 0;
}

static int handle_enum_framesizes(const V4l2CmdContext *ctx) {
    IpcV4l2FrmSizeEnum req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2FrmSizeEnum)) != 0) return -1;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

    int target_android_fmt = -1;
    for (int i = 0; i < g_supported_format_count; i++) {
        if (g_supported_formats[i].pixelformat == req.pixel_format) {
            target_android_fmt = g_supported_formats[i].android_format;
            break;
        }
    }

    int match_count = 0;
    int found_idx = -1;

    for (int i = 0; i < g_res_count; i++) {
        if (g_resolutions[i].android_format == target_android_fmt) {
            if (match_count == (int)req.index) {
                found_idx = i;
                break;
            }
            match_count++;
        }
    }

    if (found_idx != -1) {
        if (is_rotated_90_270()) {
            req.width = g_resolutions[found_idx].height;
            req.height = g_resolutions[found_idx].width;
        } else {
            req.width = g_resolutions[found_idx].width;
            req.height = g_resolutions[found_idx].height;
        }
    } else {
        req.pixel_format = 0xFFFFFFFF;
        req.width = 0;
        req.height = 0;
    }
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &req, sizeof(IpcV4l2FrmSizeEnum));
    return 0;
}

static int handle_enum_frameintervals(const V4l2CmdContext *ctx) {
    IpcV4l2FrmIvalEnum req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2FrmIvalEnum)) != 0) return -1;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.fps_numerator = 0;

    int target_android_fmt = -1;
    for (int i = 0; i < g_supported_format_count; i++) {
        if (g_supported_formats[i].pixelformat == req.pixel_format) {
            target_android_fmt = g_supported_formats[i].android_format;
            break;
        }
    }

    uint32_t match_w = is_rotated_90_270() ? req.height : req.width;
    uint32_t match_h = is_rotated_90_270() ? req.width : req.height;

    for (int i = 0; i < g_res_count; i++) {
        if (g_resolutions[i].android_format == target_android_fmt &&
            g_resolutions[i].width == match_w &&
            g_resolutions[i].height == match_h) {

            if (req.index < g_resolutions[i].fps_count) {
                req.fps_numerator = 1;
                req.fps_denominator = g_resolutions[i].fps_list[req.index];
            }
            break;
        }
    }
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &req, sizeof(IpcV4l2FrmIvalEnum));
    return 0;
}

static int handle_cropcap(const V4l2CmdContext *ctx) {
    IpcV4l2CropCap crop;
    if (read_exact(ctx->socket_fd, &crop, sizeof(IpcV4l2CropCap)) != 0) return -1;

    crop.bounds_left = 0; crop.bounds_top = 0;
    crop.bounds_width = g_current_width; crop.bounds_height = g_current_height;
    crop.defrect_left = 0; crop.defrect_top = 0;
    crop.defrect_width = g_current_width; crop.defrect_height = g_current_height;
    crop.pixelaspect_num = 1; crop.pixelaspect_denom = 1;

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &crop, sizeof(IpcV4l2CropCap));
    return 0;
}

static int handle_queryctrl(const V4l2CmdContext *ctx) {
    uint32_t req_id;
    if (read_exact(ctx->socket_fd, &req_id, sizeof(uint32_t)) != 0) return -1;

    if ((req_id & V4L2_CTRL_FLAG_NEXT_COMPOUND) && !(req_id & V4L2_CTRL_FLAG_NEXT_CTRL)) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    const V4l2ControlDescriptor *target = NULL;
    if (req_id & V4L2_CTRL_FLAG_NEXT_CTRL) {
        uint32_t start_id = req_id & 0x0fffffff;
        for (size_t i = 0; i < CONTROL_DESCRIPTOR_COUNT; i++) {
            if (is_control_available(&kControlDescriptors[i]) && kControlDescriptors[i].id > start_id) {
                target = &kControlDescriptors[i];
                break;
            }
        }
    } else {
        for (size_t i = 0; i < CONTROL_DESCRIPTOR_COUNT; i++) {
            if (is_control_available(&kControlDescriptors[i]) && kControlDescriptors[i].id == req_id) {
                target = &kControlDescriptors[i];
                break;
            }
        }
    }

    if (!target) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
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
    qc.default_value = target->default_value_ptr ? *target->default_value_ptr : target->default_value;
    qc.flags = target->flags;

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &qc, sizeof(struct v4l2_queryctrl));
    return 0;
}

static int handle_g_ctrl(const V4l2CmdContext *ctx) {
    uint32_t ctrl_id;
    if (read_exact(ctx->socket_fd, &ctrl_id, sizeof(uint32_t)) != 0) return -1;

    const V4l2ControlDescriptor *desc = find_control_descriptor(ctrl_id);
    if (!desc || !desc->get) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    IpcControlPayload resp = { .id = ctrl_id, .value = 0 };
    int rc = desc->get(desc, &resp.value);
    if (rc < 0) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, -rc);
        return 0;
    }

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &resp, sizeof(resp));
    return 0;
}

static int handle_s_ctrl(const V4l2CmdContext *ctx) {
    IpcControlPayload payload;
    if (read_exact(ctx->socket_fd, &payload, sizeof(payload)) != 0) return -1;

    const V4l2ControlDescriptor *desc = find_control_descriptor(payload.id);
    if (!desc || !desc->set) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    int rc = desc->set(desc, &payload.value);
    if (rc < 0) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, -rc);
        return 0;
    }

    g_last_ctrl_id = payload.id;
    g_last_ctrl_val = payload.value;

    int32_t ack = payload.value;
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &ack, sizeof(ack));
    return 4;
}

static int handle_get_or_set_parm(const V4l2CmdContext *ctx) {
    IpcV4l2StreamParm req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2StreamParm)) != 0) return -1;

    if (ctx->cmd == CMD_S_PARM && req.fps_denominator > 0) {
        uint32_t requested_fps = req.fps_denominator;
        if (req.fps_numerator > 1) requested_fps = req.fps_denominator / req.fps_numerator;

        uint32_t max_fps = get_max_fps_for_res(g_current_width, g_current_height);
        if (requested_fps > max_fps) requested_fps = max_fps;
        // Prevent Android Image Signal Processor crashes caused by excessively slow frame requests
        if (requested_fps < 7) requested_fps = 7;

        g_current_fps = requested_fps;
    }

    req.fps_numerator = 1;
    req.fps_denominator = g_current_fps;
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &req, sizeof(IpcV4l2StreamParm));
    return 0;
}

static int handle_reqbufs(const V4l2CmdContext *ctx) {
    IpcV4l2ReqBufs req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2ReqBufs)) != 0) return -1;
    v4l2_free_buffers();

    g_buffer_count = (req.count > MAX_BUFFERS) ? MAX_BUFFERS : req.count;
    uint32_t sz = v4l2_get_current_frame_size();

    for (uint32_t i = 0; i < g_buffer_count; i++) {
        g_buffer_fds[i] = create_shared_memory("vsouchi_frame", sz);
        g_buffer_lengths[i] = sz;
        g_buffer_bytesused[i] = 0;
        g_buffer_ptrs[i] = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_buffer_fds[i], 0);
        g_buffer_state[i] = 0;
    }

    if (g_buffer_count > 0) {
        g_event_fd = eventfd(0, EFD_CLOEXEC | EFD_SEMAPHORE);
    }
    req.count = g_buffer_count;

    int total_fds = g_buffer_count + (g_event_fd >= 0 ? 1 : 0);
    int send_fds[MAX_BUFFERS + 1];
    for (uint32_t i = 0; i < g_buffer_count; i++) {
        send_fds[i] = g_buffer_fds[i];
    }
    if (g_event_fd >= 0) {
        send_fds[g_buffer_count] = g_event_fd;
    }

    IpcInboundHeader hdr = { .client_fd = ctx->client_fd, .payload_size = sizeof(IpcV4l2ReqBufs), .ipc_status = 0 };
    struct msghdr msg = {0};
    struct iovec iov[2] = {
        { &hdr, sizeof(IpcInboundHeader) },
        { &req, sizeof(IpcV4l2ReqBufs) }
    };
    msg.msg_iov = iov; msg.msg_iovlen = 2;

    char cmsg_buf[CMSG_SPACE((MAX_BUFFERS + 1) * sizeof(int))] = {0};
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = CMSG_SPACE(total_fds * sizeof(int));

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET; cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(total_fds * sizeof(int));
    memcpy(CMSG_DATA(cmsg), send_fds, total_fds * sizeof(int));

    sendmsg(ctx->socket_fd, &msg, 0);
    return 0;
}

static int handle_querybuf(const V4l2CmdContext *ctx) {
    IpcV4l2Buffer req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2Buffer)) != 0) return -1;

    if (req.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || req.memory != V4L2_MEMORY_MMAP || req.index >= g_buffer_count) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    pthread_mutex_lock(&g_v4l2_mutex);
    req.length = g_buffer_lengths[req.index];
    req.offset = req.index * 0x1000000;

    uint32_t flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    if (g_buffer_state[req.index] == 1) flags |= V4L2_BUF_FLAG_QUEUED;
    else if (g_buffer_state[req.index] == 2) flags |= V4L2_BUF_FLAG_DONE;
    req.flags = flags;
    pthread_mutex_unlock(&g_v4l2_mutex);

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &req, sizeof(IpcV4l2Buffer));
    return 0;
}

static int handle_qbuf(const V4l2CmdContext *ctx) {
    IpcV4l2Buffer buf;
    if (read_exact(ctx->socket_fd, &buf, sizeof(IpcV4l2Buffer)) != 0) return -1;

    if (buf.type != V4L2_BUF_TYPE_VIDEO_CAPTURE || buf.memory != V4L2_MEMORY_MMAP || buf.index >= g_buffer_count) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    pthread_mutex_lock(&g_v4l2_mutex);
    /* Reject queuing a buffer that is not currently in the dequeued state */
    if (g_buffer_state[buf.index] != 0) {
        pthread_mutex_unlock(&g_v4l2_mutex);
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }
    g_buffer_state[buf.index] = 1;
    pthread_mutex_unlock(&g_v4l2_mutex);

    buf.flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &buf, sizeof(IpcV4l2Buffer));
    return 0;
}

static int handle_dqbuf(const V4l2CmdContext *ctx) {
    IpcV4l2Buffer buf;
    if (read_exact(ctx->socket_fd, &buf, sizeof(IpcV4l2Buffer)) != 0) return -1;
    v4l2_queue_dqbuf_request(ctx->socket_fd, ctx->client_fd, &buf);
    return 0;
}

static int handle_stream_on_off(const V4l2CmdContext *ctx) {
    int type;
    if (read_exact(ctx->socket_fd, &type, sizeof(int)) != 0) return -1;

    if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    int signal = 0;
    pthread_mutex_lock(&g_v4l2_mutex);
    if (ctx->cmd == CMD_STREAMON) {
        /* V4L2 spec: reject streaming without allocated buffers */
        if (g_buffer_count == 0) {
            pthread_mutex_unlock(&g_v4l2_mutex);
            v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
            return 0;
        }

        /* Repeated STREAMON calls while already streaming must succeed as a no-op */
        if (g_is_streaming) {
            pthread_mutex_unlock(&g_v4l2_mutex);
            char ack = 'A';
            v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &ack, 1);
            return 0;
        }

        g_is_streaming = 1;
        g_frame_sequence = 0;
        signal = 1;

        if (g_event_fd >= 0) {
            struct pollfd pfd = { .fd = g_event_fd, .events = POLLIN };
            while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                uint64_t drain_val;
                read(g_event_fd, &drain_val, sizeof(drain_val));
            }
        }
    } else {
        g_is_streaming = 0;
        signal = 2;
        for (uint32_t i = 0; i < g_buffer_count; i++) {
            g_buffer_state[i] = 0;
        }
        if (g_event_fd >= 0) {
            uint64_t wake_val = 1;
            write(g_event_fd, &wake_val, sizeof(wake_val));
        }
        pthread_cond_broadcast(&g_v4l2_cond);
    }
    pthread_mutex_unlock(&g_v4l2_mutex);

    char ack = 'A';
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &ack, 1);
    return signal;
}

static int handle_poll(const V4l2CmdContext *ctx) {
    int ready = 0;
    pthread_mutex_lock(&g_v4l2_mutex);
    for (uint32_t i = 0; i < g_buffer_count; i++) {
        if (g_buffer_state[i] == 2) { ready = 1; break; }
    }
    pthread_mutex_unlock(&g_v4l2_mutex);
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &ready, sizeof(int));
    return 0;
}

static int handle_disconnect(const V4l2CmdContext *ctx) {
    g_is_streaming = 0;
    v4l2_free_buffers();
    pthread_mutex_lock(&g_v4l2_mutex);
    pthread_cond_broadcast(&g_v4l2_cond);
    pthread_mutex_unlock(&g_v4l2_mutex);

    char ack[4] = {(char)0xDE, (char)0xAD, (char)0xBE, (char)0xEF};
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, ack, 4);
    return 3;
}

static int handle_enum_input(const V4l2CmdContext *ctx) {
    IpcV4l2Input req;
    if (read_exact(ctx->socket_fd, &req, sizeof(IpcV4l2Input)) != 0) return -1;

    pthread_mutex_lock(&g_v4l2_mutex);
    if (req.index >= (uint32_t)g_camera_count) {
        pthread_mutex_unlock(&g_v4l2_mutex);
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    IpcV4l2Input reply;
    memset(&reply, 0, sizeof(IpcV4l2Input));
    reply.index = req.index;
    reply.type = V4L2_INPUT_TYPE_CAMERA;
    snprintf(reply.name, sizeof(reply.name), "%s", g_cameras[req.index].name);
    pthread_mutex_unlock(&g_v4l2_mutex);

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &reply, sizeof(IpcV4l2Input));
    return 0;
}

static int handle_g_input(const V4l2CmdContext *ctx) {
    pthread_mutex_lock(&g_v4l2_mutex);
    uint32_t active = (uint32_t)g_active_camera_idx;
    pthread_mutex_unlock(&g_v4l2_mutex);

    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &active, sizeof(uint32_t));
    return 0;
}

static int handle_s_input(const V4l2CmdContext *ctx) {
    uint32_t target_idx;
    if (read_exact(ctx->socket_fd, &target_idx, sizeof(uint32_t)) != 0) return -1;

    pthread_mutex_lock(&g_v4l2_mutex);
    /* V4L2 spec: switching video inputs during active streaming must fail with EBUSY */
    if (g_is_streaming) {
        pthread_mutex_unlock(&g_v4l2_mutex);
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EBUSY);
        return 0;
    }

    if (target_idx >= (uint32_t)g_camera_count) {
        pthread_mutex_unlock(&g_v4l2_mutex);
        v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
        return 0;
    }

    int already_active = (target_idx == (uint32_t)g_active_camera_idx);
    pthread_mutex_unlock(&g_v4l2_mutex);

    if (!already_active) {
        if (v4l2_switch_camera((int)target_idx) != 0) {
            v4l2_send_error(ctx->socket_fd, ctx->client_fd, EINVAL);
            return 0;
        }
    }

    int32_t ack = 0;
    v4l2_send_reply(ctx->socket_fd, ctx->client_fd, 0, &ack, sizeof(ack));
    return already_active ? 0 : 5;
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
    { CMD_DQBUF,               handle_dqbuf },
    { CMD_STREAMON,            handle_stream_on_off },
    { CMD_STREAMOFF,           handle_stream_on_off },
    { CMD_POLL,                handle_poll },
    { CMD_DISCONNECT,          handle_disconnect },
    { CMD_ENUM_INPUT,          handle_enum_input },
    { CMD_G_INPUT,             handle_g_input },
    { CMD_S_INPUT,             handle_s_input },
};

int v4l2_handle_command(int socket_fd, uint32_t client_fd, uint32_t cmd, const char* device_name, uint32_t kernel_version) {
    V4l2CmdContext ctx = {
        .socket_fd = socket_fd,
        .client_fd = client_fd,
        .cmd = cmd,
        .device_name = device_name,
        .kernel_version = kernel_version,
    };

    for (size_t i = 0; i < sizeof(kCmdHandlers) / sizeof(kCmdHandlers[0]); i++) {
        if (kCmdHandlers[i].cmd == cmd) {
            return kCmdHandlers[i].handler(&ctx);
        }
    }

    return 0;
}
