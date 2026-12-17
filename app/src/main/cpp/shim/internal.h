/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SHIM_INTERNAL_H
#define SHIM_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <poll.h>
#include <sys/select.h>
#include <dirent.h>
#include <pthread.h>

#define MAX_SHIM_FDS 1024
#define MAX_SHIM_MEMFDS 16
#define MAX_SHIM_SUBSYSTEMS 8

typedef struct ShimSubsystemOps {
    const char *name;
    int (*is_path)(const char *pathname);
    DIR *(*opendir)(const char *name);
    int (*stat)(const char *pathname, struct stat *statbuf, int is_lstat, int *handled);
    int (*stat64)(const char *pathname, struct stat64 *statbuf, int is_lstat, int *handled);
    int (*fstat)(int minor, struct stat *statbuf);
    int (*fstat64)(int minor, struct stat64 *statbuf);
    int (*fstatat)(int dirfd, const char *pathname, struct stat *statbuf, int flags, int *handled);
    int (*fstatat64)(int dirfd, const char *pathname, struct stat64 *statbuf, int flags, int *handled);
    int (*access)(const char *pathname, int mode, int *handled);
    int (*open)(const char *pathname, int flags, mode_t mode, int *handled);
    int (*open64)(const char *pathname, int flags, mode_t mode, int *handled);
    int (*openat)(int dirfd, const char *pathname, int flags, mode_t mode, int *handled);
    int (*openat64)(int dirfd, const char *pathname, int flags, mode_t mode, int *handled);
    long (*syscall_openat)(long dirfd, const char *path, long flags, long mode, int *handled);
    ssize_t (*readlink)(const char *pathname, char *buf, size_t bufsiz, int *handled);
    int (*has_event)(int fd);
    void (*event_cleanup)(int fd);
    int (*handle_ioctl)(int fd, int request, void *arg);
} ShimSubsystemOps;

typedef struct {
    int broker_fd;
    int minor;
    volatile int is_streaming;
    int refcount;
    int memfds[MAX_SHIM_MEMFDS];
    const ShimSubsystemOps *ops;
    pthread_mutex_t lock;
} ShimHandle;

extern int g_vsouchi_fds[MAX_SHIM_FDS];
extern ShimHandle *g_vsouchi_handles[MAX_SHIM_FDS];
extern int g_vsouchi_fd_flags[MAX_SHIM_FDS];

int shim_register_subsystem(const ShimSubsystemOps *ops);
int shim_fd_has_event(int fd);

ShimHandle *shim_get_handle(int fd);
void shim_put_handle(ShimHandle *h);
void shim_register_handle(int fd, ShimHandle *h, int flags);
void shim_clear_handle_memfds(ShimHandle *h);

int shim_connect_broker_node(uint32_t subsystem_id, const char *rel_node, int minor, int flags, const ShimSubsystemOps *ops);
int shim_ipc_transaction(ShimHandle *h, uint32_t cmd, const void* req_payload, size_t req_sz, void* resp_payload, size_t resp_sz);
int recv_single_fd(int socket);
int safe_write(int fd, const void *buf, size_t count);
int safe_read(int fd, void *buf, size_t count);
int handle_safe_write(ShimHandle *h, const void *buf, size_t count);
int handle_safe_read(ShimHandle *h, void *buf, size_t count);
void init_pointers();

extern int (*real_open)(const char *pathname, int flags, ...);
extern int (*real_open64)(const char *pathname, int flags, ...);
extern int (*real_openat)(int dirfd, const char *pathname, int flags, ...);
extern int (*real_openat64)(int dirfd, const char *pathname, int flags, ...);
extern int (*real_stat)(const char *pathname, struct stat *statbuf);
extern int (*real_stat64)(const char *pathname, struct stat64 *statbuf);
extern int (*real_access)(const char *pathname, int mode);
extern DIR *(*real_opendir)(const char *name);
extern long (*real_syscall)(long number, ...);
extern int (*real_close)(int fd);
extern int (*real_dup2)(int oldfd, int newfd);
extern int (*real_poll)(struct pollfd *fds, nfds_t nfds, int timeout);
extern int (*real_select)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout);
extern int (*real_pselect)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, const struct timespec *timeout, const sigset_t *sigmask);

#endif // SHIM_INTERNAL_H
