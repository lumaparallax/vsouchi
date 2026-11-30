/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Manages V4L2 stream locks, access priority, and hardware debounce watchdogs per node.
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/uio.h>
#include <linux/videodev2.h>
#include "broker/internal.h"
#include "vsouchi_ipc.h"

typedef struct {
    int node_index;
    int buffer_owner_fd;
    int is_streaming;
    enum v4l2_priority current_prio;
    int prio_owner_fd;

    pthread_mutex_t lock;
    pthread_cond_t watchdog_cond;
    int watchdog_pending;
} V4L2NodeState;

static V4L2NodeState g_nodes[MAX_V4L2_NODES];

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

static void* disconnect_watchdog_func(void* arg) {
    V4L2NodeState *node = (V4L2NodeState *)arg;

    pthread_mutex_lock(&node->lock);
    while (1) {
        while (node->watchdog_pending == 0) {
            pthread_cond_wait(&node->watchdog_cond, &node->lock);
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500000000;
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000;
        }

        int rc = pthread_cond_timedwait(&node->watchdog_cond, &node->lock, &ts);

        /* Teardown hardware on watchdog expiry if reconnect did not abort */
        if (rc == ETIMEDOUT && node->watchdog_pending == 1) {
            printf("[Broker/V4L2] Node %d: 500ms elapsed. Issuing hardware teardown.\n", node->node_index);
            node->watchdog_pending = 0;
            pthread_mutex_unlock(&node->lock);

            IpcOutboundHeader hdr = { .client_fd = 0, .cmd = CMD_DISCONNECT };
            pthread_mutex_lock(&g_bridge_tx_mutex);
            if (g_bridge_fd >= 0) {
                write(g_bridge_fd, &hdr, sizeof(hdr));
            }
            pthread_mutex_unlock(&g_bridge_tx_mutex);

            pthread_mutex_lock(&node->lock);
        }
    }
    pthread_mutex_unlock(&node->lock);
    return NULL;
}

void subsystem_init_watchdog(void) {
    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        g_nodes[i].node_index = i;
        g_nodes[i].buffer_owner_fd = -1;
        g_nodes[i].is_streaming = 0;
        g_nodes[i].current_prio = V4L2_PRIORITY_DEFAULT;
        g_nodes[i].prio_owner_fd = -1;
        g_nodes[i].watchdog_pending = 0;
        pthread_mutex_init(&g_nodes[i].lock, NULL);
        pthread_cond_init(&g_nodes[i].watchdog_cond, NULL);

        pthread_t watchdog_tid;
        pthread_create(&watchdog_tid, NULL, disconnect_watchdog_func, &g_nodes[i]);
        pthread_detach(watchdog_tid);
    }
}

int subsystem_validate_node(int node_index) {
    return (node_index >= 0 && node_index < MAX_V4L2_NODES) ? 0 : -1;
}

static int is_mutating_command(uint32_t cmd) {
    return (cmd == CMD_REQBUFS || cmd == CMD_STREAMON || cmd == CMD_STREAMOFF ||
            cmd == CMD_S_FMT || cmd == CMD_S_PARM || cmd == CMD_QBUF ||
            cmd == CMD_DQBUF || cmd == CMD_S_CTRL || cmd == CMD_S_INPUT);
}

static int is_buffer_exclusive_command(uint32_t cmd) {
    return (cmd == CMD_REQBUFS || cmd == CMD_STREAMON || cmd == CMD_STREAMOFF ||
            cmd == CMD_S_FMT || cmd == CMD_S_PARM || cmd == CMD_QBUF ||
            cmd == CMD_DQBUF || cmd == CMD_S_INPUT);
}

int subsystem_handle_command(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len) {
    if (!ctx || subsystem_validate_node(ctx->node_index) < 0) {
        if (ctx) send_local_reply(ctx->client_fd, -ENODEV, NULL, 0);
        return -ENODEV;
    }

    V4L2NodeState *node = &g_nodes[ctx->node_index];
    pthread_mutex_lock(&node->lock);

    if (cmd == CMD_G_PRIORITY) {
        uint32_t prio = (uint32_t)node->current_prio;
        pthread_mutex_unlock(&node->lock);
        send_local_reply(ctx->client_fd, 0, &prio, sizeof(uint32_t));
        return 1;
    }

    if (cmd == CMD_S_PRIORITY) {
        if (!payload || payload_len < sizeof(uint32_t)) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        uint32_t req_prio = 0;
        memcpy(&req_prio, payload, sizeof(uint32_t));

        if (req_prio != V4L2_PRIORITY_BACKGROUND &&
            req_prio != V4L2_PRIORITY_INTERACTIVE &&
            req_prio != V4L2_PRIORITY_RECORD) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
            return -EINVAL;
        }

        if (node->current_prio == V4L2_PRIORITY_RECORD &&
            node->prio_owner_fd != -1 && node->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if ((enum v4l2_priority)req_prio < node->current_prio &&
            node->prio_owner_fd != -1 && node->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        node->current_prio = (enum v4l2_priority)req_prio;
        node->prio_owner_fd = (req_prio == V4L2_PRIORITY_DEFAULT) ? -1 : ctx->client_fd;
        pthread_mutex_unlock(&node->lock);
        send_local_reply(ctx->client_fd, 0, NULL, 0);
        return 1;
    }

    if (cmd == CMD_POLL) {
        int32_t streaming = node->is_streaming;
        pthread_mutex_unlock(&node->lock);
        send_local_reply(ctx->client_fd, 0, &streaming, sizeof(int32_t));
        return 1;
    }

    if (is_mutating_command(cmd)) {
        if (node->current_prio == V4L2_PRIORITY_RECORD &&
            node->prio_owner_fd != -1 && node->prio_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }
    }

    if (is_buffer_exclusive_command(cmd)) {
        if (node->buffer_owner_fd != -1 && node->buffer_owner_fd != ctx->client_fd) {
            pthread_mutex_unlock(&node->lock);
            send_local_reply(ctx->client_fd, -EBUSY, NULL, 0);
            return -EBUSY;
        }

        if (node->buffer_owner_fd == -1) {
            if (cmd == CMD_QBUF || cmd == CMD_DQBUF || cmd == CMD_STREAMON) {
                pthread_mutex_unlock(&node->lock);
                send_local_reply(ctx->client_fd, -EINVAL, NULL, 0);
                return -EINVAL;
            }
            if (node->watchdog_pending) {
                node->watchdog_pending = 0;
                pthread_cond_signal(&node->watchdog_cond);
            }
        }
    }

    pthread_mutex_unlock(&node->lock);
    return 0;
}

void subsystem_on_bridge_reply(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                               int32_t resp_status, const void *resp_payload, size_t resp_len) {
    (void)req_payload;
    (void)req_len;

    if (!ctx || resp_status != 0 || subsystem_validate_node(ctx->node_index) < 0) return;

    V4L2NodeState *node = &g_nodes[ctx->node_index];
    pthread_mutex_lock(&node->lock);

    if (cmd == CMD_REQBUFS && resp_payload && resp_len >= sizeof(IpcV4l2ReqBufs)) {
        IpcV4l2ReqBufs resp;
        memcpy(&resp, resp_payload, sizeof(IpcV4l2ReqBufs));
        if (resp.count > 0) {
            node->buffer_owner_fd = ctx->client_fd;
            node->watchdog_pending = 0;
            printf("[Broker/V4L2] Node %d: Shim %d acquired buffer ownership (%u buffers).\n",
                   node->node_index, ctx->client_fd, resp.count);
        } else if (node->buffer_owner_fd == ctx->client_fd) {
            node->buffer_owner_fd = -1;
            node->is_streaming = 0;
        }
    } else if (cmd == CMD_STREAMON) {
        if (node->buffer_owner_fd == ctx->client_fd) {
            node->is_streaming = 1;
        }
    } else if (cmd == CMD_STREAMOFF) {
        if (node->buffer_owner_fd == ctx->client_fd) {
            node->is_streaming = 0;
        }
    }

    pthread_mutex_unlock(&node->lock);
}

void subsystem_handle_disconnect(ClientContext *ctx) {
    if (!ctx || subsystem_validate_node(ctx->node_index) < 0) return;

    V4L2NodeState *node = &g_nodes[ctx->node_index];
    pthread_mutex_lock(&node->lock);

    if (node->prio_owner_fd == ctx->client_fd) {
        node->prio_owner_fd = -1;
        node->current_prio = V4L2_PRIORITY_DEFAULT;
    }

    if (node->buffer_owner_fd == ctx->client_fd) {
        printf("[Broker/V4L2] Node %d: Buffer owner (FD %d) exited. Starting 500ms teardown watchdog.\n",
               node->node_index, ctx->client_fd);
        node->buffer_owner_fd = -1;
        node->is_streaming = 0;
        node->watchdog_pending = 1;
        pthread_cond_signal(&node->watchdog_cond);
    }

    pthread_mutex_unlock(&node->lock);
}
