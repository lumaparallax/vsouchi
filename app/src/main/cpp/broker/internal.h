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

extern ClientContext *g_clients_head;
extern int g_active_clients;
extern pthread_mutex_t g_clients_mutex;

extern int g_bridge_fd;
extern pthread_mutex_t g_bridge_tx_mutex;
extern pthread_cond_t g_bridge_cond;

int broker_ensure_bridge(void);
void* clerk_thread_func(void* arg);

// Generic Subsystem Hooks (Implemented by specific subsystem monitors, e.g., V4L2)
void subsystem_init_nodes(const char *base_dir);
void subsystem_cleanup_nodes(const char *base_dir);
int subsystem_get_socket_path(const char *base_dir, char *out_path, size_t max_len);
int subsystem_validate_video_index(int video_index);
int subsystem_handle_command(ClientContext *ctx, uint32_t cmd, const void *payload, size_t payload_len);
void subsystem_on_bridge_reply(ClientContext *ctx, uint32_t cmd, const void *req_payload, size_t req_len,
                               int32_t resp_status, const void *resp_payload, size_t resp_len);
void subsystem_handle_disconnect(ClientContext *ctx);
void subsystem_init_watchdog(void);

#endif // BROKER_INTERNAL_H
