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

#define VSOUCHI_IPC_MAGIC    0x76654476 // "vDev"
#define VSOUCHI_PROTOCOL_VER 0x80000001U
#define VSOUCHI_PATH_MAX     1024

#define CMD_DISCONNECT       0x1D
#define CMD_POLL             0x21

#define BROKER_NACK_EBUSY    0xEE

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t video_index;
} IpcHandshakePacket;

typedef struct {
    uint32_t client_fd;
    uint32_t cmd;
} IpcOutboundHeader;

typedef struct {
    uint32_t client_fd;
    uint32_t payload_size;
    int32_t ipc_status;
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

#include "vsouchi_v4l2.h"

#endif // VSOUCHI_IPC_H
