/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Master control-plane and per-provider async mailroom definitions for the Android Bridge.
#ifndef BRIDGE_INTERNAL_H
#define BRIDGE_INTERNAL_H

#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include "vsouchi_ipc.h"

#define MAX_BRIDGE_SUBSYSTEMS   8
#define MAX_BRIDGE_PROVIDERS    16
#define MAX_PENDING_CTRL_REQS   32
#define BRIDGE_CTRL_TIMEOUT_SEC 4

typedef struct BridgeProviderChannel BridgeProviderChannel;
typedef struct BridgeProviderOps BridgeProviderOps;
typedef struct BridgeSubsystemOps BridgeSubsystemOps;

struct BridgeProviderOps {
    uint32_t subsystem_id;
    const char *name;
    int (*dispatch)(BridgeProviderChannel *channel, const IpcOutboundHeader *hdr,
                    const void *payload, uint32_t kernel_version);
    void (*on_reset)(BridgeProviderChannel *channel, int32_t reason_status);
    void (*cleanup)(BridgeProviderChannel *channel);
};

struct BridgeProviderChannel {
    uint32_t provider_id;
    uint32_t subsystem_id;
    char name[32];
    int stream_fd;
    pthread_mutex_t tx_mutex;
    pthread_t reader_tid;
    int reader_started;
    volatile int active;
    int refcount;
    const BridgeProviderOps *ops;
    void *user_data;
};

struct BridgeSubsystemOps {
    const char *name;
    void (*init)(JNIEnv *env, jobject thiz);
    void (*cleanup)(JNIEnv *env, jobject thiz);
};

int bridge_register_subsystem(const BridgeSubsystemOps *ops);
void bridge_subsystems_init(JNIEnv *env, jobject thiz);
void bridge_subsystems_cleanup(JNIEnv *env, jobject thiz);

BridgeProviderChannel *bridge_register_provider(uint32_t subsystem_id, uint32_t provider_id,
                                                const char *name, const BridgeProviderOps *ops,
                                                void *user_data);
// Drops only the registry reference (and invokes ops->cleanup); caller must still release its own ref.
void bridge_unregister_provider(BridgeProviderChannel *channel);
void bridge_channel_retain(BridgeProviderChannel *channel);
void bridge_channel_release(BridgeProviderChannel *channel);

int bridge_register_node(uint32_t subsystem_id, uint32_t provider_id,
                         const char *name, const char *bus_info,
                         const void *meta, uint32_t meta_size,
                         int *out_node_index);
int bridge_unregister_node(uint32_t subsystem_id, uint32_t provider_id, int node_index);
int bridge_prune_stale_nodes(uint32_t subsystem_id, uint32_t provider_id);

int bridge_provider_send_reply(BridgeProviderChannel *channel, uint32_t subsystem_id,
                               uint32_t node_index, uint32_t client_fd,
                               int32_t status, const void *payload, uint32_t payload_size);
int bridge_provider_send_reply_fds(BridgeProviderChannel *channel, uint32_t subsystem_id,
                                   uint32_t node_index, uint32_t client_fd,
                                   int32_t status, const void *payload, uint32_t payload_size,
                                   const int *fds, int fd_count);
int bridge_provider_send_error(BridgeProviderChannel *channel, uint32_t subsystem_id,
                               uint32_t node_index, uint32_t client_fd, int32_t error_code);

#endif // BRIDGE_INTERNAL_H
