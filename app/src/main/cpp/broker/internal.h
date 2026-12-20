/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Internal state, dynamic node registry, and subsystem manager definitions for the Broker daemon.
#ifndef BROKER_INTERNAL_H
#define BROKER_INTERNAL_H

#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "vsouchi_ipc.h"

#define MAX_PAYLOAD           VSOUCHI_MAX_PAYLOAD
#define MAX_BROKER_SUBSYSTEMS 8
#define MAX_BROKER_PROVIDERS  32
#define MAX_BROKER_NODES      64
#define MAX_NODE_META_SIZE    256

typedef struct ClientContext ClientContext;
typedef struct ProviderContext ProviderContext;
typedef struct VirtualNodeEntry VirtualNodeEntry;
typedef struct BrokerSubsystemManager BrokerSubsystemManager;

struct ClientContext {
    int client_fd;
    uint32_t subsystem_id;
    int node_index;
    VirtualNodeEntry *node;
    ProviderContext *provider;

    struct ClientContext *prev;
    struct ClientContext *next;
    pthread_mutex_t lock;
    pthread_cond_t cond;

    int waiting_reply;
    int32_t resp_status;
    uint32_t resp_size;
    char resp_payload[MAX_PAYLOAD];
    int response_ready;
    int fatal_error;

    int received_fds[32];
    int fd_count;
    int fd_send_index;
};

struct ProviderContext {
    uint32_t provider_id;
    uint32_t subsystem_id;
    char name[32];
    int stream_fd;
    pthread_mutex_t tx_mutex;
    int refcount;
    int active;
};

typedef enum {
    NODE_STATE_INIT = 0,
    NODE_STATE_ACTIVE,
    NODE_STATE_GRACE,
    NODE_STATE_DESTROYED
} VirtualNodeState;

struct VirtualNodeEntry {
    uint32_t subsystem_id;
    int node_index;
    uint32_t provider_id;
    int listen_fd;
    char name[32];
    char bus_info[32];
    uint8_t meta[MAX_NODE_META_SIZE];
    uint32_t meta_size;

    const BrokerSubsystemManager *manager;
    void *manager_state;

    pthread_mutex_t lock;
    int refcount;
    VirtualNodeState state;
};

static inline int broker_node_is_live(const VirtualNodeEntry *node) {
    if (!node) return 0;
    VirtualNodeState st = __atomic_load_n(&node->state, __ATOMIC_ACQUIRE);
    return (st == NODE_STATE_ACTIVE || st == NODE_STATE_GRACE);
}

struct BrokerSubsystemManager {
    uint32_t subsystem_id;
    const char *name;

    // Required layout and slot validation hooks
    int (*materialize_node)(const char *base_dir, VirtualNodeEntry *node);
    void (*teardown_node)(const char *base_dir, VirtualNodeEntry *node);
    int (*validate_node_index)(int node_index);

    // Optional concurrency and state hooks (NULL defaults to stateless multi-client pass-through)
    int (*init_node_state)(VirtualNodeEntry *node);
    void (*destroy_node_state)(VirtualNodeEntry *node);
    int (*handle_command)(ClientContext *ctx, VirtualNodeEntry *node, uint32_t cmd,
                          const void *payload, size_t payload_len);
    void (*on_bridge_reply)(ClientContext *ctx, VirtualNodeEntry *node, uint32_t cmd,
                            const void *req_payload, size_t req_len,
                            int32_t resp_status, const void *resp_payload, size_t resp_len);
    void (*handle_disconnect)(ClientContext *ctx, VirtualNodeEntry *node);
    void (*on_provider_disconnect)(VirtualNodeEntry *node);
};

extern ClientContext *g_clients_head;
extern int g_active_clients;
extern pthread_mutex_t g_clients_mutex;

extern int g_master_bridge_fd;
extern pthread_mutex_t g_master_tx_mutex;
extern pthread_cond_t g_master_cond;

int broker_ensure_bridge(VirtualNodeEntry *node);
int broker_send_ctrl_event(uint32_t msg_type, int32_t status, const void *payload, uint32_t payload_size);
void* clerk_thread_func(void* arg);

// Subsystem manager registration
int broker_register_manager(const BrokerSubsystemManager *manager);
const BrokerSubsystemManager *broker_get_manager(uint32_t subsystem_id);

// Dynamic provider & virtual node registry
void broker_registry_init(const char *base_dir);
int broker_create_node_listener(const char *sock_path);

int broker_registry_get_wake_fd(void);
void broker_registry_drain_wake_fd(void);
int broker_registry_collect_listeners(struct pollfd *pfds, VirtualNodeEntry **out_nodes, int max_pfds);

ProviderContext *broker_registry_register_provider(uint32_t subsystem_id, uint32_t provider_id,
                                                   const char *name, int stream_fd);
void broker_registry_unregister_provider(uint32_t provider_id);
int broker_registry_on_provider_disconnect(ProviderContext *provider);
void broker_registry_on_master_disconnect(void);
ProviderContext *broker_registry_retain_provider(uint32_t provider_id);
ProviderContext *broker_registry_retain_node_provider(VirtualNodeEntry *node);
int broker_registry_wait_for_node_provider(VirtualNodeEntry *node, const struct timespec *abs_timeout);
void broker_registry_release_provider(ProviderContext *provider);

int broker_registry_register_node(const IpcNodeDesc *desc, const void *meta, uint32_t meta_size,
                                  int *out_node_index);
int broker_registry_unregister_node(uint32_t subsystem_id, int node_index);
int broker_registry_prune_stale_nodes(uint32_t subsystem_id, uint32_t provider_id);
VirtualNodeEntry *broker_registry_retain_node(uint32_t subsystem_id, int node_index);
void broker_registry_release_node(VirtualNodeEntry *node);
void broker_registry_teardown_all(void);

int broker_send_to_provider_ctx(ProviderContext *provider, const IpcOutboundHeader *hdr,
                                const void *payload, size_t payload_len);
int broker_send_to_provider(uint32_t provider_id, const IpcOutboundHeader *hdr,
                            const void *payload, size_t payload_len);

#endif // BROKER_INTERNAL_H
