/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Internal state and subsystem-agnostic routing definitions for the Broker daemon.
#ifndef BROKER_INTERNAL_H
#define BROKER_INTERNAL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "vsouchi_ipc.h"

#define MAX_PAYLOAD 8192
#define MAX_BROKER_SUBSYSTEMS 8

typedef struct ClientContext {
    int client_fd;
    int video_index;
    struct ClientContext *prev;
    struct ClientContext *next;
    pthread_mutex_t lock;
    pthread_cond_t cond;

    int32_t resp_status;
    uint32_t resp_size;
    char resp_payload[MAX_PAYLOAD];
    int response_ready;
    int fatal_error;

    int received_fds[32];
    int fd_count;
    int fd_send_index;
} ClientContext;

typedef struct {
    const char *name;
    void (*init_nodes)(const char *base_dir);
    void (*cleanup_nodes)(const char *base_dir);
    int (*get_socket_path)(const char *base_dir, char *out_path, size_t max_len);
    void (*init_watchdog)(void);
    int (*validate_device_index)(int device_index);
    int (*handle_command)(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len);
    void (*on_bridge_reply)(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                            int32_t resp_status, const void *resp_payload, size_t resp_len);
    void (*handle_disconnect)(ClientContext *ctx);
} BrokerSubsystemOps;

extern ClientContext *g_clients_head;
extern int g_active_clients;
extern pthread_mutex_t g_clients_mutex;

extern int g_bridge_fd;
extern pthread_mutex_t g_bridge_tx_mutex;
extern pthread_cond_t g_bridge_cond;

int broker_ensure_bridge(void);
void* clerk_thread_func(void* arg);

int broker_register_subsystem(const BrokerSubsystemOps *ops);
void broker_subsystems_init_nodes(const char *base_dir);
void broker_subsystems_cleanup_nodes(const char *base_dir);
int broker_subsystems_get_socket_path(const char *base_dir, char *out_path, size_t max_len);
void broker_subsystems_init_watchdog(void);
int broker_subsystems_validate_index(int device_index);
int broker_subsystems_handle_command(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len);
void broker_subsystems_on_bridge_reply(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                                       int32_t resp_status, const void *resp_payload, size_t resp_len);
void broker_subsystems_handle_disconnect(ClientContext *ctx);

#endif // BROKER_INTERNAL_H
