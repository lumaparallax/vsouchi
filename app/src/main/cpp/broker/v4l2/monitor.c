/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Manages V4L2 stream locks, access priority, and hardware debounce watchdogs per video device.
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <linux/videodev2.h>
#include "broker/internal.h"
#include "vsouchi_ipc.h"

#define MAX_V4L2_DEVICES 8

typedef struct {
    int video_index;
    int stream_owner_fd;
    int is_streaming;
    int hardware_warm;
    enum v4l2_priority current_prio;
    int prio_owner_fd;

    pthread_mutex_t lock;
    pthread_cond_t watchdog_cond;
    int watchdog_pending;
} V4L2VideoDevice;

static V4L2VideoDevice g_video_devices[MAX_V4L2_DEVICES];

static void send_local_reply(int client_fd, int32_t status, const void *payload, size_t payload_len) {
    struct iovec iov[2];
    iov[0].iov_base = &status;
    iov[0].iov_len = sizeof(int32_t);
    int count = 1;

    if (payload && payload_len > 0) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_len;
        count = 2;
    }
    writev(client_fd, iov, count);
}

static int is_client_fd_disconnected(int fd) {
    if (fd < 0) return 1;

    struct pollfd pfd = {
        .fd = fd,
        .events = POLLIN
    };
    int rc = poll(&pfd, 1, 0);
    if (rc < 0) {
        return (errno == EBADF);
    }
    if (rc > 0) {
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return 1;
        }
        if (pfd.revents & POLLIN) {
            char peek_byte;
            ssize_t n = recv(fd, &peek_byte, 1, MSG_PEEK | MSG_DONTWAIT);
            if (n == 0) {
                return 1;
            }
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                return 1;
            }
        }
    }
    return 0;
}

static void* disconnect_watchdog_func(void* arg) {
    V4L2VideoDevice *dev = (V4L2VideoDevice *)arg;

    pthread_mutex_lock(&dev->lock);
    while (1) {
        while (dev->watchdog_pending == 0) {
            pthread_cond_wait(&dev->watchdog_cond, &dev->lock);
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000;
        }

        int rc = pthread_cond_timedwait(&dev->watchdog_cond, &dev->lock, &ts);

        /* Teardown hardware on watchdog expiry if reconnect did not abort */
        if (rc == ETIMEDOUT && dev->watchdog_pending == 1) {
            printf("[Broker/V4L2] video%d: 500ms elapsed. Issuing hardware teardown.\n", dev->video_index);
            dev->watchdog_pending = 0;
            dev->hardware_warm = 0;
            pthread_mutex_unlock(&dev->lock);

            IpcOutboundHeader hdr = { .client_fd = 0, .cmd = CMD_DISCONNECT };
            pthread_mutex_lock(&g_bridge_tx_mutex);
            if (g_bridge_fd >= 0) {
                write(g_bridge_fd, &hdr, sizeof(hdr));
            }
            pthread_mutex_unlock(&g_bridge_tx_mutex);

            pthread_mutex_lock(&dev->lock);
        }
    }
    pthread_mutex_unlock(&dev->lock);
    return NULL;
}

static void write_sysfs_attr(const char *dir, const char *attr, const char *val) {
    char attr_path[VSOUCHI_PATH_MAX];
    int n = snprintf(attr_path, sizeof(attr_path), "%s/%s", dir, attr);
    if (n < 0 || (size_t)n >= sizeof(attr_path)) return;

    int fd = open(attr_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write(fd, val, strlen(val));
        close(fd);
    }
}

static void v4l2_init_nodes(const char *base_dir) {
    if (!base_dir) return;

    char path[VSOUCHI_PATH_MAX];
    snprintf(path, sizeof(path), "%s/sys", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/sys/class", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/sys/class/video4linux", base_dir); mkdir(path, 0777);

    snprintf(path, sizeof(path), "%s/sys/devices", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux", base_dir); mkdir(path, 0777);

    snprintf(path, sizeof(path), "%s/run", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/run/udev", base_dir); mkdir(path, 0777);
    snprintf(path, sizeof(path), "%s/run/udev/data", base_dir); mkdir(path, 0777);

    write_sysfs_attr(path, "c81:0",
                     "I:1000000\n"
                     "E:ID_V4L_VERSION=2\n"
                     "E:ID_V4L_PRODUCT=vSouchi Virtual Camera\n"
                     "E:ID_V4L_CAPABILITIES=:capture:\n"
                     "G:uaccess\n");

    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video0", base_dir);
    mkdir(path, 0777);

    write_sysfs_attr(path, "name", "vSouchi Virtual Camera\n");
    write_sysfs_attr(path, "index", "0\n");
    write_sysfs_attr(path, "dev", "81:0\n");
    write_sysfs_attr(path, "uevent", "MAJOR=81\nMINOR=0\nDEVNAME=video0\n");

    /* Remove any legacy directory layout before creating the class symlink */
    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video0/name", base_dir); unlink(path);
    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video0/index", base_dir); unlink(path);
    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video0/dev", base_dir); unlink(path);
    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video0/uevent", base_dir); unlink(path);

    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video0", base_dir);
    rmdir(path);
    unlink(path);
    symlink("../../devices/virtual/video4linux/video0", path);
}

static int v4l2_get_socket_path(const char *base_dir, char *out_path, size_t max_len) {
    if (!base_dir || !out_path || max_len == 0) return -1;
    int n = snprintf(out_path, max_len, "%s/video0", base_dir);
    return (n >= 0 && (size_t)n < max_len) ? 0 : -1;
}

static void v4l2_cleanup_nodes(const char *base_dir) {
    if (!base_dir) return;
    char path[VSOUCHI_PATH_MAX];
    if (v4l2_get_socket_path(base_dir, path, sizeof(path)) == 0) {
        unlink(path);
    }
}

static void v4l2_init_watchdog(void) {
    for (int i = 0; i < MAX_V4L2_DEVICES; i++) {
        g_video_devices[i].video_index = i;
        g_video_devices[i].stream_owner_fd = -1;
        g_video_devices[i].is_streaming = 0;
        g_video_devices[i].hardware_warm = 0;
        g_video_devices[i].current_prio = V4L2_PRIORITY_DEFAULT;
        g_video_devices[i].prio_owner_fd = -1;
        g_video_devices[i].watchdog_pending = 0;
        pthread_mutex_init(&g_video_devices[i].lock, NULL);
        pthread_cond_init(&g_video_devices[i].watchdog_cond, NULL);

        pthread_t watchdog_tid;
        pthread_create(&watchdog_tid, NULL, disconnect_watchdog_func, &g_video_devices[i]);
        pthread_detach(watchdog_tid);
    }
}

static int v4l2_validate_video_index(int video_index) {
    return (video_index >= 0 && video_index < MAX_V4L2_DEVICES) ? 0 : -1;
}

static int is_mutating_command(uint32_t cmd) {
    return (cmd == CMD_REQBUFS || cmd == CMD_STREAMON || cmd == CMD_STREAMOFF ||
            cmd == CMD_S_FMT || cmd == CMD_S_PARM || cmd == CMD_QBUF ||
            cmd == CMD_DQBUF || cmd == CMD_S_CTRL || cmd == CMD_S_INPUT);
}

static int is_stream_exclusive_command(uint32_t cmd) {
    return (cmd == CMD_REQBUFS || cmd == CMD_STREAMON || cmd == CMD_STREAMOFF ||
            cmd == CMD_S_FMT || cmd == CMD_S_PARM || cmd == CMD_QBUF ||
            cmd == CMD_DQBUF || cmd == CMD_S_INPUT);
}

static int v4l2_handle_command(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len) {
    if (!ctx || v4l2_validate_video_index(ctx->video_index) < 0) {
        if (ctx) send_local_reply(ctx->client_fd, -ENODEV, NULL, 0);
        return -ENODEV;
    }

    V4L2VideoDevice *dev = &g_video_devices[ctx->video_index];
    int reclaim_was_streaming = 0;

    pthread_mutex_lock(&dev->lock);

    if (dev->prio_owner_fd != -1 && dev->prio_owner_fd != ctx->client_fd &&
        is_client_fd_disconnected(dev->prio_owner_fd)) {
        dev->prio_owner_fd = -1;
        dev->current_prio = V4L2_PRIORITY_DEFAULT;
    }

    if (dev->stream_owner_fd != -1 && dev->stream_owner_fd != ctx->client_fd &&
        is_client_fd_disconnected(dev->stream_owner_fd)) {
        printf("[Broker/V4L2] video%d: Reclaiming stream ownership from disconnected FD %d.\n",
               dev->video_index, dev->stream_owner_fd);
        reclaim_was_streaming = dev->is_streaming;
        dev->stream_owner_fd = -1;
        dev->is_streaming = 0;
        if (dev->hardware_warm) {
            dev->watchdog_pending = 1;
            pthread_cond_signal(&dev->watchdog_cond);
        }
    }

    if (reclaim_was_streaming) {
        pthread_mutex_unlock(&dev->lock);

        IpcOutboundHeader hdr = { .client_fd = 0, .cmd = CMD_STREAMOFF };
        int buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        struct iovec iov[2] = {
            { .iov_base = &hdr, .iov_len = sizeof(hdr) },
            { .iov_base = &buf_type, .iov_len = sizeof(buf_type) }
        };
        pthread_mutex_lock(&g_bridge_tx_mutex);
        if (g_bridge_fd >= 0) {
            writev(g_bridge_fd, iov, 2);
        }
        pthread_mutex_unlock(&g_bridge_tx_mutex);

        pthread_mutex_lock(&dev->lock);
    }

    if (cmd == CMD_G_PRIORITY) {
        uint32_t prio = (uint32_t)dev->current_prio;
        pthread_mutex_unlock(&dev->lock);
        send_local_reply(ctx->client_fd, 0, &prio, sizeof(uint32_t));
        return 1;
    }

    if (cmd == CMD_S_PRIORITY) {
        if (!payload || payload_len < sizeof(uint32_t)) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        uint32_t req_prio = 0;
        memcpy(&req_prio, payload, sizeof(uint32_t));

        if (req_prio != V4L2_PRIORITY_BACKGROUND &&
            req_prio != V4L2_PRIORITY_INTERACTIVE &&
            req_prio != V4L2_PRIORITY_RECORD) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        if (dev->current_prio == V4L2_PRIORITY_RECORD &&
            dev->prio_owner_fd != -1 && dev->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if ((enum v4l2_priority)req_prio < dev->current_prio &&
            dev->prio_owner_fd != -1 && dev->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        dev->current_prio = (enum v4l2_priority)req_prio;
        dev->prio_owner_fd = (req_prio == V4L2_PRIORITY_DEFAULT) ? -1 : ctx->client_fd;
        pthread_mutex_unlock(&dev->lock);
        send_local_reply(ctx->client_fd, 0, NULL, 0);
        return 1;
    }

    if (cmd == CMD_POLL) {
        int32_t streaming = dev->is_streaming;
        pthread_mutex_unlock(&dev->lock);
        send_local_reply(ctx->client_fd, 0, &streaming, sizeof(int32_t));
        return 1;
    }

    if (is_mutating_command(cmd)) {
        if (dev->current_prio == V4L2_PRIORITY_RECORD &&
            dev->prio_owner_fd != -1 && dev->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }
    }

    if (is_stream_exclusive_command(cmd)) {
        if (dev->stream_owner_fd != -1 && dev->stream_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&dev->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if (dev->stream_owner_fd == -1) {
            if (cmd == CMD_QBUF || cmd == CMD_DQBUF || cmd == CMD_STREAMON) {
                pthread_mutex_unlock(&dev->lock);
                send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
                return -EINVAL;
            }
        }
    }

    pthread_mutex_unlock(&dev->lock);
    return 0;
}

static void v4l2_on_bridge_reply(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                                 int32_t resp_status, const void *resp_payload, size_t resp_len) {
    (void)req_payload;
    (void)req_len;

    if (!ctx || resp_status != 0 || v4l2_validate_video_index(ctx->video_index) < 0) return;

    V4L2VideoDevice *dev = &g_video_devices[ctx->video_index];
    pthread_mutex_lock(&dev->lock);

    if (cmd == CMD_REQBUFS && resp_payload && resp_len >= sizeof(IpcV4l2ReqBufs)) {
        IpcV4l2ReqBufs resp;
        memcpy(&resp, resp_payload, sizeof(IpcV4l2ReqBufs));
        if (resp.count > 0) {
            if (dev->stream_owner_fd != ctx->client_fd) {
                dev->stream_owner_fd = ctx->client_fd;
                printf("[Broker/V4L2] video%d: Shim %d acquired stream ownership (%u buffers).\n",
                       dev->video_index, ctx->client_fd, resp.count);
            }
            dev->hardware_warm = 1;
            if (dev->watchdog_pending) {
                dev->watchdog_pending = 0;
                pthread_cond_signal(&dev->watchdog_cond);
            }
        } else if (dev->stream_owner_fd == ctx->client_fd) {
            dev->stream_owner_fd = -1;
            dev->is_streaming = 0;
        }
    } else if (cmd == CMD_STREAMON) {
        if (dev->stream_owner_fd == ctx->client_fd) {
            dev->is_streaming = 1;
            dev->hardware_warm = 1;
        }
    } else if (cmd == CMD_STREAMOFF) {
        if (dev->stream_owner_fd == ctx->client_fd) {
            dev->is_streaming = 0;
        }
    }

    pthread_mutex_unlock(&dev->lock);
}

static void v4l2_handle_disconnect(ClientContext *ctx) {
    if (!ctx || v4l2_validate_video_index(ctx->video_index) < 0) return;

    V4L2VideoDevice *dev = &g_video_devices[ctx->video_index];
    int was_streaming = 0;

    pthread_mutex_lock(&dev->lock);

    if (dev->prio_owner_fd == ctx->client_fd) {
        dev->prio_owner_fd = -1;
        dev->current_prio = V4L2_PRIORITY_DEFAULT;
    }

    if (dev->stream_owner_fd == ctx->client_fd) {
        was_streaming = dev->is_streaming;
        dev->stream_owner_fd = -1;
        dev->is_streaming = 0;
        if (dev->hardware_warm) {
            printf("[Broker/V4L2] video%d: Stream owner (FD %d) exited. Starting 500ms teardown watchdog.\n",
                   dev->video_index, ctx->client_fd);
            dev->watchdog_pending = 1;
            pthread_cond_signal(&dev->watchdog_cond);
        }
    }

    pthread_mutex_unlock(&dev->lock);

    if (was_streaming) {
        IpcOutboundHeader hdr = { .client_fd = 0, .cmd = CMD_STREAMOFF };
        int buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        struct iovec iov[2] = {
            { .iov_base = &hdr, .iov_len = sizeof(hdr) },
            { .iov_base = &buf_type, .iov_len = sizeof(buf_type) }
        };
        pthread_mutex_lock(&g_bridge_tx_mutex);
        if (g_bridge_fd >= 0) {
            writev(g_bridge_fd, iov, 2);
        }
        pthread_mutex_unlock(&g_bridge_tx_mutex);
    }
}

static const BrokerSubsystemOps kV4l2BrokerOps = {
    .name = "v4l2",
    .init_nodes = v4l2_init_nodes,
    .cleanup_nodes = v4l2_cleanup_nodes,
    .get_socket_path = v4l2_get_socket_path,
    .init_watchdog = v4l2_init_watchdog,
    .validate_device_index = v4l2_validate_video_index,
    .handle_command = v4l2_handle_command,
    .on_bridge_reply = v4l2_on_bridge_reply,
    .handle_disconnect = v4l2_handle_disconnect,
};

__attribute__((constructor)) static void v4l2_broker_register(void) {
    broker_register_subsystem(&kV4l2BrokerOps);
}
