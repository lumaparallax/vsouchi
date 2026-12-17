/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Helpers for framed control-plane messages, provider stream replies, and SCM_RIGHTS transfers.
#define _GNU_SOURCE
#include <sys/socket.h>
#include <sys/uio.h>
#include <string.h>
#include <errno.h>
#include <android/log.h>
#include "bridge/ipc.h"

#define TAG "vSouchi:BridgeIPC"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static int send_iov_with_fds(int socket, const struct iovec *iov, int iov_cnt,
                             const int *fds, int fd_count) {
    if (socket < 0 || !iov || iov_cnt <= 0 || iov_cnt > 4) return -EINVAL;
    if (fd_count < 0 || fd_count > 32) return -EINVAL;

    struct iovec rem_iov[4];
    for (int i = 0; i < iov_cnt; i++) {
        rem_iov[i] = iov[i];
    }

    int idx = 0;
    int first_chunk = 1;
    char cmsg_buf[CMSG_SPACE(32 * sizeof(int))];

    while (idx < iov_cnt) {
        while (idx < iov_cnt && rem_iov[idx].iov_len == 0) {
            idx++;
        }
        if (idx >= iov_cnt) {
            break;
        }

        struct msghdr msg = {0};
        msg.msg_iov = &rem_iov[idx];
        msg.msg_iovlen = (size_t)(iov_cnt - idx);

        if (first_chunk && fds && fd_count > 0) {
            memset(cmsg_buf, 0, sizeof(cmsg_buf));
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = CMSG_SPACE((size_t)fd_count * sizeof(int));

            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN((size_t)fd_count * sizeof(int));
            memcpy(CMSG_DATA(cmsg), fds, (size_t)fd_count * sizeof(int));
        }

        ssize_t res;
        do {
            res = sendmsg(socket, &msg, MSG_NOSIGNAL);
        } while (res < 0 && errno == EINTR);

        if (res <= 0) {
            LOGE("send_iov_with_fds failed! errno: %d", errno);
            return -EIO;
        }

        first_chunk = 0;
        size_t sent = (size_t)res;
        while (sent > 0 && idx < iov_cnt) {
            if (sent >= rem_iov[idx].iov_len) {
                sent -= rem_iov[idx].iov_len;
                rem_iov[idx].iov_len = 0;
                idx++;
            } else {
                rem_iov[idx].iov_base = (char *)rem_iov[idx].iov_base + sent;
                rem_iov[idx].iov_len -= sent;
                sent = 0;
            }
        }
    }

    return 0;
}

int send_single_fd(int socket, int fd_to_send) {
    char m_buf[1] = {'F'};
    struct iovec io = { .iov_base = m_buf, .iov_len = 1 };
    int rc = send_iov_with_fds(socket, &io, 1, &fd_to_send, 1);
    return (rc == 0) ? 1 : -1;
}

int send_ctrl_msg_with_fd(int socket, const IpcCtrlHeader *hdr,
                          const void *payload, uint32_t payload_size,
                          int fd_to_send) {
    if (socket < 0 || !hdr) return -EINVAL;

    struct iovec iov[2];
    iov[0].iov_base = (void *)hdr;
    iov[0].iov_len = sizeof(IpcCtrlHeader);
    int iov_cnt = 1;

    if (payload && payload_size > 0) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_size;
        iov_cnt = 2;
    }

    return send_iov_with_fds(socket, iov, iov_cnt,
                             (fd_to_send >= 0) ? &fd_to_send : NULL,
                             (fd_to_send >= 0) ? 1 : 0);
}

int send_provider_reply_with_fds(int socket, uint32_t subsystem_id,
                                 uint32_t node_index, uint32_t client_fd,
                                 int32_t status, const void *payload, uint32_t payload_size,
                                 const int *fds, int fd_count) {
    if (socket < 0) return -EINVAL;
    if (fd_count < 0 || fd_count > 32) return -EINVAL;

    IpcInboundHeader hdr = {
        .subsystem_id = subsystem_id,
        .node_index   = node_index,
        .client_fd    = client_fd,
        .payload_size = payload_size,
        .ipc_status   = status
    };

    struct iovec iov[2];
    iov[0].iov_base = &hdr;
    iov[0].iov_len = sizeof(IpcInboundHeader);
    int iov_cnt = 1;

    if (payload && payload_size > 0) {
        iov[1].iov_base = (void *)payload;
        iov[1].iov_len = payload_size;
        iov_cnt = 2;
    }

    return send_iov_with_fds(socket, iov, iov_cnt, fds, fd_count);
}
