/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <string.h>
#include "shim/internal.h"
#include "shim/log.h"
#include "vsouchi_ipc.h"

#define LOGI(...) SHIM_LOGI("vSouchi:ShimIPC", __VA_ARGS__)

int safe_write(int fd, const void *buf, size_t count) {
    if (fd < 0) return -1;
    size_t total = 0;
    const char *p = (const char *)buf;
    while (total < count) {
        ssize_t res = send(fd, p + total, count - total, MSG_NOSIGNAL);
        if (res <= 0) {
            return -1;
        }
        total += (size_t)res;
    }
    return (int)total;
}

int safe_read(int fd, void *buf, size_t count) {
    if (fd < 0) return -1;
    size_t total = 0;
    char *p = (char *)buf;
    while (total < count) {
        ssize_t res = read(fd, p + total, count - total);
        if (res <= 0) {
            return -1;
        }
        total += (size_t)res;
    }
    return (int)total;
}

static void invalidate_handle_locked(ShimHandle *h) {
    if (h->broker_fd >= 0) {
        if (real_close) real_close(h->broker_fd);
        else close(h->broker_fd);
        h->broker_fd = -1;
    }
    shim_clear_handle_memfds(h);
}

int handle_safe_write(ShimHandle *h, const void *buf, size_t count) {
    if (!h || h->broker_fd < 0) return -1;
    if (safe_write(h->broker_fd, buf, count) < 0) {
        invalidate_handle_locked(h);
        return -1;
    }
    return (int)count;
}

int handle_safe_read(ShimHandle *h, void *buf, size_t count) {
    if (!h || h->broker_fd < 0) return -1;
    if (safe_read(h->broker_fd, buf, count) < 0) {
        invalidate_handle_locked(h);
        return -1;
    }
    return (int)count;
}

int shim_ipc_transaction(ShimHandle *h, uint32_t cmd, const void* req_payload, size_t req_sz, void* resp_payload, size_t resp_sz) {
    if (!h) {
        errno = EBADF;
        return -1;
    }

    pthread_mutex_lock(&h->lock);

    if (h->broker_fd < 0) {
        pthread_mutex_unlock(&h->lock);
        errno = ENODEV;
        return -1;
    }

    struct iovec iov[2];
    iov[0].iov_base = &cmd;
    iov[0].iov_len = sizeof(uint32_t);
    int count = 1;

    if (req_payload && req_sz > 0) {
        iov[1].iov_base = (void*)req_payload;
        iov[1].iov_len = req_sz;
        count = 2;
    }

    struct msghdr msg = {0};
    msg.msg_iov = iov;
    msg.msg_iovlen = count;

    if (sendmsg(h->broker_fd, &msg, MSG_NOSIGNAL) <= 0) {
        invalidate_handle_locked(h);
        goto dev_disconnected;
    }

    int32_t ipc_status = 0;
    if (handle_safe_read(h, &ipc_status, sizeof(int32_t)) <= 0) goto dev_disconnected;

    if (ipc_status < 0) {
        pthread_mutex_unlock(&h->lock);
        errno = -ipc_status;
        return -1;
    }

    if (resp_payload && resp_sz > 0) {
        if (handle_safe_read(h, resp_payload, resp_sz) <= 0) goto dev_disconnected;
    }

    pthread_mutex_unlock(&h->lock);
    return 0;

dev_disconnected:
    pthread_mutex_unlock(&h->lock);
    errno = ENODEV;
    return -1;
}

int recv_single_fd(int socket) {
    if (socket < 0) return -1;
    struct msghdr msg = {0};
    char m_buffer[1];
    struct iovec io = { .iov_base = m_buffer, .iov_len = 1 };
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;

    char c_buffer[CMSG_SPACE(sizeof(int))];
    memset(c_buffer, 0, sizeof(c_buffer));
    msg.msg_control = c_buffer;
    msg.msg_controllen = sizeof(c_buffer);

    int res = recvmsg(socket, &msg, 0);
    if (res < 0) {
        LOGI("recvmsg failed! errno: %d", errno);
        return -1;
    }

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg && cmsg->cmsg_len == CMSG_LEN(sizeof(int))) {
        return *((int *)CMSG_DATA(cmsg));
    }

    LOGI("recvmsg succeeded but cmsg was missing or invalid!");
    return -1;
}
