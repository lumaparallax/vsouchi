/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Helpers for framed control-plane and provider stream IPC over UNIX domain sockets.
#ifndef BRIDGE_IPC_H
#define BRIDGE_IPC_H

#include <stdint.h>
#include "vsouchi_ipc.h"

int send_single_fd(int socket, int fd_to_send);

int send_ctrl_msg_with_fd(int socket, const IpcCtrlHeader *hdr,
                          const void *payload, uint32_t payload_size,
                          int fd_to_send);

int send_provider_reply_with_fds(int socket, uint32_t subsystem_id,
                                 uint32_t node_index, uint32_t client_fd,
                                 int32_t status, const void *payload, uint32_t payload_size,
                                 const int *fds, int fd_count);

#endif // BRIDGE_IPC_H
