/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// V4L2 Subsystem Manager: materializes dynamic video<N> nodes/sysfs/udev and enforces stream policy.
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include "broker/internal.h"
#include "vsouchi_ipc.h"
#include "vsouchi_v4l2.h"

typedef enum {
    V4L2_NODE_IDLE = 0,
    V4L2_NODE_WARM_IDLE,
    V4L2_NODE_STREAMING
} V4l2NodePhase;

typedef struct {
    int stream_owner_fd;
    V4l2NodePhase phase;
    enum v4l2_priority current_prio;
    int prio_owner_fd;

    pthread_mutex_t lock;
    pthread_cond_t watchdog_cond;
    int watchdog_pending;
    int watchdog_running;
} V4l2NodeState;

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
    ssize_t ignored = writev(client_fd, iov, count);
    (void)ignored;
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

static void* v4l2_watchdog_thread_func(void* arg) {
    VirtualNodeEntry *node = (VirtualNodeEntry *)arg;
    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;

    pthread_mutex_lock(&state->lock);
    while (state->watchdog_pending && broker_node_is_live(node)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }

        int rc = pthread_cond_timedwait(&state->watchdog_cond, &state->lock, &ts);
        if (rc == ETIMEDOUT) {
            break;
        }
    }

    int should_teardown = (state->watchdog_pending && broker_node_is_live(node));
    uint32_t provider_id = node->provider_id;
    int node_index = node->node_index;

    state->watchdog_pending = 0;
    state->watchdog_running = 0;
    if (should_teardown && state->phase == V4L2_NODE_WARM_IDLE) {
        state->phase = V4L2_NODE_IDLE;
    }
    pthread_mutex_unlock(&state->lock);

    if (should_teardown) {
        printf("[Broker/V4L2] video%d: 500ms elapsed. Issuing hardware teardown.\n", node_index);
        IpcOutboundHeader hdr = {
            .subsystem_id = SUBSYSTEM_ID_V4L2,
            .node_index   = (uint32_t)node_index,
            .client_fd    = 0,
            .cmd          = CMD_DISCONNECT,
            .payload_size = 0
        };
        broker_send_to_provider(provider_id, &hdr, NULL, 0);
    }

    broker_registry_release_node(node);
    return NULL;
}

static void spawn_lazy_watchdog(VirtualNodeEntry *node, V4l2NodeState *state) {
    VirtualNodeEntry *retained = broker_registry_retain_node(node->subsystem_id, node->node_index);
    if (!retained) {
        pthread_mutex_lock(&state->lock);
        state->watchdog_pending = 0;
        state->watchdog_running = 0;
        pthread_mutex_unlock(&state->lock);
        return;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, v4l2_watchdog_thread_func, retained) == 0) {
        pthread_detach(tid);
    } else {
        pthread_mutex_lock(&state->lock);
        state->watchdog_pending = 0;
        state->watchdog_running = 0;
        pthread_mutex_unlock(&state->lock);
        broker_registry_release_node(retained);
    }
}

static void write_sysfs_attr(const char *dir, const char *attr, const char *val) {
    char attr_path[VSOUCHI_PATH_MAX];
    int n = snprintf(attr_path, sizeof(attr_path), "%s/%s", dir, attr);
    if (n < 0 || (size_t)n >= sizeof(attr_path)) return;

    int fd = open(attr_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        ssize_t ignored = write(fd, val, strlen(val));
        (void)ignored;
        close(fd);
    }
}

static void cleanup_v4l2_artifacts(const char *base_dir, int idx) {
    char path[VSOUCHI_PATH_MAX];

    snprintf(path, sizeof(path), "%s/video%d", base_dir, idx);
    unlink(path);

    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video%d", base_dir, idx);
    unlink(path);

    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d/name", base_dir, idx);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d/index", base_dir, idx);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d/dev", base_dir, idx);
    unlink(path);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d/uevent", base_dir, idx);
    unlink(path);

    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d", base_dir, idx);
    rmdir(path);

    snprintf(path, sizeof(path), "%s/run/udev/data/c81:%d", base_dir, idx);
    unlink(path);

    // Prune parent subsystem directories only if no sibling video nodes remain
    snprintf(path, sizeof(path), "%s/sys/class/video4linux", base_dir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux", base_dir);
    rmdir(path);
    snprintf(path, sizeof(path), "%s/run/udev/data", base_dir);
    rmdir(path);
}

static int v4l2_materialize_node(const char *base_dir, VirtualNodeEntry *node) {
    if (!base_dir || !node) return -1;

    int idx = node->node_index;
    const char *dev_name = (node->name[0] != '\0') ? node->name : "vSouchi Virtual Camera";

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

    char udev_name[32];
    snprintf(udev_name, sizeof(udev_name), "c81:%d", idx);
    char udev_content[256];
    snprintf(udev_content, sizeof(udev_content),
             "I:1000000\n"
             "E:ID_V4L_VERSION=2\n"
             "E:ID_V4L_PRODUCT=%s\n"
             "E:ID_V4L_CAPABILITIES=:capture:\n"
             "G:uaccess\n",
             dev_name);
    write_sysfs_attr(path, udev_name, udev_content);

    snprintf(path, sizeof(path), "%s/sys/devices/virtual/video4linux/video%d", base_dir, idx);
    mkdir(path, 0777);

    char attr_buf[128];
    snprintf(attr_buf, sizeof(attr_buf), "%s\n", dev_name);
    write_sysfs_attr(path, "name", attr_buf);

    snprintf(attr_buf, sizeof(attr_buf), "%d\n", idx);
    write_sysfs_attr(path, "index", attr_buf);

    snprintf(attr_buf, sizeof(attr_buf), "81:%d\n", idx);
    write_sysfs_attr(path, "dev", attr_buf);

    snprintf(attr_buf, sizeof(attr_buf), "MAJOR=81\nMINOR=%d\nDEVNAME=video%d\n", idx, idx);
    write_sysfs_attr(path, "uevent", attr_buf);

    snprintf(path, sizeof(path), "%s/sys/class/video4linux/video%d", base_dir, idx);
    rmdir(path);
    unlink(path);

    char symlink_target[128];
    snprintf(symlink_target, sizeof(symlink_target), "../../devices/virtual/video4linux/video%d", idx);
    if (symlink(symlink_target, path) < 0) {
        cleanup_v4l2_artifacts(base_dir, idx);
        return -1;
    }

    char sock_path[VSOUCHI_PATH_MAX];
    int n = snprintf(sock_path, sizeof(sock_path), "%s/video%d", base_dir, idx);
    if (n < 0 || (size_t)n >= sizeof(sock_path)) {
        cleanup_v4l2_artifacts(base_dir, idx);
        return -1;
    }

    int listen_fd = broker_create_node_listener(sock_path);
    if (listen_fd < 0) {
        cleanup_v4l2_artifacts(base_dir, idx);
        return -1;
    }

    node->listen_fd = listen_fd;
    return 0;
}

static void v4l2_teardown_node(const char *base_dir, VirtualNodeEntry *node) {
    if (!base_dir || !node) return;

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    if (state) {
        pthread_mutex_lock(&state->lock);
        if (state->watchdog_pending) {
            state->watchdog_pending = 0;
            pthread_cond_signal(&state->watchdog_cond);
        }
        pthread_mutex_unlock(&state->lock);
    }

    cleanup_v4l2_artifacts(base_dir, node->node_index);
}

static int v4l2_validate_node_index(int node_index) {
    return (node_index >= 0 && node_index < MAX_BROKER_NODES) ? 0 : -1;
}

static int v4l2_init_node_state(VirtualNodeEntry *node) {
    if (!node) return -1;

    V4l2NodeState *state = (V4l2NodeState *)calloc(1, sizeof(V4l2NodeState));
    if (!state) return -1;

    state->stream_owner_fd = -1;
    state->phase = V4L2_NODE_IDLE;
    state->current_prio = V4L2_PRIORITY_DEFAULT;
    state->prio_owner_fd = -1;
    state->watchdog_pending = 0;
    state->watchdog_running = 0;
    pthread_mutex_init(&state->lock, NULL);
    pthread_cond_init(&state->watchdog_cond, NULL);

    node->manager_state = state;
    return 0;
}

static void v4l2_destroy_node_state(VirtualNodeEntry *node) {
    if (!node || !node->manager_state) return;

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    pthread_mutex_destroy(&state->lock);
    pthread_cond_destroy(&state->watchdog_cond);
    free(state);
    node->manager_state = NULL;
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

static int v4l2_handle_command(ClientContext *ctx, VirtualNodeEntry *node, uint32_t cmd,
                               const void *payload, size_t payload_len) {
    if (!ctx || !node || !node->manager_state) {
        if (ctx) send_local_reply(ctx->client_fd, -ENODEV, NULL, 0);
        return -ENODEV;
    }

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    int need_spawn_watchdog = 0;

    /* Retain provider before state->lock to preserve g_registry_mutex -> state->lock ordering */
    ProviderContext *prov = broker_registry_retain_node_provider(node);

    pthread_mutex_lock(&state->lock);

    if (state->prio_owner_fd != -1 && state->prio_owner_fd != ctx->client_fd &&
        is_client_fd_disconnected(state->prio_owner_fd)) {
        state->prio_owner_fd = -1;
        state->current_prio = V4L2_PRIORITY_DEFAULT;
    }

    if (state->stream_owner_fd != -1 && state->stream_owner_fd != ctx->client_fd &&
        is_client_fd_disconnected(state->stream_owner_fd)) {
        printf("[Broker/V4L2] video%d: Reclaiming stream ownership from disconnected FD %d.\n",
               node->node_index, state->stream_owner_fd);

        if (state->phase == V4L2_NODE_STREAMING && prov) {
            IpcOutboundHeader hdr = {
                .subsystem_id = SUBSYSTEM_ID_V4L2,
                .node_index   = (uint32_t)node->node_index,
                .client_fd    = 0,
                .cmd          = CMD_STREAMOFF,
                .payload_size = sizeof(int)
            };
            int buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            broker_send_to_provider_ctx(prov, &hdr, &buf_type, sizeof(buf_type));
        }

        state->stream_owner_fd = -1;
        if (state->phase != V4L2_NODE_IDLE) {
            state->phase = V4L2_NODE_WARM_IDLE;
            state->watchdog_pending = 1;
            if (!state->watchdog_running) {
                state->watchdog_running = 1;
                need_spawn_watchdog = 1;
            }
        }
    }

    if (prov || need_spawn_watchdog) {
        pthread_mutex_unlock(&state->lock);
        if (prov) {
            broker_registry_release_provider(prov);
            prov = NULL;
        }
        if (need_spawn_watchdog) {
            spawn_lazy_watchdog(node, state);
        }
        pthread_mutex_lock(&state->lock);
    }

    if (cmd == CMD_G_PRIORITY) {
        uint32_t prio = (uint32_t)state->current_prio;
        pthread_mutex_unlock(&state->lock);
        send_local_reply(ctx->client_fd, 0, &prio, sizeof(uint32_t));
        return 1;
    }

    if (cmd == CMD_S_PRIORITY) {
        if (!payload || payload_len < sizeof(uint32_t)) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        uint32_t req_prio = 0;
        memcpy(&req_prio, payload, sizeof(uint32_t));

        if (req_prio != V4L2_PRIORITY_BACKGROUND &&
            req_prio != V4L2_PRIORITY_INTERACTIVE &&
            req_prio != V4L2_PRIORITY_RECORD) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        if (state->current_prio == V4L2_PRIORITY_RECORD &&
            state->prio_owner_fd != -1 && state->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if ((enum v4l2_priority)req_prio < state->current_prio &&
            state->prio_owner_fd != -1 && state->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        state->current_prio = (enum v4l2_priority)req_prio;
        state->prio_owner_fd = (req_prio == V4L2_PRIORITY_DEFAULT) ? -1 : ctx->client_fd;
        pthread_mutex_unlock(&state->lock);
        send_local_reply(ctx->client_fd, 0, NULL, 0);
        return 1;
    }

    if (cmd == CMD_POLL) {
        int32_t streaming = (state->phase == V4L2_NODE_STREAMING) ? 1 : 0;
        pthread_mutex_unlock(&state->lock);
        send_local_reply(ctx->client_fd, 0, &streaming, sizeof(int32_t));
        return 1;
    }

    if (is_mutating_command(cmd)) {
        if (state->current_prio == V4L2_PRIORITY_RECORD &&
            state->prio_owner_fd != -1 && state->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }
    }

    if (is_stream_exclusive_command(cmd)) {
        if (state->stream_owner_fd != -1 && state->stream_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if (state->stream_owner_fd == -1) {
            if (cmd == CMD_QBUF || cmd == CMD_DQBUF || cmd == CMD_STREAMON) {
                pthread_mutex_unlock(&state->lock);
                send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
                return -EINVAL;
            }

            if (cmd == CMD_REQBUFS) {
                if (!payload || payload_len < sizeof(IpcV4l2ReqBufs)) {
                    pthread_mutex_unlock(&state->lock);
                    send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
                    return -EINVAL;
                }

                IpcV4l2ReqBufs req;
                memcpy(&req, payload, sizeof(req));
                if (req.count > 0) {
                    state->stream_owner_fd = ctx->client_fd;
                }
            }
        } else if (cmd == CMD_REQBUFS && (!payload || payload_len < sizeof(IpcV4l2ReqBufs))) {
            pthread_mutex_unlock(&state->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }
    }

    pthread_mutex_unlock(&state->lock);
    return 0;
}

static void v4l2_on_bridge_reply(ClientContext *ctx, VirtualNodeEntry *node, uint32_t cmd,
                                 const void *req_payload, size_t req_len,
                                 int32_t resp_status, const void *resp_payload, size_t resp_len) {
    (void)req_payload;
    (void)req_len;

    if (!ctx || !node || !node->manager_state) return;

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    pthread_mutex_lock(&state->lock);

    if (cmd == CMD_REQBUFS) {
        if (resp_status != 0) {
            if (state->stream_owner_fd == ctx->client_fd) {
                state->stream_owner_fd = -1;
                if (state->phase == V4L2_NODE_STREAMING) {
                    state->phase = V4L2_NODE_WARM_IDLE;
                }
            }
            pthread_mutex_unlock(&state->lock);
            return;
        }

        if (resp_payload && resp_len >= sizeof(IpcV4l2ReqBufs)) {
            IpcV4l2ReqBufs resp;
            memcpy(&resp, resp_payload, sizeof(IpcV4l2ReqBufs));
            if (resp.count > 0) {
                if (state->stream_owner_fd != ctx->client_fd) {
                    state->stream_owner_fd = ctx->client_fd;
                }
                printf("[Broker/V4L2] video%d: Shim %d acquired stream ownership (%u buffers).\n",
                       node->node_index, ctx->client_fd, resp.count);
                if (state->phase == V4L2_NODE_IDLE) {
                    state->phase = V4L2_NODE_WARM_IDLE;
                }
                if (state->watchdog_pending) {
                    state->watchdog_pending = 0;
                    pthread_cond_signal(&state->watchdog_cond);
                }
            } else if (state->stream_owner_fd == ctx->client_fd) {
                state->stream_owner_fd = -1;
                if (state->phase == V4L2_NODE_STREAMING) {
                    state->phase = V4L2_NODE_WARM_IDLE;
                }
            }
        } else if (state->stream_owner_fd == ctx->client_fd) {
            state->stream_owner_fd = -1;
            if (state->phase == V4L2_NODE_STREAMING) {
                state->phase = V4L2_NODE_WARM_IDLE;
            }
        }

        pthread_mutex_unlock(&state->lock);
        return;
    }

    if (resp_status != 0) {
        pthread_mutex_unlock(&state->lock);
        return;
    }

    if (cmd == CMD_STREAMON) {
        if (state->stream_owner_fd == ctx->client_fd) {
            state->phase = V4L2_NODE_STREAMING;
        }
    } else if (cmd == CMD_STREAMOFF) {
        if (state->stream_owner_fd == ctx->client_fd && state->phase == V4L2_NODE_STREAMING) {
            state->phase = V4L2_NODE_WARM_IDLE;
        }
    }

    pthread_mutex_unlock(&state->lock);
}

static void v4l2_handle_disconnect(ClientContext *ctx, VirtualNodeEntry *node) {
    if (!ctx || !node || !node->manager_state) return;

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    int need_spawn_watchdog = 0;

    /* Retain provider before state->lock to preserve g_registry_mutex -> state->lock ordering */
    ProviderContext *prov = broker_registry_retain_node_provider(node);

    pthread_mutex_lock(&state->lock);

    if (state->prio_owner_fd == ctx->client_fd) {
        state->prio_owner_fd = -1;
        state->current_prio = V4L2_PRIORITY_DEFAULT;
    }

    if (state->stream_owner_fd == ctx->client_fd) {
        if (state->phase == V4L2_NODE_STREAMING && prov) {
            IpcOutboundHeader hdr = {
                .subsystem_id = SUBSYSTEM_ID_V4L2,
                .node_index   = (uint32_t)node->node_index,
                .client_fd    = 0,
                .cmd          = CMD_STREAMOFF,
                .payload_size = sizeof(int)
            };
            int buf_type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            broker_send_to_provider_ctx(prov, &hdr, &buf_type, sizeof(buf_type));
        }

        state->stream_owner_fd = -1;
        if (state->phase != V4L2_NODE_IDLE) {
            state->phase = V4L2_NODE_WARM_IDLE;
            printf("[Broker/V4L2] video%d: Stream owner (FD %d) exited. Starting 500ms teardown watchdog.\n",
                   node->node_index, ctx->client_fd);
            state->watchdog_pending = 1;
            if (!state->watchdog_running) {
                state->watchdog_running = 1;
                need_spawn_watchdog = 1;
            }
        }
    }

    pthread_mutex_unlock(&state->lock);

    if (prov) {
        broker_registry_release_provider(prov);
    }

    if (need_spawn_watchdog) {
        spawn_lazy_watchdog(node, state);
    }
}

static void v4l2_on_provider_disconnect(VirtualNodeEntry *node) {
    if (!node || !node->manager_state) return;

    V4l2NodeState *state = (V4l2NodeState *)node->manager_state;
    pthread_mutex_lock(&state->lock);
    state->stream_owner_fd = -1;
    state->phase = V4L2_NODE_IDLE;
    if (state->watchdog_pending) {
        state->watchdog_pending = 0;
        pthread_cond_signal(&state->watchdog_cond);
    }
    pthread_mutex_unlock(&state->lock);
}

static const BrokerSubsystemManager kV4l2BrokerManager = {
    .subsystem_id           = SUBSYSTEM_ID_V4L2,
    .name                   = "v4l2",
    .materialize_node       = v4l2_materialize_node,
    .teardown_node          = v4l2_teardown_node,
    .validate_node_index    = v4l2_validate_node_index,
    .init_node_state        = v4l2_init_node_state,
    .destroy_node_state     = v4l2_destroy_node_state,
    .handle_command         = v4l2_handle_command,
    .on_bridge_reply        = v4l2_on_bridge_reply,
    .handle_disconnect      = v4l2_handle_disconnect,
    .on_provider_disconnect = v4l2_on_provider_disconnect,
};

__attribute__((constructor)) static void v4l2_broker_register(void) {
    broker_register_manager(&kV4l2BrokerManager);
}
