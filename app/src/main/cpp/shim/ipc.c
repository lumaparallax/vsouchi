/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <sys/eventfd.h>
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

static int open_broker_socket(uint32_t subsystem_id, const char *base_dir, const char *rel_node, const char *real_path, int minor) {
    if (!base_dir || !rel_node || !real_path) return -1;
    init_pointers();

    if (real_access ? (real_access(real_path, F_OK) != 0) : (access(real_path, F_OK) != 0)) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int dir_fd = -1;
    size_t path_len = strlen(real_path);
    if (path_len < sizeof(addr.sun_path)) {
        memcpy(addr.sun_path, real_path, path_len + 1);
    } else {
        dir_fd = real_open ? real_open(base_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)
                           : open(base_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir_fd < 0) {
            if (real_close) real_close(fd);
            else close(fd);
            return -1;
        }
        int n = snprintf(addr.sun_path, sizeof(addr.sun_path), "/proc/self/fd/%d/%s", dir_fd, rel_node);
        if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) {
            if (real_close) real_close(dir_fd);
            else close(dir_fd);
            if (real_close) real_close(fd);
            else close(fd);
            errno = ENAMETOOLONG;
            return -1;
        }
    }

    int rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (dir_fd >= 0) {
        int saved_err = errno;
        if (real_close) real_close(dir_fd);
        else close(dir_fd);
        errno = saved_err;
    }
    if (rc != 0) {
        if (real_close) real_close(fd);
        else close(fd);
        return -1;
    }

    IpcHandshakePacket hs = {
        .magic = VSOUCHI_IPC_MAGIC,
        .version = VSOUCHI_PROTOCOL_VER,
        .subsystem_id = subsystem_id,
        .node_index = (uint32_t)minor
    };

    if (safe_write(fd, &hs, sizeof(hs)) != sizeof(hs)) {
        int saved_err = errno;
        if (real_close) real_close(fd);
        else close(fd);
        errno = saved_err;
        return -1;
    }

    int32_t ack = 0;
    if (safe_read(fd, &ack, sizeof(int32_t)) != sizeof(int32_t) || ack != 0) {
        if (ack == -EPROTO) {
            fprintf(stderr, "\n[vSouchi Error] Protocol version mismatch between libvsouchi.so and vSouchi app!\n"
                            "You are running an incompatible or outdated shim library. Please update libvsouchi.so.\n\n");
        }
        if (real_close) real_close(fd);
        else close(fd);
        errno = (ack < 0) ? -ack : EPROTO;
        return -1;
    }

    return fd;
}

int shim_connect_broker_node(uint32_t subsystem_id, const char *rel_node, int minor, int flags, const ShimSubsystemOps *ops) {
    if (!rel_node) {
        return -1;
    }
    const char *base_dir = vsouchi_get_vdev_path();
    char real_path[VSOUCHI_PATH_MAX];
    int n = snprintf(real_path, sizeof(real_path), "%s/%s", base_dir, rel_node);
    if (n < 0 || (size_t)n >= sizeof(real_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int broker_fd = open_broker_socket(subsystem_id, base_dir, rel_node, real_path, minor);
    if (broker_fd < 0) {
        return -1;
    }

    ShimHandle *h = calloc(1, sizeof(ShimHandle));
    if (!h) {
        if (real_close) real_close(broker_fd);
        else close(broker_fd);
        errno = ENOMEM;
        return -1;
    }
    h->broker_fd = broker_fd;
    h->minor = minor;
    h->is_streaming = 0;
    h->refcount = 1;
    h->ops = ops;
    for (int i = 0; i < MAX_SHIM_MEMFDS; i++) {
        h->memfds[i] = -1;
    }
    pthread_mutex_init(&h->lock, NULL);

    int eflags = EFD_CLOEXEC | EFD_SEMAPHORE;
    if (flags & O_NONBLOCK) {
        eflags |= EFD_NONBLOCK;
    }

    int raw_fd = eventfd(0, eflags);
    if (raw_fd < 0) {
        int saved_err = errno;
        shim_put_handle(h);
        errno = saved_err;
        return -1;
    }

    int dummy_fd = fcntl(raw_fd, F_DUPFD, 10);
    if (real_close) real_close(raw_fd);
    else close(raw_fd);

    if (dummy_fd < 0 || dummy_fd >= MAX_SHIM_FDS) {
        if (dummy_fd >= 0) {
            if (real_close) real_close(dummy_fd);
            else close(dummy_fd);
        }
        shim_put_handle(h);
        errno = EMFILE;
        return -1;
    }

    shim_register_handle(dummy_fd, h, flags);
    return dummy_fd;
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
