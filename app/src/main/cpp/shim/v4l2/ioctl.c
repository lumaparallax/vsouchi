/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Handles the VIDIOC_* translation layer for the virtual camera.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <sys/time.h>
#include "shim/internal.h"
#include "vsouchi_ipc.h"
#include "vsouchi_v4l2.h"

#ifndef V4L2_CTRL_CLASS_USER
#define V4L2_CTRL_CLASS_USER 0x00980000
#endif
#ifndef V4L2_CTRL_CLASS_CAMERA
#define V4L2_CTRL_CLASS_CAMERA 0x009a0000
#endif
#ifndef V4L2_CTRL_WHICH_DEF_VAL
#define V4L2_CTRL_WHICH_DEF_VAL 0x0f000000
#endif
#ifndef V4L2_CTRL_WHICH_REQUEST_VAL
#define V4L2_CTRL_WHICH_REQUEST_VAL 0x0f010000
#endif
#ifndef V4L2_CTRL_WHICH_MIN_VAL
#define V4L2_CTRL_WHICH_MIN_VAL 0x0f020000
#endif
#ifndef V4L2_CTRL_WHICH_MAX_VAL
#define V4L2_CTRL_WHICH_MAX_VAL 0x0f030000
#endif
#ifndef V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS
#define V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS 0x00000010
#endif
#ifndef V4L2_BUF_FLAG_REQUEST_FD
#define V4L2_BUF_FLAG_REQUEST_FD 0x00080000
#endif
#ifndef V4L2_EVENT_ALL
#define V4L2_EVENT_ALL 0
#endif
#ifndef POLLRDHUP
#define POLLRDHUP 0x2000
#endif

#define MAX_EVENTS_PER_FD 16
#define MAX_SUBS_PER_FD 16

#define CHECK_ARG(arg) do { if (!(arg)) { errno = EFAULT; return -1; } } while (0)

extern int g_vsouchi_fd_flags[MAX_SHIM_FDS];

typedef struct {
    uint32_t id;
    uint32_t flags;
} EventSub;

typedef struct {
    EventSub subs[MAX_SUBS_PER_FD];
    int num_subs;
    struct v4l2_event events[MAX_EVENTS_PER_FD];
    int head;
    int tail;
    int count;
} FdEventState;

typedef struct {
    int fd;
    ShimHandle *h;
    uint32_t request;
    void *arg;
} V4l2IoctlContext;

typedef int (*V4l2IoctlHandlerFn)(const V4l2IoctlContext *ctx);

typedef struct {
    uint32_t request;
    V4l2IoctlHandlerFn handler;
} V4l2IoctlHandlerEntry;

static FdEventState g_fd_events[1024];
static pthread_mutex_t g_event_lock = PTHREAD_MUTEX_INITIALIZER;

static const uint32_t kValidControlIds[] = {
    V4L2_CID_USER_CLASS,
    V4L2_CID_CAMERA_CLASS,
    V4L2_CID_HFLIP,
    V4L2_CID_VFLIP,
    V4L2_CID_ROTATE,
    V4L2_CID_EXPOSURE_AUTO,
    V4L2_CID_EXPOSURE_ABSOLUTE,
    V4L2_CID_FOCUS_ABSOLUTE,
    V4L2_CID_FOCUS_AUTO,
};

static int is_valid_control_id(uint32_t id) {
    for (size_t i = 0; i < sizeof(kValidControlIds) / sizeof(kValidControlIds[0]); i++) {
        if (kValidControlIds[i] == id) return 1;
    }
    return 0;
}

static int is_class_control(uint32_t id) {
    return (id == V4L2_CID_USER_CLASS || id == V4L2_CID_CAMERA_CLASS);
}

int shim_v4l2_has_event(int fd) {
    if (fd < 0 || fd >= 1024) return 0;
    pthread_mutex_lock(&g_event_lock);
    int has = (g_fd_events[fd].count > 0);
    pthread_mutex_unlock(&g_event_lock);
    return has;
}

void shim_v4l2_event_cleanup(int fd) {
    if (fd < 0 || fd >= 1024) return;
    pthread_mutex_lock(&g_event_lock);
    g_fd_events[fd].num_subs = 0;
    g_fd_events[fd].head = 0;
    g_fd_events[fd].tail = 0;
    g_fd_events[fd].count = 0;
    pthread_mutex_unlock(&g_event_lock);
}

static int shim_v4l2_subscribe_event(int fd, struct v4l2_event_subscription *sub) {
    if (fd < 0 || fd >= 1024) { errno = EBADF; return -1; }
    if (sub->type != V4L2_EVENT_CTRL) { errno = EINVAL; return -1; }
    if (!is_valid_control_id(sub->id)) { errno = EINVAL; return -1; }

    pthread_mutex_lock(&g_event_lock);
    FdEventState *st = &g_fd_events[fd];

    int sub_idx = -1;
    for (int i = 0; i < st->num_subs; i++) {
        if (st->subs[i].id == sub->id) {
            sub_idx = i;
            break;
        }
    }
    if (sub_idx == -1) {
        if (st->num_subs >= MAX_SUBS_PER_FD) {
            pthread_mutex_unlock(&g_event_lock);
            errno = ENOMEM;
            return -1;
        }
        sub_idx = st->num_subs++;
    }
    st->subs[sub_idx].id = sub->id;
    st->subs[sub_idx].flags = sub->flags;

    /* V4L2 spec: class controls never fire events, even if SEND_INITIAL is requested */
    if ((sub->flags & V4L2_EVENT_SUB_FL_SEND_INITIAL) && !is_class_control(sub->id)) {
        if (st->count < MAX_EVENTS_PER_FD) {
            struct v4l2_event *ev = &st->events[st->tail];
            memset(ev, 0, sizeof(*ev));
            ev->type = V4L2_EVENT_CTRL;
            ev->id = sub->id;
            ev->u.ctrl.changes = V4L2_EVENT_CTRL_CH_VALUE;

            ShimHandle *h = shim_get_handle(fd);
            if (h) {
                uint32_t qid = sub->id;
                IpcControlPayload resp;
                if (shim_ipc_transaction(h, CMD_G_CTRL, &qid, sizeof(uint32_t), &resp, sizeof(resp)) == 0) {
                    ev->u.ctrl.value = resp.value;
                }
                shim_put_handle(h);
            }

            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ev->timestamp = ts;

            st->tail = (st->tail + 1) % MAX_EVENTS_PER_FD;
            st->count++;
        }
    }

    pthread_mutex_unlock(&g_event_lock);
    return 0;
}

static int shim_v4l2_unsubscribe_event(int fd, struct v4l2_event_subscription *sub) {
    if (fd < 0 || fd >= 1024) { errno = EBADF; return -1; }
    if (sub->type != V4L2_EVENT_CTRL) { errno = EINVAL; return -1; }

    pthread_mutex_lock(&g_event_lock);
    FdEventState *st = &g_fd_events[fd];

    int found = 0;
    for (int i = 0; i < st->num_subs; i++) {
        if (st->subs[i].id == sub->id || sub->id == V4L2_EVENT_ALL) {
            for (int j = i; j < st->num_subs - 1; j++) {
                st->subs[j] = st->subs[j + 1];
            }
            st->num_subs--;
            i--;
            found = 1;
            if (sub->id != V4L2_EVENT_ALL) break;
        }
    }

    if (!found) {
        pthread_mutex_unlock(&g_event_lock);
        errno = EINVAL;
        return -1;
    }

    int new_count = 0;
    struct v4l2_event new_events[MAX_EVENTS_PER_FD];
    for (int i = 0; i < st->count; i++) {
        int idx = (st->head + i) % MAX_EVENTS_PER_FD;
        if (st->events[idx].id != sub->id && sub->id != V4L2_EVENT_ALL) {
            new_events[new_count++] = st->events[idx];
        }
    }
    for (int i = 0; i < new_count; i++) {
        st->events[i] = new_events[i];
    }
    st->head = 0;
    st->tail = new_count;
    st->count = new_count;

    pthread_mutex_unlock(&g_event_lock);
    return 0;
}

static int shim_v4l2_dqevent(int fd, struct v4l2_event *ev) {
    if (fd < 0 || fd >= 1024) { errno = EBADF; return -1; }
    pthread_mutex_lock(&g_event_lock);
    FdEventState *st = &g_fd_events[fd];

    if (st->count == 0) {
        pthread_mutex_unlock(&g_event_lock);
        errno = ENOENT;
        return -1;
    }

    *ev = st->events[st->head];
    st->head = (st->head + 1) % MAX_EVENTS_PER_FD;
    st->count--;

    pthread_mutex_unlock(&g_event_lock);
    return 0;
}

static int handle_vidioc_enotty(const V4l2IoctlContext *ctx) {
    (void)ctx;
    errno = ENOTTY;
    return -1;
}

static int handle_vidioc_querycap(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    IpcV4l2Caps ipc_caps;
    if (shim_ipc_transaction(ctx->h, CMD_GET_CAPS, NULL, 0, &ipc_caps, sizeof(IpcV4l2Caps)) != 0) return -1;

    struct v4l2_capability *cap = (struct v4l2_capability *)ctx->arg;
    memset(cap, 0, sizeof(*cap));
    strncpy((char *)cap->driver, ipc_caps.driver, sizeof(cap->driver) - 1);
    strncpy((char *)cap->card, ipc_caps.card, sizeof(cap->card) - 1);
    strncpy((char *)cap->bus_info, ipc_caps.bus_info, sizeof(cap->bus_info) - 1);
    cap->version = ipc_caps.version;
    cap->capabilities = ipc_caps.capabilities;
    cap->device_caps = ipc_caps.device_caps;
    return 0;
}

static int handle_vidioc_enuminput(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_input *inp = (struct v4l2_input *)ctx->arg;

    IpcV4l2Input ipc_req;
    memset(&ipc_req, 0, sizeof(ipc_req));
    ipc_req.index = inp->index;

    IpcV4l2Input ipc_reply;
    if (shim_ipc_transaction(ctx->h, CMD_ENUM_INPUT, &ipc_req, sizeof(ipc_req), &ipc_reply, sizeof(ipc_reply)) != 0) {
        return -1;
    }

    memset(inp, 0, sizeof(*inp));
    inp->index = ipc_reply.index;
    strncpy((char *)inp->name, ipc_reply.name, sizeof(inp->name) - 1);
    inp->type = ipc_reply.type;
    return 0;
}

static int handle_vidioc_g_input(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    int *index = (int *)ctx->arg;

    uint32_t active_idx = 0;
    if (shim_ipc_transaction(ctx->h, CMD_G_INPUT, NULL, 0, &active_idx, sizeof(uint32_t)) != 0) {
        return -1;
    }

    *index = (int)active_idx;
    return 0;
}

static int handle_vidioc_s_input(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    int *index = (int *)ctx->arg;
    if (*index < 0) {
        errno = EINVAL;
        return -1;
    }

    uint32_t target_idx = (uint32_t)*index;
    int32_t ack = 0;
    if (shim_ipc_transaction(ctx->h, CMD_S_INPUT, &target_idx, sizeof(uint32_t), &ack, sizeof(int32_t)) != 0) {
        return -1;
    }

    return 0;
}

static int handle_vidioc_parm(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_streamparm *parm = (struct v4l2_streamparm *)ctx->arg;
    if (parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        errno = EINVAL;
        return -1;
    }

    uint32_t cmd = (ctx->request == (uint32_t)VIDIOC_G_PARM) ? CMD_G_PARM : CMD_S_PARM;

    IpcV4l2StreamParm ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2StreamParm));

    if (cmd == CMD_S_PARM && parm->type == V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        ipc_req.fps_numerator = parm->parm.capture.timeperframe.numerator;
        ipc_req.fps_denominator = parm->parm.capture.timeperframe.denominator;
    }

    if (shim_ipc_transaction(ctx->h, cmd, &ipc_req, sizeof(IpcV4l2StreamParm), &ipc_req, sizeof(IpcV4l2StreamParm)) != 0) return -1;

    memset(parm, 0, sizeof(*parm));
    parm->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
    parm->parm.capture.timeperframe.numerator = ipc_req.fps_numerator;
    parm->parm.capture.timeperframe.denominator = ipc_req.fps_denominator;
    return 0;
}

static int handle_vidioc_enum_fmt(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_fmtdesc *f = (struct v4l2_fmtdesc *)ctx->arg;
    IpcV4l2FmtDesc ipc_req = { .index = f->index, .type = f->type };

    if (shim_ipc_transaction(ctx->h, CMD_ENUM_FMT, &ipc_req, sizeof(IpcV4l2FmtDesc), &ipc_req, sizeof(IpcV4l2FmtDesc)) != 0) {
        return -1;
    }

    f->flags = ipc_req.flags;
    f->pixelformat = ipc_req.pixelformat;
    strncpy((char *)f->description, ipc_req.description, sizeof(f->description) - 1);
    memset(f->reserved, 0, sizeof(f->reserved));
    return 0;
}

static int handle_vidioc_fmt(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_format *f = (struct v4l2_format *)ctx->arg;
    if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        errno = EINVAL;
        return -1;
    }

    uint32_t cmd = (ctx->request == (uint32_t)VIDIOC_G_FMT) ? CMD_G_FMT :
                   (ctx->request == (uint32_t)VIDIOC_S_FMT) ? CMD_S_FMT : CMD_TRY_FMT;

    IpcV4l2Format send_fmt;
    memset(&send_fmt, 0, sizeof(IpcV4l2Format));

    if (cmd != CMD_G_FMT) {
        send_fmt.width = f->fmt.pix.width;
        send_fmt.height = f->fmt.pix.height;
        send_fmt.pixelformat = f->fmt.pix.pixelformat;
    }

    IpcV4l2Format ipc_fmt;
    void *payload_ptr = (cmd == CMD_G_FMT) ? NULL : &send_fmt;
    size_t payload_sz = (cmd == CMD_G_FMT) ? 0 : sizeof(IpcV4l2Format);

    if (shim_ipc_transaction(ctx->h, cmd, payload_ptr, payload_sz, &ipc_fmt, sizeof(IpcV4l2Format)) != 0) return -1;

    f->fmt.pix.width = ipc_fmt.width;
    f->fmt.pix.height = ipc_fmt.height;
    f->fmt.pix.pixelformat = ipc_fmt.pixelformat;
    f->fmt.pix.bytesperline = ipc_fmt.bytesperline;
    f->fmt.pix.sizeimage = ipc_fmt.sizeimage;
    f->fmt.pix.field = ipc_fmt.field;
    f->fmt.pix.colorspace = ipc_fmt.colorspace;
    f->fmt.pix.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
    f->fmt.pix.quantization = V4L2_QUANTIZATION_DEFAULT;
    f->fmt.pix.xfer_func = V4L2_XFER_FUNC_DEFAULT;
    f->fmt.pix.priv = 0;
    return 0;
}

static int handle_vidioc_enum_framesizes(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_frmsizeenum *fsize = (struct v4l2_frmsizeenum *)ctx->arg;
    IpcV4l2FrmSizeEnum ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2FrmSizeEnum));
    ipc_req.index = fsize->index;
    ipc_req.pixel_format = fsize->pixel_format;

    if (shim_ipc_transaction(ctx->h, CMD_ENUM_FRAMESIZES, &ipc_req, sizeof(IpcV4l2FrmSizeEnum), &ipc_req, sizeof(IpcV4l2FrmSizeEnum)) != 0) return -1;
    if (ipc_req.width == 0) { errno = EINVAL; return -1; }

    fsize->type = ipc_req.type;
    fsize->discrete.width = ipc_req.width;
    fsize->discrete.height = ipc_req.height;
    memset(fsize->reserved, 0, sizeof(fsize->reserved));
    return 0;
}

static int handle_vidioc_enum_frameintervals(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_frmivalenum *fival = (struct v4l2_frmivalenum *)ctx->arg;
    IpcV4l2FrmIvalEnum ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2FrmIvalEnum));
    ipc_req.index = fival->index;
    ipc_req.pixel_format = fival->pixel_format;
    ipc_req.width = fival->width;
    ipc_req.height = fival->height;

    if (shim_ipc_transaction(ctx->h, CMD_ENUM_FRAMEINTERVALS, &ipc_req, sizeof(IpcV4l2FrmIvalEnum), &ipc_req, sizeof(IpcV4l2FrmIvalEnum)) != 0) return -1;
    if (ipc_req.fps_numerator == 0) { errno = EINVAL; return -1; }

    fival->type = ipc_req.type;
    fival->discrete.numerator = ipc_req.fps_numerator;
    fival->discrete.denominator = ipc_req.fps_denominator;
    memset(fival->reserved, 0, sizeof(fival->reserved));
    return 0;
}

static int handle_vidioc_reqbufs(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_requestbuffers *req = (struct v4l2_requestbuffers *)ctx->arg;
    ShimHandle *h = ctx->h;
    int fd = ctx->fd;

    if (req->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || req->memory != V4L2_MEMORY_MMAP) {
        errno = EINVAL;
        return -1;
    }

    IpcV4l2ReqBufs ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2ReqBufs));
    ipc_req.count = req->count;
    ipc_req.type = req->type;
    ipc_req.memory = req->memory;

    pthread_mutex_lock(&h->lock);
    if (h->broker_fd < 0) {
        pthread_mutex_unlock(&h->lock);
        errno = ENODEV;
        return -1;
    }

    shim_clear_handle_memfds(h);

    uint32_t cmd = CMD_REQBUFS;
    struct iovec iov[2] = { { &cmd, sizeof(uint32_t) }, { &ipc_req, sizeof(IpcV4l2ReqBufs) } };

    struct msghdr msg = {0};
    msg.msg_iov = iov;
    msg.msg_iovlen = 2;

    if (sendmsg(h->broker_fd, &msg, MSG_NOSIGNAL) <= 0) {
        pthread_mutex_unlock(&h->lock);
        errno = ENODEV;
        return -1;
    }

    int32_t ipc_status = 0;
    if (handle_safe_read(h, &ipc_status, sizeof(int32_t)) <= 0) {
        pthread_mutex_unlock(&h->lock);
        errno = ENODEV;
        return -1;
    }

    if (ipc_status < 0) {
        pthread_mutex_unlock(&h->lock);
        errno = -ipc_status;
        return -1;
    }

    if (handle_safe_read(h, &ipc_req, sizeof(IpcV4l2ReqBufs)) <= 0) {
        pthread_mutex_unlock(&h->lock);
        errno = EIO;
        return -1;
    }

    req->count = ipc_req.count;
    /* Driver safely orphans active mappings on REQBUFS(0) until munmap() */
    req->capabilities = V4L2_BUF_CAP_SUPPORTS_MMAP | V4L2_BUF_CAP_SUPPORTS_ORPHANED_BUFS;
    req->flags = 0;
    memset(req->reserved, 0, sizeof(req->reserved));

    for (uint32_t i = 0; i < ipc_req.count; i++) {
        char ack = 'R';
        if (handle_safe_write(h, &ack, 1) < 0) {
            pthread_mutex_unlock(&h->lock);
            errno = ENODEV;
            return -1;
        }
        int received_fd = recv_single_fd(h->broker_fd);
        if (received_fd >= 0 && i < MAX_SHIM_MEMFDS) {
            h->memfds[i] = received_fd;
        } else if (received_fd >= 0) {
            if (real_close) real_close(received_fd);
            else close(received_fd);
        }
    }

    if (ipc_req.count > 0) {
        char ack = 'R';
        if (handle_safe_write(h, &ack, 1) < 0) {
            pthread_mutex_unlock(&h->lock);
            errno = ENODEV;
            return -1;
        }
        int ev_fd = recv_single_fd(h->broker_fd);
        if (ev_fd >= 0) {
            if (real_dup2) real_dup2(ev_fd, fd);
            else dup2(ev_fd, fd);

            /* Enforce the descriptor's true open flags on the adopted eventfd */
            int cur_flags = fcntl(fd, F_GETFL);
            if (cur_flags != -1) {
                if (g_vsouchi_fd_flags[fd] & O_NONBLOCK) {
                    fcntl(fd, F_SETFL, cur_flags | O_NONBLOCK);
                } else {
                    fcntl(fd, F_SETFL, cur_flags & ~O_NONBLOCK);
                }
            }

            if (real_close) real_close(ev_fd);
            else close(ev_fd);
        }
    } else {
        h->is_streaming = 0;
    }
    pthread_mutex_unlock(&h->lock);
    return 0;
}

static int handle_vidioc_querybuf(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_buffer *buf = (struct v4l2_buffer *)ctx->arg;
    if (buf->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        errno = EINVAL;
        return -1;
    }

    IpcV4l2Buffer ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2Buffer));
    ipc_req.index = buf->index;
    ipc_req.type = buf->type;
    ipc_req.memory = V4L2_MEMORY_MMAP;

    if (shim_ipc_transaction(ctx->h, CMD_QUERYBUF, &ipc_req, sizeof(IpcV4l2Buffer), &ipc_req, sizeof(IpcV4l2Buffer)) != 0) return -1;
    if (ipc_req.length == 0) { errno = EINVAL; return -1; }

    buf->length = ipc_req.length;
    buf->m.offset = ipc_req.offset;
    buf->flags = ipc_req.flags;
    buf->memory = V4L2_MEMORY_MMAP;
    buf->field = V4L2_FIELD_NONE;
    buf->bytesused = 0;
    buf->sequence = 0;
    buf->timestamp.tv_sec = 0;
    buf->timestamp.tv_usec = 0;
    buf->reserved = 0;
    buf->reserved2 = 0;
    return 0;
}

static int handle_vidioc_qbuf(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_buffer *buf = (struct v4l2_buffer *)ctx->arg;
    if (buf->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || buf->memory != V4L2_MEMORY_MMAP) {
        errno = EINVAL;
        return -1;
    }

    if (buf->flags & V4L2_BUF_FLAG_REQUEST_FD) {
        errno = EINVAL;
        return -1;
    }

    IpcV4l2Buffer ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2Buffer));
    ipc_req.index = buf->index;
    ipc_req.type = buf->type;
    ipc_req.memory = buf->memory;

    if (shim_ipc_transaction(ctx->h, CMD_QBUF, &ipc_req, sizeof(IpcV4l2Buffer), &ipc_req, sizeof(IpcV4l2Buffer)) != 0) return -1;

    buf->flags = ipc_req.flags;
    buf->bytesused = 0;
    buf->sequence = 0;
    buf->timestamp.tv_sec = 0;
    buf->timestamp.tv_usec = 0;
    buf->reserved = 0;
    buf->reserved2 = 0;
    return 0;
}

static int handle_vidioc_dqbuf(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_buffer *buf = (struct v4l2_buffer *)ctx->arg;
    ShimHandle *h = ctx->h;
    int fd = ctx->fd;

    if (buf->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || buf->memory != V4L2_MEMORY_MMAP) {
        errno = EINVAL;
        return -1;
    }

    if (!h->is_streaming) {
        errno = EINVAL;
        return -1;
    }

    int is_nonblock = (g_vsouchi_fd_flags[fd] & O_NONBLOCK);
    int fl = fcntl(fd, F_GETFL);
    if (fl != -1 && (fl & O_NONBLOCK)) {
        is_nonblock = 1;
    }

    struct pollfd pfds[2];
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;

    int num_pfds = 1;
    if (h->broker_fd >= 0) {
        pfds[1].fd = h->broker_fd;
        pfds[1].events = POLLHUP | POLLERR | POLLRDHUP;
        num_pfds = 2;
    }

    int timeout_ms = is_nonblock ? 0 : -1;
    int p_res = poll(pfds, num_pfds, timeout_ms);

    if (p_res == 0) {
        errno = EAGAIN;
        return -1;
    } else if (p_res < 0) {
        return -1;
    }

    /* If broker hung up or crashed while waiting for a frame */
    if (num_pfds == 2 && (pfds[1].revents & (POLLHUP | POLLERR | POLLRDHUP))) {
        errno = ENODEV;
        return -1;
    }

    /* Guard against waking on descriptors other than frame ready */
    if (!(pfds[0].revents & POLLIN)) {
        errno = EAGAIN;
        return -1;
    }

    uint64_t ev_drain = 0;
    read(fd, &ev_drain, sizeof(ev_drain));

    if (!h->is_streaming) {
        errno = EINVAL;
        return -1;
    }

    IpcV4l2Buffer ipc_req;
    memset(&ipc_req, 0, sizeof(IpcV4l2Buffer));
    ipc_req.type = buf->type;
    ipc_req.memory = buf->memory;

    if (shim_ipc_transaction(h, CMD_DQBUF, &ipc_req, sizeof(IpcV4l2Buffer), &ipc_req, sizeof(IpcV4l2Buffer)) != 0) return -1;
    if (ipc_req.length == 0xFFFFFFFF) { errno = EINVAL; return -1; }

    buf->index = ipc_req.index;
    buf->bytesused = ipc_req.bytesused;
    buf->length = ipc_req.length;
    buf->flags = ipc_req.flags;
    buf->field = V4L2_FIELD_NONE;
    buf->sequence = ipc_req.sequence;
    buf->reserved = 0;
    buf->reserved2 = 0;

    /* Convert hardware monotonic nanoseconds into timeval */
    if (ipc_req.timestamp_ns > 0) {
        buf->timestamp.tv_sec = (time_t)(ipc_req.timestamp_ns / 1000000000ULL);
        buf->timestamp.tv_usec = (suseconds_t)((ipc_req.timestamp_ns % 1000000000ULL) / 1000ULL);
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        buf->timestamp.tv_sec = ts.tv_sec;
        buf->timestamp.tv_usec = ts.tv_nsec / 1000;
    }
    return 0;
}

static int handle_vidioc_stream(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    int *type = (int *)ctx->arg;
    if (*type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
        errno = EINVAL;
        return -1;
    }

    uint32_t cmd = (ctx->request == (uint32_t)VIDIOC_STREAMON) ? CMD_STREAMON : CMD_STREAMOFF;

    if (cmd == CMD_STREAMOFF) {
        ctx->h->is_streaming = 0;
    }

    char ack;
    if (shim_ipc_transaction(ctx->h, cmd, type, sizeof(int), &ack, 1) != 0) return -1;

    if (cmd == CMD_STREAMON) {
        struct pollfd pfd = { .fd = ctx->fd, .events = POLLIN };
        while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            uint64_t ev_drain = 0;
            read(ctx->fd, &ev_drain, sizeof(ev_drain));
        }
        ctx->h->is_streaming = 1;
    }
    return 0;
}

static int handle_vidioc_queryctrl(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_queryctrl *ctrl = (struct v4l2_queryctrl *)ctx->arg;
    uint32_t req_id = ctrl->id;
    struct v4l2_queryctrl response;
    memset(&response, 0, sizeof(response));

    if (shim_ipc_transaction(ctx->h, CMD_QUERYCTRL, &req_id, sizeof(uint32_t), &response, sizeof(struct v4l2_queryctrl)) != 0) return -1;
    if (response.id == 0) { errno = EINVAL; return -1; }

    memcpy(ctrl, &response, sizeof(struct v4l2_queryctrl));
    return 0;
}

static int handle_vidioc_g_ctrl(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_control *ctrl = (struct v4l2_control *)ctx->arg;
    if (ctrl->id == V4L2_CID_USER_CLASS || ctrl->id == V4L2_CID_CAMERA_CLASS) { errno = EINVAL; return -1; }

    uint32_t req_id = ctrl->id;
    IpcControlPayload response;
    memset(&response, 0, sizeof(response));

    if (shim_ipc_transaction(ctx->h, CMD_G_CTRL, &req_id, sizeof(uint32_t), &response, sizeof(IpcControlPayload)) != 0) return -1;
    if (response.id == 0) { errno = EINVAL; return -1; }

    ctrl->value = response.value;
    return 0;
}

static int handle_vidioc_s_ctrl(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_control *ctrl = (struct v4l2_control *)ctx->arg;
    if (ctrl->id == V4L2_CID_USER_CLASS || ctrl->id == V4L2_CID_CAMERA_CLASS) { errno = EINVAL; return -1; }

    IpcControlPayload payload = { .id = ctrl->id, .value = ctrl->value };
    int32_t ack = 0;
    if (shim_ipc_transaction(ctx->h, CMD_S_CTRL, &payload, sizeof(IpcControlPayload), &ack, sizeof(int32_t)) != 0) return -1;
    return 0;
}

static int handle_vidioc_ext_ctrls(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_ext_controls *ext = (struct v4l2_ext_controls *)ctx->arg;
    uint32_t req_clean = ctx->request;

    if (ext->which == V4L2_CTRL_WHICH_MIN_VAL || ext->which == V4L2_CTRL_WHICH_MAX_VAL || ext->which == V4L2_CTRL_WHICH_REQUEST_VAL) {
        ext->error_idx = (req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) ? 0 : ext->count;
        errno = EINVAL;
        return -1;
    }

    if ((req_clean == (uint32_t)VIDIOC_S_EXT_CTRLS || req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) && ext->which == V4L2_CTRL_WHICH_DEF_VAL) {
        ext->error_idx = (req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) ? 0 : ext->count;
        errno = EINVAL;
        return -1;
    }

    if (ext->count == 0) {
        if (ext->which != 0 && ext->which != V4L2_CTRL_WHICH_DEF_VAL &&
            ext->which != V4L2_CTRL_CLASS_USER && ext->which != V4L2_CTRL_CLASS_CAMERA) {
            errno = EINVAL;
            return -1;
        }
        ext->error_idx = 0;
        return 0;
    }

    for (uint32_t i = 0; i < ext->count; i++) {
        struct v4l2_ext_control *ctrl = &ext->controls[i];
        uint32_t req_id = ctrl->id;

        /* Validate control class membership */
        if (ext->which != 0 && ext->which != V4L2_CTRL_WHICH_DEF_VAL) {
            if ((req_id & 0x0fff0000) != ext->which) {
                ext->error_idx = (req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) ? i : ext->count;
                errno = EINVAL;
                return -1;
            }
        }

        /* Reject reading write-only class controls */
        if (req_clean == (uint32_t)VIDIOC_G_EXT_CTRLS && (req_id == V4L2_CID_USER_CLASS || req_id == V4L2_CID_CAMERA_CLASS)) {
            ext->error_idx = ext->count;
            errno = EACCES;
            return -1;
        }

        /* Reject writing read-only controls */
        if (req_id == V4L2_CID_USER_CLASS || req_id == V4L2_CID_CAMERA_CLASS) {
            if (req_clean == (uint32_t)VIDIOC_S_EXT_CTRLS) {
                ext->error_idx = ext->count;
                errno = EACCES;
                return -1;
            }
            if (req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) {
                ext->error_idx = i;
                errno = EACCES;
                return -1;
            }
        }

        if (req_clean == (uint32_t)VIDIOC_G_EXT_CTRLS || req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) {
            IpcControlPayload response;
            memset(&response, 0, sizeof(response));

            if (shim_ipc_transaction(ctx->h, CMD_G_CTRL, &req_id, sizeof(uint32_t), &response, sizeof(IpcControlPayload)) != 0) {
                ext->error_idx = (req_clean == (uint32_t)VIDIOC_TRY_EXT_CTRLS) ? i : ext->count;
                return -1;
            }
            if (req_clean == (uint32_t)VIDIOC_G_EXT_CTRLS) ctrl->value = response.value;
        }
        else if (req_clean == (uint32_t)VIDIOC_S_EXT_CTRLS) {
            IpcControlPayload payload = { .id = ctrl->id, .value = ctrl->value };
            int32_t ack = 0;
            if (shim_ipc_transaction(ctx->h, CMD_S_CTRL, &payload, sizeof(IpcControlPayload), &ack, sizeof(int32_t)) != 0) {
                ext->error_idx = ext->count;
                return -1;
            }
        }
    }

    ext->error_idx = 0;
    return 0;
}

static int handle_vidioc_g_priority(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    enum v4l2_priority *prio = (enum v4l2_priority *)ctx->arg;
    uint32_t cur_prio = V4L2_PRIORITY_DEFAULT;
    if (shim_ipc_transaction(ctx->h, CMD_G_PRIORITY, NULL, 0, &cur_prio, sizeof(uint32_t)) != 0) return -1;
    *prio = (enum v4l2_priority)cur_prio;
    return 0;
}

static int handle_vidioc_s_priority(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    enum v4l2_priority *prio = (enum v4l2_priority *)ctx->arg;
    uint32_t req_prio = (uint32_t)*prio;
    if (shim_ipc_transaction(ctx->h, CMD_S_PRIORITY, &req_prio, sizeof(uint32_t), NULL, 0) != 0) return -1;
    return 0;
}

static int handle_vidioc_query_ext_ctrl(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_query_ext_ctrl *qec = (struct v4l2_query_ext_ctrl *)ctx->arg;
    uint32_t req_id = qec->id;

    struct v4l2_queryctrl qc;
    memset(&qc, 0, sizeof(qc));

    if (shim_ipc_transaction(ctx->h, CMD_QUERYCTRL, &req_id, sizeof(uint32_t), &qc, sizeof(struct v4l2_queryctrl)) != 0) return -1;
    if (qc.id == 0) { errno = EINVAL; return -1; }

    memset(qec, 0, sizeof(*qec));
    qec->id = qc.id;
    qec->type = qc.type;
    strncpy(qec->name, (const char *)qc.name, sizeof(qec->name) - 1);
    qec->minimum = qc.minimum;
    qec->maximum = qc.maximum;
    qec->step = qc.step;
    qec->default_value = qc.default_value;
    qec->flags = qc.flags;
    qec->elems = 1;
    qec->elem_size = 4;
    qec->nr_of_dims = 0;
    return 0;
}

static int handle_vidioc_querymenu(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    struct v4l2_querymenu *menu = (struct v4l2_querymenu *)ctx->arg;
    memset(menu->name, 0, sizeof(menu->name));
    menu->reserved = 0;

    if (menu->id == V4L2_CID_EXPOSURE_AUTO) {
        if (menu->index == 0) {
            strcpy((char *)menu->name, "Auto Mode");
            return 0;
        }
        if (menu->index == 1) {
            strcpy((char *)menu->name, "Manual Mode");
            return 0;
        }
    }
    errno = EINVAL;
    return -1;
}

static int handle_vidioc_subscribe_event(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    return shim_v4l2_subscribe_event(ctx->fd, (struct v4l2_event_subscription *)ctx->arg);
}

static int handle_vidioc_unsubscribe_event(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    return shim_v4l2_unsubscribe_event(ctx->fd, (struct v4l2_event_subscription *)ctx->arg);
}

static int handle_vidioc_dqevent(const V4l2IoctlContext *ctx) {
    CHECK_ARG(ctx->arg);
    return shim_v4l2_dqevent(ctx->fd, (struct v4l2_event *)ctx->arg);
}

static int handle_vidioc_log_status(const V4l2IoctlContext *ctx) {
    (void)ctx;
    return 0;
}

static const V4l2IoctlHandlerEntry kIoctlHandlers[] = {
    { (uint32_t)VIDIOC_G_STD,               handle_vidioc_enotty },
    { (uint32_t)VIDIOC_S_STD,               handle_vidioc_enotty },
    { (uint32_t)VIDIOC_ENUMSTD,             handle_vidioc_enotty },
    { (uint32_t)VIDIOC_QUERYSTD,            handle_vidioc_enotty },
    { (uint32_t)VIDIOC_CROPCAP,             handle_vidioc_enotty },
    { (uint32_t)VIDIOC_G_CROP,              handle_vidioc_enotty },
    { (uint32_t)VIDIOC_S_CROP,              handle_vidioc_enotty },
    { (uint32_t)VIDIOC_G_SELECTION,         handle_vidioc_enotty },
    { (uint32_t)VIDIOC_S_SELECTION,         handle_vidioc_enotty },
    { (uint32_t)VIDIOC_QUERYCAP,            handle_vidioc_querycap },
    { (uint32_t)VIDIOC_ENUMINPUT,           handle_vidioc_enuminput },
    { (uint32_t)VIDIOC_G_INPUT,             handle_vidioc_g_input },
    { (uint32_t)VIDIOC_S_INPUT,             handle_vidioc_s_input },
    { (uint32_t)VIDIOC_G_PARM,              handle_vidioc_parm },
    { (uint32_t)VIDIOC_S_PARM,              handle_vidioc_parm },
    { (uint32_t)VIDIOC_ENUM_FMT,            handle_vidioc_enum_fmt },
    { (uint32_t)VIDIOC_G_FMT,               handle_vidioc_fmt },
    { (uint32_t)VIDIOC_S_FMT,               handle_vidioc_fmt },
    { (uint32_t)VIDIOC_TRY_FMT,             handle_vidioc_fmt },
    { (uint32_t)VIDIOC_ENUM_FRAMESIZES,     handle_vidioc_enum_framesizes },
    { (uint32_t)VIDIOC_ENUM_FRAMEINTERVALS, handle_vidioc_enum_frameintervals },
    { (uint32_t)VIDIOC_REQBUFS,             handle_vidioc_reqbufs },
    { (uint32_t)VIDIOC_QUERYBUF,            handle_vidioc_querybuf },
    { (uint32_t)VIDIOC_QBUF,                handle_vidioc_qbuf },
    { (uint32_t)VIDIOC_DQBUF,               handle_vidioc_dqbuf },
    { (uint32_t)VIDIOC_STREAMON,            handle_vidioc_stream },
    { (uint32_t)VIDIOC_STREAMOFF,           handle_vidioc_stream },
    { (uint32_t)VIDIOC_QUERYCTRL,           handle_vidioc_queryctrl },
    { (uint32_t)VIDIOC_G_CTRL,              handle_vidioc_g_ctrl },
    { (uint32_t)VIDIOC_S_CTRL,              handle_vidioc_s_ctrl },
    { (uint32_t)VIDIOC_G_EXT_CTRLS,         handle_vidioc_ext_ctrls },
    { (uint32_t)VIDIOC_S_EXT_CTRLS,         handle_vidioc_ext_ctrls },
    { (uint32_t)VIDIOC_TRY_EXT_CTRLS,       handle_vidioc_ext_ctrls },
    { (uint32_t)VIDIOC_G_PRIORITY,          handle_vidioc_g_priority },
    { (uint32_t)VIDIOC_S_PRIORITY,          handle_vidioc_s_priority },
    { (uint32_t)VIDIOC_QUERY_EXT_CTRL,      handle_vidioc_query_ext_ctrl },
    { (uint32_t)VIDIOC_QUERYMENU,           handle_vidioc_querymenu },
    { (uint32_t)VIDIOC_SUBSCRIBE_EVENT,     handle_vidioc_subscribe_event },
    { (uint32_t)VIDIOC_UNSUBSCRIBE_EVENT,   handle_vidioc_unsubscribe_event },
    { (uint32_t)VIDIOC_DQEVENT,             handle_vidioc_dqevent },
    { (uint32_t)VIDIOC_LOG_STATUS,          handle_vidioc_log_status },
};

static int shim_v4l2_handle_ioctl_with_handle(int fd, ShimHandle *h, int request, void *arg) {
    uint32_t req_clean = (uint32_t)request;
    V4l2IoctlContext ctx = {
        .fd = fd,
        .h = h,
        .request = req_clean,
        .arg = arg,
    };

    for (size_t i = 0; i < sizeof(kIoctlHandlers) / sizeof(kIoctlHandlers[0]); i++) {
        if (kIoctlHandlers[i].request == req_clean) {
            return kIoctlHandlers[i].handler(&ctx);
        }
    }

    errno = ENOTTY;
    return -1;
}

int shim_v4l2_handle_ioctl(int fd, int request, void *arg) {
    ShimHandle *h = shim_get_handle(fd);
    if (!h) {
        errno = EBADF;
        return -1;
    }
    int res = shim_v4l2_handle_ioctl_with_handle(fd, h, request, arg);
    shim_put_handle(h);
    return res;
}
