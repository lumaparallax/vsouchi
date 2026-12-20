/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Master control-plane async mailroom and per-provider stream channel management for the Bridge.
#define _GNU_SOURCE
#include <jni.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <android/log.h>
#include "vsouchi_ipc.h"
#include "bridge/ipc.h"
#include "bridge/internal.h"

#define TAG "vSouchi:BridgeCore"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#ifndef KERNEL_VERSION
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#endif

typedef struct {
    int in_use;
    uint32_t req_id;
    int done;
    int32_t status;
    uint32_t reply_size;
    uint8_t reply_payload[VSOUCHI_MAX_PAYLOAD];
    pthread_cond_t cond;
} PendingCtrlReq;

static int g_master_fd = -1;
static volatile int g_master_loop_running = 0;
static uint32_t g_kernel_version = 0;

static pthread_mutex_t g_master_ctrl_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_master_ctrl_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_master_tx_mutex = PTHREAD_MUTEX_INITIALIZER;

static PendingCtrlReq g_pending_reqs[MAX_PENDING_CTRL_REQS];
static int g_pending_reqs_initialized = 0;
static uint32_t g_next_req_id = 1;

static const BridgeSubsystemOps *g_subsystems[MAX_BRIDGE_SUBSYSTEMS];
static int g_subsystem_count = 0;

static BridgeProviderChannel *g_channels[MAX_BRIDGE_PROVIDERS];
static pthread_mutex_t g_providers_mutex = PTHREAD_MUTEX_INITIALIZER;

static void ensure_pending_reqs_init_locked(void) {
    if (!g_pending_reqs_initialized) {
        for (int i = 0; i < MAX_PENDING_CTRL_REQS; i++) {
            pthread_cond_init(&g_pending_reqs[i].cond, NULL);
        }
        g_pending_reqs_initialized = 1;
    }
}

static uint32_t get_real_kernel_version(void) {
    struct utsname un;
    if (uname(&un) == 0) {
        int major = 0, minor = 0, rev = 0;
        sscanf(un.release, "%d.%d.%d", &major, &minor, &rev);
        return KERNEL_VERSION(major, minor, rev);
    }
    return KERNEL_VERSION(5, 10, 0);
}

static int read_exact_ipc(int fd, void *buf, size_t count) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < count) {
        ssize_t n = read(fd, p + total, count - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

int bridge_register_subsystem(const BridgeSubsystemOps *ops) {
    if (!ops || g_subsystem_count >= MAX_BRIDGE_SUBSYSTEMS) {
        return -1;
    }
    g_subsystems[g_subsystem_count++] = ops;
    return 0;
}

void bridge_subsystems_init(JNIEnv *env, jobject thiz) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->init) {
            g_subsystems[i]->init(env, thiz);
        }
    }
}

void bridge_subsystems_cleanup(JNIEnv *env, jobject thiz) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->cleanup) {
            g_subsystems[i]->cleanup(env, thiz);
        }
    }
}

void bridge_channel_retain(BridgeProviderChannel *channel) {
    if (!channel) return;
    pthread_mutex_lock(&g_providers_mutex);
    channel->refcount++;
    pthread_mutex_unlock(&g_providers_mutex);
}

void bridge_channel_release(BridgeProviderChannel *channel) {
    if (!channel) return;
    int destroy = 0;
    pthread_mutex_lock(&g_providers_mutex);
    channel->refcount--;
    if (channel->refcount <= 0) {
        destroy = 1;
    }
    pthread_mutex_unlock(&g_providers_mutex);

    if (destroy) {
        pthread_mutex_lock(&channel->tx_mutex);
        if (channel->stream_fd >= 0) {
            close(channel->stream_fd);
            channel->stream_fd = -1;
        }
        pthread_mutex_unlock(&channel->tx_mutex);
        pthread_mutex_destroy(&channel->tx_mutex);
        free(channel);
    }
}

static int bridge_send_ctrl_request(uint32_t msg_type,
                                    const void *req_payload, uint32_t req_size,
                                    int fd_to_send,
                                    void *reply_buf, uint32_t reply_buf_cap,
                                    uint32_t *out_reply_size) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += BRIDGE_CTRL_TIMEOUT_SEC;

    pthread_mutex_lock(&g_master_ctrl_mutex);
    ensure_pending_reqs_init_locked();

    while (g_master_fd >= 0 && !g_master_loop_running) {
        int rc = pthread_cond_timedwait(&g_master_ctrl_cond, &g_master_ctrl_mutex, &ts);
        if (rc == ETIMEDOUT && !g_master_loop_running) {
            pthread_mutex_unlock(&g_master_ctrl_mutex);
            return -ETIMEDOUT;
        }
    }

    if (g_master_fd < 0 || !g_master_loop_running) {
        pthread_mutex_unlock(&g_master_ctrl_mutex);
        return -ENODEV;
    }

    int slot = -1;
    for (int i = 0; i < MAX_PENDING_CTRL_REQS; i++) {
        if (!g_pending_reqs[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_master_ctrl_mutex);
        return -EBUSY;
    }

    uint32_t req_id = g_next_req_id++;
    if (g_next_req_id == 0) g_next_req_id = 1;

    PendingCtrlReq *pending = &g_pending_reqs[slot];
    pending->in_use = 1;
    pending->req_id = req_id;
    pending->done = 0;
    pending->status = -EIO;
    pending->reply_size = 0;

    int master_fd = g_master_fd;
    pthread_mutex_unlock(&g_master_ctrl_mutex);

    IpcCtrlHeader hdr = {
        .msg_type     = msg_type,
        .flags        = CTRL_FLAG_REQUEST,
        .req_id       = req_id,
        .status       = 0,
        .payload_size = req_size
    };

    int send_rc = -ENODEV;
    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_fd == master_fd && g_master_fd >= 0) {
        send_rc = send_ctrl_msg_with_fd(g_master_fd, &hdr, req_payload, req_size, fd_to_send);
    }
    pthread_mutex_unlock(&g_master_tx_mutex);

    if (send_rc < 0) {
        pthread_mutex_lock(&g_master_ctrl_mutex);
        pending->in_use = 0;
        pthread_mutex_unlock(&g_master_ctrl_mutex);
        return send_rc;
    }

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += BRIDGE_CTRL_TIMEOUT_SEC;

    pthread_mutex_lock(&g_master_ctrl_mutex);
    while (!pending->done && g_master_loop_running) {
        int rc = pthread_cond_timedwait(&pending->cond, &g_master_ctrl_mutex, &ts);
        if (rc == ETIMEDOUT && !pending->done) {
            break;
        }
    }

    if (!pending->done) {
        int err = g_master_loop_running ? -ETIMEDOUT : -ENODEV;
        pending->in_use = 0;
        pthread_mutex_unlock(&g_master_ctrl_mutex);
        return err;
    }

    int32_t status = pending->status;
    uint32_t rsize = pending->reply_size;
    if (reply_buf && reply_buf_cap > 0 && rsize > 0) {
        uint32_t copy_len = (rsize < reply_buf_cap) ? rsize : reply_buf_cap;
        memcpy(reply_buf, pending->reply_payload, copy_len);
    }
    if (out_reply_size) {
        *out_reply_size = rsize;
    }
    pending->in_use = 0;
    pthread_mutex_unlock(&g_master_ctrl_mutex);

    return status;
}

static void send_master_ctrl_reply_internal(int master_fd, uint32_t msg_type, uint32_t req_id, int32_t status) {
    IpcCtrlHeader reply = {
        .msg_type     = msg_type,
        .flags        = CTRL_FLAG_REPLY,
        .req_id       = req_id,
        .status       = status,
        .payload_size = 0
    };

    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_fd == master_fd && g_master_fd >= 0) {
        send_ctrl_msg_with_fd(g_master_fd, &reply, NULL, 0, -1);
    }
    pthread_mutex_unlock(&g_master_tx_mutex);
}

static void* provider_stream_reader_thread(void* arg) {
    BridgeProviderChannel *channel = (BridgeProviderChannel *)arg;
    int stream_fd = channel->stream_fd;
    uint8_t payload[VSOUCHI_MAX_PAYLOAD];

    while (channel->active) {
        IpcOutboundHeader hdr;
        if (read_exact_ipc(stream_fd, &hdr, sizeof(hdr)) != 0) {
            break;
        }

        if (hdr.payload_size > VSOUCHI_MAX_PAYLOAD) {
            LOGE("Provider %u received oversized payload: %u", channel->provider_id, hdr.payload_size);
            break;
        }

        if (hdr.payload_size > 0) {
            if (read_exact_ipc(stream_fd, payload, hdr.payload_size) != 0) {
                break;
            }
        }

        if (!channel->active) {
            break;
        }

        int rc = -ENOSYS;
        if (channel->ops && channel->ops->dispatch) {
            rc = channel->ops->dispatch(channel, &hdr,
                                        (hdr.payload_size > 0) ? payload : NULL,
                                        g_kernel_version);
        }

        if (rc == -ENOSYS || rc == -ENOTSUP) {
            bridge_provider_send_error(channel, hdr.subsystem_id, hdr.node_index, hdr.client_fd, ENOSYS);
        } else if (rc < 0) {
            break;
        }
    }

    bridge_channel_release(channel);
    return NULL;
}

BridgeProviderChannel *bridge_register_provider(uint32_t subsystem_id, uint32_t provider_id,
                                                const char *name, const BridgeProviderOps *ops,
                                                void *user_data) {
    if (!ops) return NULL;

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        LOGE("socketpair failed for provider %u: errno=%d", provider_id, errno);
        return NULL;
    }

    BridgeProviderChannel *channel = (BridgeProviderChannel *)calloc(1, sizeof(BridgeProviderChannel));
    if (!channel) {
        close(sv[0]);
        close(sv[1]);
        return NULL;
    }

    channel->provider_id = provider_id;
    channel->subsystem_id = subsystem_id;
    if (name) {
        snprintf(channel->name, sizeof(channel->name), "%s", name);
    }
    channel->stream_fd = sv[1];
    pthread_mutex_init(&channel->tx_mutex, NULL);
    channel->active = 1;
    channel->refcount = 3; // registry slot + reader thread + returned caller handle
    channel->ops = ops;
    channel->user_data = user_data;

    pthread_mutex_lock(&g_providers_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_BRIDGE_PROVIDERS; i++) {
        if (!g_channels[i]) {
            slot = i;
            g_channels[i] = channel;
            break;
        }
    }
    pthread_mutex_unlock(&g_providers_mutex);

    if (slot < 0) {
        close(sv[0]);
        close(sv[1]);
        pthread_mutex_destroy(&channel->tx_mutex);
        free(channel);
        return NULL;
    }

    if (pthread_create(&channel->reader_tid, NULL, provider_stream_reader_thread, channel) != 0) {
        pthread_mutex_lock(&g_providers_mutex);
        if (g_channels[slot] == channel) g_channels[slot] = NULL;
        pthread_mutex_unlock(&g_providers_mutex);

        close(sv[0]);
        close(sv[1]);
        pthread_mutex_destroy(&channel->tx_mutex);
        free(channel);
        return NULL;
    }
    channel->reader_started = 1;
    pthread_detach(channel->reader_tid);

    IpcProviderDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.subsystem_id = subsystem_id;
    desc.provider_id = provider_id;
    snprintf(desc.name, sizeof(desc.name), "%s", channel->name);

    int rc = bridge_send_ctrl_request(CTRL_REGISTER_PROVIDER, &desc, sizeof(desc), sv[0], NULL, 0, NULL);
    close(sv[0]); // Broker now owns its transferred endpoint

    if (rc < 0) {
        LOGE("CTRL_REGISTER_PROVIDER failed for provider %u: rc=%d", provider_id, rc);
        pthread_mutex_lock(&g_providers_mutex);
        if (g_channels[slot] == channel) {
            g_channels[slot] = NULL;
            channel->active = 0;
            channel->refcount--; // drop registry ref
        }
        pthread_mutex_unlock(&g_providers_mutex);

        pthread_mutex_lock(&channel->tx_mutex);
        if (channel->stream_fd >= 0) {
            shutdown(channel->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&channel->tx_mutex);

        bridge_channel_release(channel); // drop caller ref (reader thread releases final ref)
        return NULL;
    }

    return channel;
}

void bridge_unregister_provider(BridgeProviderChannel *channel) {
    if (!channel) return;

    int was_in_registry = 0;
    uint32_t subsystem_id = channel->subsystem_id;
    uint32_t provider_id = channel->provider_id;

    pthread_mutex_lock(&g_providers_mutex);
    for (int i = 0; i < MAX_BRIDGE_PROVIDERS; i++) {
        if (g_channels[i] == channel) {
            g_channels[i] = NULL;
            channel->active = 0;
            was_in_registry = 1;
            // Registry ref is transferred locally and released after ops->cleanup
            break;
        }
    }
    pthread_mutex_unlock(&g_providers_mutex);

    if (was_in_registry) {
        IpcProviderDesc desc;
        memset(&desc, 0, sizeof(desc));
        desc.subsystem_id = subsystem_id;
        desc.provider_id = provider_id;
        bridge_send_ctrl_request(CTRL_UNREGISTER_PROVIDER, &desc, sizeof(desc), -1, NULL, 0, NULL);

        pthread_mutex_lock(&channel->tx_mutex);
        if (channel->stream_fd >= 0) {
            shutdown(channel->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&channel->tx_mutex);

        if (channel->ops && channel->ops->cleanup) {
            channel->ops->cleanup(channel);
        }
        bridge_channel_release(channel); // drop registry ref; caller retains its own ref
    }
}

static void handle_provider_reset(uint32_t provider_id, int32_t reason_status) {
    BridgeProviderChannel *target = NULL;

    pthread_mutex_lock(&g_providers_mutex);
    for (int i = 0; i < MAX_BRIDGE_PROVIDERS; i++) {
        if (g_channels[i] && g_channels[i]->provider_id == provider_id) {
            target = g_channels[i];
            g_channels[i] = NULL;
            target->active = 0;
            // Transfer registry ref into temporary local ref for reset callback
            break;
        }
    }
    pthread_mutex_unlock(&g_providers_mutex);

    if (!target) return;

    pthread_mutex_lock(&target->tx_mutex);
    if (target->stream_fd >= 0) {
        shutdown(target->stream_fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&target->tx_mutex);

    if (target->ops && target->ops->on_reset) {
        target->ops->on_reset(target, reason_status);
    }

    bridge_channel_release(target);
}

static void bridge_teardown_all_providers(void) {
    BridgeProviderChannel *snapshot[MAX_BRIDGE_PROVIDERS];
    int count = 0;

    pthread_mutex_lock(&g_providers_mutex);
    for (int i = 0; i < MAX_BRIDGE_PROVIDERS; i++) {
        if (g_channels[i]) {
            snapshot[count] = g_channels[i];
            g_channels[i] = NULL;
            snapshot[count]->active = 0;
            // Registry ref is transferred into snapshot[count] and released after cleanup
            count++;
        }
    }
    pthread_mutex_unlock(&g_providers_mutex);

    for (int i = 0; i < count; i++) {
        BridgeProviderChannel *ch = snapshot[i];
        pthread_mutex_lock(&ch->tx_mutex);
        if (ch->stream_fd >= 0) {
            shutdown(ch->stream_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&ch->tx_mutex);

        if (ch->ops && ch->ops->cleanup) {
            ch->ops->cleanup(ch);
        }
        bridge_channel_release(ch);
    }
}

int bridge_register_node(uint32_t subsystem_id, uint32_t provider_id,
                         const char *name, const char *bus_info,
                         const void *meta, uint32_t meta_size,
                         int *out_node_index) {
    if (!out_node_index || meta_size > 256) return -EINVAL;

    uint8_t req_buf[sizeof(IpcNodeDesc) + 256];
    IpcNodeDesc *desc = (IpcNodeDesc *)req_buf;
    memset(desc, 0, sizeof(IpcNodeDesc));
    desc->subsystem_id = subsystem_id;
    desc->provider_id = provider_id;
    desc->assigned_node_index = -1;
    if (name) {
        snprintf(desc->name, sizeof(desc->name), "%s", name);
    }
    if (bus_info) {
        snprintf(desc->bus_info, sizeof(desc->bus_info), "%s", bus_info);
    }
    desc->meta_size = meta_size;

    if (meta && meta_size > 0) {
        memcpy(req_buf + sizeof(IpcNodeDesc), meta, meta_size);
    }

    IpcNodeDesc reply_desc;
    memset(&reply_desc, 0, sizeof(reply_desc));
    uint32_t reply_size = 0;

    int rc = bridge_send_ctrl_request(CTRL_REGISTER_NODE,
                                      req_buf, (uint32_t)(sizeof(IpcNodeDesc) + meta_size),
                                      -1,
                                      &reply_desc, sizeof(reply_desc), &reply_size);
    if (rc < 0) return rc;
    if (reply_size < sizeof(IpcNodeDesc) || reply_desc.assigned_node_index < 0) {
        return -EIO;
    }

    *out_node_index = reply_desc.assigned_node_index;
    return 0;
}

int bridge_unregister_node(uint32_t subsystem_id, uint32_t provider_id, int node_index) {
    IpcNodeDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.subsystem_id = subsystem_id;
    desc.provider_id = provider_id;
    desc.assigned_node_index = node_index;

    return bridge_send_ctrl_request(CTRL_UNREGISTER_NODE, &desc, sizeof(desc), -1, NULL, 0, NULL);
}

int bridge_prune_stale_nodes(uint32_t subsystem_id, uint32_t provider_id) {
    IpcPruneNodesDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.subsystem_id = subsystem_id;
    desc.provider_id = provider_id;

    return bridge_send_ctrl_request(CTRL_PRUNE_NODES, &desc, sizeof(desc), -1, NULL, 0, NULL);
}

int bridge_provider_send_reply(BridgeProviderChannel *channel, uint32_t subsystem_id,
                               uint32_t node_index, uint32_t client_fd,
                               int32_t status, const void *payload, uint32_t payload_size) {
    return bridge_provider_send_reply_fds(channel, subsystem_id, node_index, client_fd,
                                          status, payload, payload_size, NULL, 0);
}

int bridge_provider_send_reply_fds(BridgeProviderChannel *channel, uint32_t subsystem_id,
                                   uint32_t node_index, uint32_t client_fd,
                                   int32_t status, const void *payload, uint32_t payload_size,
                                   const int *fds, int fd_count) {
    if (!channel) return -EINVAL;

    int rc = -ENODEV;
    pthread_mutex_lock(&channel->tx_mutex);
    if (channel->active && channel->stream_fd >= 0) {
        rc = send_provider_reply_with_fds(channel->stream_fd, subsystem_id, node_index, client_fd,
                                          status, payload, payload_size, fds, fd_count);
    }
    pthread_mutex_unlock(&channel->tx_mutex);
    return rc;
}

int bridge_provider_send_error(BridgeProviderChannel *channel, uint32_t subsystem_id,
                               uint32_t node_index, uint32_t client_fd, int32_t error_code) {
    int32_t neg_err = (error_code > 0) ? -error_code : error_code;
    return bridge_provider_send_reply_fds(channel, subsystem_id, node_index, client_fd,
                                          neg_err, NULL, 0, NULL, 0);
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    JNIEnv* env;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) return -1;
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL Java_io_github_lumaparallax_vsouchi_NativeBridge_nativeConnect(JNIEnv *env, jobject thiz, jint uds_fd) {
    (void)env;
    (void)thiz;
    if (uds_fd < 0) return JNI_FALSE;

    pthread_mutex_lock(&g_master_ctrl_mutex);
    g_master_fd = uds_fd;
    pthread_mutex_unlock(&g_master_ctrl_mutex);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_NativeBridge_nativeInitProviders(JNIEnv *env, jobject thiz) {
    bridge_subsystems_init(env, thiz);
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_NativeBridge_nativeStartLoop(JNIEnv *env, jobject thiz, jint socket_fd) {
    if (g_kernel_version == 0) {
        g_kernel_version = get_real_kernel_version();
    }

    pthread_mutex_lock(&g_master_ctrl_mutex);
    ensure_pending_reqs_init_locked();
    g_master_fd = socket_fd;
    g_master_loop_running = 1;
    pthread_cond_broadcast(&g_master_ctrl_cond);
    pthread_mutex_unlock(&g_master_ctrl_mutex);

    uint8_t payload[VSOUCHI_MAX_PAYLOAD];

    while (1) {
        IpcCtrlHeader hdr;
        if (read_exact_ipc(socket_fd, &hdr, sizeof(hdr)) != 0) {
            break;
        }

        if (hdr.payload_size > VSOUCHI_MAX_PAYLOAD) {
            LOGE("Master loop received oversized control payload: %u", hdr.payload_size);
            break;
        }

        if (hdr.payload_size > 0) {
            if (read_exact_ipc(socket_fd, payload, hdr.payload_size) != 0) {
                break;
            }
        }

        if (hdr.flags & CTRL_FLAG_REPLY) {
            pthread_mutex_lock(&g_master_ctrl_mutex);
            for (int i = 0; i < MAX_PENDING_CTRL_REQS; i++) {
                if (g_pending_reqs[i].in_use && g_pending_reqs[i].req_id == hdr.req_id) {
                    g_pending_reqs[i].status = hdr.status;
                    g_pending_reqs[i].reply_size = hdr.payload_size;
                    if (hdr.payload_size > 0) {
                        memcpy(g_pending_reqs[i].reply_payload, payload, hdr.payload_size);
                    }
                    g_pending_reqs[i].done = 1;
                    pthread_cond_signal(&g_pending_reqs[i].cond);
                    break;
                }
            }
            pthread_mutex_unlock(&g_master_ctrl_mutex);
        } else if (hdr.msg_type == CTRL_RESET_PROVIDER) {
            if (hdr.payload_size >= sizeof(IpcProviderDesc)) {
                IpcProviderDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                LOGI("Master received CTRL_RESET_PROVIDER for provider %u (status=%d)",
                     desc.provider_id, hdr.status);
                handle_provider_reset(desc.provider_id, hdr.status);
            }
        } else if (hdr.flags & CTRL_FLAG_REQUEST) {
            send_master_ctrl_reply_internal(socket_fd, hdr.msg_type, hdr.req_id, -ENOSYS);
        }
    }

    pthread_mutex_lock(&g_master_ctrl_mutex);
    g_master_loop_running = 0;
    pthread_mutex_lock(&g_master_tx_mutex);
    if (g_master_fd == socket_fd) {
        g_master_fd = -1;
    }
    pthread_mutex_unlock(&g_master_tx_mutex);
    for (int i = 0; i < MAX_PENDING_CTRL_REQS; i++) {
        if (g_pending_reqs[i].in_use && !g_pending_reqs[i].done) {
            g_pending_reqs[i].status = -ENODEV;
            g_pending_reqs[i].done = 1;
            pthread_cond_signal(&g_pending_reqs[i].cond);
        }
    }
    pthread_cond_broadcast(&g_master_ctrl_cond);
    pthread_mutex_unlock(&g_master_ctrl_mutex);

    bridge_teardown_all_providers();
    bridge_subsystems_cleanup(env, thiz);

    if (socket_fd >= 0) {
        close(socket_fd);
    }
}
