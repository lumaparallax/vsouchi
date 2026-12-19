/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Shared core IPC framing and transport definitions for the vSouchi routing pipeline.
#ifndef VSOUCHI_IPC_H
#define VSOUCHI_IPC_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define VSOUCHI_IPC_MAGIC        0x76654476 // "vDev"
#define VSOUCHI_PROTOCOL_VER     0x80000002U
#define VSOUCHI_PATH_MAX         1024
#define VSOUCHI_MAX_PAYLOAD      8192

// Subsystem identifiers
#define SUBSYSTEM_ID_NONE        0U
#define SUBSYSTEM_ID_V4L2        1U

// Master control-plane message flags
#define CTRL_FLAG_REQUEST        0x01U
#define CTRL_FLAG_REPLY          0x02U
#define CTRL_FLAG_EVENT          0x04U

// Master control-plane opcodes
#define CTRL_REGISTER_PROVIDER   0x0101U
#define CTRL_UNREGISTER_PROVIDER 0x0102U
#define CTRL_REGISTER_NODE       0x0103U
#define CTRL_UNREGISTER_NODE     0x0104U
#define CTRL_RESET_PROVIDER      0x0105U
#define CTRL_PRUNE_NODES         0x0106U

// Generic provider stream commands
#define CMD_DISCONNECT           0x1D
#define CMD_POLL                 0x21

#define BROKER_NACK_EBUSY        0xEE

typedef struct {
    uint32_t msg_type;
    uint32_t flags;
    uint32_t req_id;
    int32_t  status;
    uint32_t payload_size;
} IpcCtrlHeader;

typedef struct {
    uint32_t subsystem_id;
    uint32_t provider_id;
    char     name[32];
} IpcProviderDesc;

typedef struct {
    uint32_t subsystem_id;
    uint32_t provider_id;
} IpcPruneNodesDesc;

typedef struct {
    uint32_t subsystem_id;
    uint32_t provider_id;
    int32_t  assigned_node_index;
    char     name[32];
    char     bus_info[32];
    uint32_t meta_size;
} IpcNodeDesc;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t subsystem_id;
    uint32_t node_index;
} IpcHandshakePacket;

typedef struct {
    uint32_t subsystem_id;
    uint32_t node_index;
    uint32_t client_fd;
    uint32_t cmd;
    uint32_t payload_size;
} IpcOutboundHeader;

typedef struct {
    uint32_t subsystem_id;
    uint32_t node_index;
    uint32_t client_fd;
    uint32_t payload_size;
    int32_t  ipc_status;
} IpcInboundHeader;

static inline const char* vsouchi_get_vdev_path(void) {
    static _Thread_local char path[VSOUCHI_PATH_MAX];

    const char* env = getenv("VDEV_PATH");
    if (env && env[0] != '\0') {
        snprintf(path, sizeof(path), "%s", env);
        return path;
    }

    const char* tmp = getenv("TMPDIR");
    if (tmp && tmp[0] != '\0') {
        snprintf(path, sizeof(path), "%s/vdev", tmp);
        return path;
    }

    const char* prefix = getenv("PREFIX");
    if (prefix && prefix[0] != '\0') {
        snprintf(path, sizeof(path), "%s/tmp/vdev", prefix);
        return path;
    }

    return "/tmp/vdev";
}

#endif // VSOUCHI_IPC_H
