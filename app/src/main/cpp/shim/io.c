/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Intercepts file system, memory, and raw syscalls to route virtual hardware into the Broker.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include "shim/internal.h"
#include "shim/log.h"

#ifdef __ANDROID__
typedef int ioctl_req_t;
#else
typedef unsigned long ioctl_req_t;
#endif

#define LOGI(...) SHIM_LOGI("vSouchi:ShimIO", __VA_ARGS__)

int g_vsouchi_fds[MAX_SHIM_FDS] = {0};
ShimHandle *g_vsouchi_handles[MAX_SHIM_FDS] = {NULL};
int g_vsouchi_fd_flags[MAX_SHIM_FDS] = {0};
static pthread_mutex_t g_handles_mutex = PTHREAD_MUTEX_INITIALIZER;

static const ShimSubsystemOps *g_subsystems[MAX_SHIM_SUBSYSTEMS];
static int g_subsystem_count = 0;

int (*real_open)(const char *pathname, int flags, ...) = NULL;
int (*real_open64)(const char *pathname, int flags, ...) = NULL;
int (*real_openat)(int dirfd, const char *pathname, int flags, ...) = NULL;
int (*real_openat64)(int dirfd, const char *pathname, int flags, ...) = NULL;
int (*real_stat)(const char *pathname, struct stat *statbuf) = NULL;
int (*real_stat64)(const char *pathname, struct stat64 *statbuf) = NULL;
int (*real_lstat)(const char *pathname, struct stat *statbuf) = NULL;
int (*real_lstat64)(const char *pathname, struct stat64 *statbuf) = NULL;
int (*real_fstat)(int fd, struct stat *statbuf) = NULL;
int (*real_fstat64)(int fd, struct stat64 *statbuf) = NULL;
int (*real_fstatat)(int dirfd, const char *pathname, struct stat *statbuf, int flags) = NULL;
int (*real_fstatat64)(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) = NULL;
int (*real_access)(const char *pathname, int mode) = NULL;
DIR *(*real_opendir)(const char *name) = NULL;
long (*real_syscall)(long number, ...) = NULL;
int (*real_close)(int fd) = NULL;
int (*real_ioctl)(int fd, ioctl_req_t request, ...) = NULL;
void *(*real_mmap)(void *addr, size_t length, int prot, int flags, int fd, off_t offset) = NULL;
void *(*real_mmap64)(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) = NULL;
int (*real_poll)(struct pollfd *fds, nfds_t nfds, int timeout) = NULL;
int (*real_select)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) = NULL;
int (*real_pselect)(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, const struct timespec *timeout, const sigset_t *sigmask) = NULL;
FILE *(*real_fopen)(const char *pathname, const char *mode) = NULL;
FILE *(*real_fopen64)(const char *pathname, const char *mode) = NULL;
ssize_t (*real_readlink)(const char *pathname, char *buf, size_t bufsiz) = NULL;
ssize_t (*real_readlinkat)(int dirfd, const char *pathname, char *buf, size_t bufsiz) = NULL;
int (*real_dup)(int oldfd) = NULL;
int (*real_dup2)(int oldfd, int newfd) = NULL;
int (*real_dup3)(int oldfd, int newfd, int flags) = NULL;

int shim_register_subsystem(const ShimSubsystemOps *ops) {
    if (!ops || g_subsystem_count >= MAX_SHIM_SUBSYSTEMS) {
        return -1;
    }
    g_subsystems[g_subsystem_count++] = ops;
    return 0;
}

int shim_fd_has_event(int fd) {
    ShimHandle *h = shim_get_handle(fd);
    if (!h) return 0;
    int has = 0;
    if (h->ops && h->ops->has_event) {
        has = h->ops->has_event(fd);
    }
    shim_put_handle(h);
    return has;
}

static int shim_any_subsystem_is_path(const char *pathname) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->is_path && g_subsystems[i]->is_path(pathname)) {
            return 1;
        }
    }
    return 0;
}

void shim_clear_handle_memfds(ShimHandle *h) {
    if (!h) return;
    for (int i = 0; i < MAX_SHIM_MEMFDS; i++) {
        if (h->memfds[i] >= 0) {
            if (real_close) real_close(h->memfds[i]);
            else close(h->memfds[i]);
            h->memfds[i] = -1;
        }
    }
}

void shim_register_handle(int fd, ShimHandle *h, int flags) {
    if (fd < 0 || fd >= MAX_SHIM_FDS || !h) return;
    pthread_mutex_lock(&g_handles_mutex);
    g_vsouchi_handles[fd] = h;
    g_vsouchi_fds[fd] = 1;
    g_vsouchi_fd_flags[fd] = flags;
    pthread_mutex_unlock(&g_handles_mutex);
}

ShimHandle *shim_get_handle(int fd) {
    if (fd < 0 || fd >= MAX_SHIM_FDS) return NULL;
    pthread_mutex_lock(&g_handles_mutex);
    ShimHandle *h = g_vsouchi_handles[fd];
    if (h) {
        h->refcount++;
    }
    pthread_mutex_unlock(&g_handles_mutex);
    return h;
}

void shim_put_handle(ShimHandle *h) {
    if (!h) return;
    int destroy = 0;
    pthread_mutex_lock(&g_handles_mutex);
    h->refcount--;
    if (h->refcount <= 0) {
        destroy = 1;
    }
    pthread_mutex_unlock(&g_handles_mutex);

    if (destroy) {
        pthread_mutex_lock(&h->lock);
        if (h->broker_fd >= 0) {
            if (real_close) real_close(h->broker_fd);
            else close(h->broker_fd);
            h->broker_fd = -1;
        }
        shim_clear_handle_memfds(h);
        pthread_mutex_unlock(&h->lock);
        pthread_mutex_destroy(&h->lock);
        free(h);
    }
}

__attribute__((constructor)) void init_pointers(void) {
    if (real_open) return;
    real_open = dlsym(RTLD_NEXT, "open");
    real_open64 = dlsym(RTLD_NEXT, "open64");
    real_openat = dlsym(RTLD_NEXT, "openat");
    real_openat64 = dlsym(RTLD_NEXT, "openat64");
    real_stat = dlsym(RTLD_NEXT, "stat");
    real_stat64 = dlsym(RTLD_NEXT, "stat64");
    real_lstat = dlsym(RTLD_NEXT, "lstat");
    real_lstat64 = dlsym(RTLD_NEXT, "lstat64");
    real_fstat = dlsym(RTLD_NEXT, "fstat");
    real_fstat64 = dlsym(RTLD_NEXT, "fstat64");
    real_fstatat = dlsym(RTLD_NEXT, "fstatat");
    real_fstatat64 = dlsym(RTLD_NEXT, "fstatat64");
    real_access = dlsym(RTLD_NEXT, "access");
    real_opendir = dlsym(RTLD_NEXT, "opendir");
    real_syscall = dlsym(RTLD_NEXT, "syscall");
    real_close = dlsym(RTLD_NEXT, "close");
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_mmap64 = dlsym(RTLD_NEXT, "mmap64");
    real_poll = dlsym(RTLD_NEXT, "poll");
    real_select = dlsym(RTLD_NEXT, "select");
    real_pselect = dlsym(RTLD_NEXT, "pselect");
    real_readlink = dlsym(RTLD_NEXT, "readlink");
    real_readlinkat = dlsym(RTLD_NEXT, "readlinkat");
    real_fopen = dlsym(RTLD_NEXT, "fopen");
    real_fopen64 = dlsym(RTLD_NEXT, "fopen64");
    real_dup = dlsym(RTLD_NEXT, "dup");
    real_dup2 = dlsym(RTLD_NEXT, "dup2");
    real_dup3 = dlsym(RTLD_NEXT, "dup3");
}

/* Directory interceptors */
DIR *opendir(const char *name) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->opendir) {
            DIR *vdir = g_subsystems[i]->opendir(name);
            if (vdir) return vdir;
        }
    }
    return real_opendir ? real_opendir(name) : NULL;
}

/* Stat interceptors */
int stat(const char *pathname, struct stat *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat) {
            int handled = 0;
            int res = g_subsystems[i]->stat(pathname, statbuf, 0, &handled);
            if (handled) return res;
        }
    }
    return real_stat ? real_stat(pathname, statbuf) : -1;
}

int stat64(const char *pathname, struct stat64 *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat64) {
            int handled = 0;
            int res = g_subsystems[i]->stat64(pathname, statbuf, 0, &handled);
            if (handled) return res;
        }
    }
    return real_stat64 ? real_stat64(pathname, statbuf) : -1;
}

int lstat(const char *pathname, struct stat *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat) {
            int handled = 0;
            int res = g_subsystems[i]->stat(pathname, statbuf, 1, &handled);
            if (handled) return res;
        }
    }
    return real_lstat ? real_lstat(pathname, statbuf) : -1;
}

int lstat64(const char *pathname, struct stat64 *statbuf) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->stat64) {
            int handled = 0;
            int res = g_subsystems[i]->stat64(pathname, statbuf, 1, &handled);
            if (handled) return res;
        }
    }
    return real_lstat64 ? real_lstat64(pathname, statbuf) : -1;
}

int fstat(int fd, struct stat *statbuf) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int minor = h->minor;
        const ShimSubsystemOps *ops = h->ops;
        shim_put_handle(h);
        if (ops && ops->fstat) {
            return ops->fstat(minor, statbuf);
        }
    }
    return real_fstat ? real_fstat(fd, statbuf) : -1;
}

int fstat64(int fd, struct stat64 *statbuf) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int minor = h->minor;
        const ShimSubsystemOps *ops = h->ops;
        shim_put_handle(h);
        if (ops && ops->fstat64) {
            return ops->fstat64(minor, statbuf);
        }
    }
    return real_fstat64 ? real_fstat64(fd, statbuf) : -1;
}

int fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->fstatat) {
            int handled = 0;
            int res = g_subsystems[i]->fstatat(dirfd, pathname, statbuf, flags, &handled);
            if (handled) return res;
        }
    }
    return real_fstatat ? real_fstatat(dirfd, pathname, statbuf, flags) : -1;
}

int fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->fstatat64) {
            int handled = 0;
            int res = g_subsystems[i]->fstatat64(dirfd, pathname, statbuf, flags, &handled);
            if (handled) return res;
        }
    }
    return real_fstatat64 ? real_fstatat64(dirfd, pathname, statbuf, flags) : -1;
}

int access(const char *pathname, int mode) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->access) {
            int handled = 0;
            int res = g_subsystems[i]->access(pathname, mode, &handled);
            if (handled) return res;
        }
    }
    return real_access ? real_access(pathname, mode) : -1;
}

/* Open interceptors */
int open(const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->open) {
            int handled = 0;
            int vfd = g_subsystems[i]->open(pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_open ? real_open(pathname, flags, mode) : -1;
}

int open64(const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->open64) {
            int handled = 0;
            int vfd = g_subsystems[i]->open64(pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_open64 ? real_open64(pathname, flags, mode) : -1;
}

int openat(int dirfd, const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->openat) {
            int handled = 0;
            int vfd = g_subsystems[i]->openat(dirfd, pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_openat ? real_openat(dirfd, pathname, flags, mode) : -1;
}

int openat64(int dirfd, const char *pathname, int flags, ...) {
    init_pointers();
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->openat64) {
            int handled = 0;
            int vfd = g_subsystems[i]->openat64(dirfd, pathname, flags, mode, &handled);
            if (handled) return vfd;
        }
    }
    return real_openat64 ? real_openat64(dirfd, pathname, flags, mode) : -1;
}

/* Sysfs topology and standard I/O interceptors */
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->readlink) {
            int handled = 0;
            ssize_t res = g_subsystems[i]->readlink(pathname, buf, bufsiz, &handled);
            if (handled) return res;
        }
    }
    return real_readlink ? real_readlink(pathname, buf, bufsiz) : -1;
}

ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    (void)dirfd;
    init_pointers();
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->readlink) {
            int handled = 0;
            ssize_t res = g_subsystems[i]->readlink(pathname, buf, bufsiz, &handled);
            if (handled) return res;
        }
    }
    return real_readlinkat ? real_readlinkat(dirfd, pathname, buf, bufsiz) : -1;
}

FILE *fopen(const char *pathname, const char *mode) {
    init_pointers();
    if (!shim_any_subsystem_is_path(pathname)) return real_fopen ? real_fopen(pathname, mode) : NULL;
    int fd = open(pathname, 0);
    if (fd >= 0) return fdopen(fd, mode);
    return real_fopen ? real_fopen(pathname, mode) : NULL;
}

FILE *fopen64(const char *pathname, const char *mode) {
    init_pointers();
    if (!shim_any_subsystem_is_path(pathname)) return real_fopen64 ? real_fopen64(pathname, mode) : NULL;
    int fd = open64(pathname, 0);
    if (fd >= 0) return fdopen(fd, mode);
    return real_fopen64 ? real_fopen64(pathname, mode) : NULL;
}

int close(int fd) {
    init_pointers();
    int saved_errno = errno;

    ShimHandle *h = NULL;
    if (fd >= 0 && fd < MAX_SHIM_FDS) {
        pthread_mutex_lock(&g_handles_mutex);
        h = g_vsouchi_handles[fd];
        if (h) {
            g_vsouchi_handles[fd] = NULL;
            g_vsouchi_fds[fd] = 0;
            g_vsouchi_fd_flags[fd] = 0;
        }
        pthread_mutex_unlock(&g_handles_mutex);

        if (h && h->ops && h->ops->event_cleanup) {
            h->ops->event_cleanup(fd);
        }
    }

    int ret = real_close ? real_close(fd) : -1;

    if (h) {
        shim_put_handle(h);
    }

    if (ret == 0) {
        errno = saved_errno;
    }
    return ret;
}

static void track_dup_fd(int oldfd, int newfd, int cloexec) {
    if (newfd < 0 || newfd >= MAX_SHIM_FDS) return;
    pthread_mutex_lock(&g_handles_mutex);
    ShimHandle *h = (oldfd >= 0 && oldfd < MAX_SHIM_FDS) ? g_vsouchi_handles[oldfd] : NULL;
    if (h) {
        h->refcount++;
        g_vsouchi_handles[newfd] = h;
        g_vsouchi_fds[newfd] = 1;
        g_vsouchi_fd_flags[newfd] = cloexec
            ? (g_vsouchi_fd_flags[oldfd] | O_CLOEXEC)
            : (g_vsouchi_fd_flags[oldfd] & ~O_CLOEXEC);
    }
    pthread_mutex_unlock(&g_handles_mutex);
}

int dup(int oldfd) {
    init_pointers();
    int newfd = real_dup ? real_dup(oldfd) : -1;
    if (newfd >= 0 && oldfd != newfd) track_dup_fd(oldfd, newfd, 0);
    return newfd;
}

int dup2(int oldfd, int newfd) {
    init_pointers();
    if (oldfd == newfd) return real_dup2 ? real_dup2(oldfd, newfd) : -1;
    if (newfd >= 0 && newfd < MAX_SHIM_FDS && g_vsouchi_fds[newfd]) close(newfd);
    int res = real_dup2 ? real_dup2(oldfd, newfd) : -1;
    if (res >= 0) track_dup_fd(oldfd, res, 0);
    return res;
}

int dup3(int oldfd, int newfd, int flags) {
    init_pointers();
    if (oldfd == newfd) { errno = EINVAL; return -1; }
    if (newfd >= 0 && newfd < MAX_SHIM_FDS && g_vsouchi_fds[newfd]) close(newfd);
    int res = real_dup3 ? real_dup3(oldfd, newfd, flags) : -1;
    if (res >= 0) track_dup_fd(oldfd, res, (flags & O_CLOEXEC) != 0);
    return res;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int index = (int)(offset / 0x1000000);
        void *res = MAP_FAILED;
        pthread_mutex_lock(&h->lock);
        if (index >= 0 && index < MAX_SHIM_MEMFDS && h->memfds[index] >= 0) {
            res = real_mmap ? real_mmap(addr, length, prot, flags, h->memfds[index], 0) : MAP_FAILED;
        }
        pthread_mutex_unlock(&h->lock);
        shim_put_handle(h);
        if (res != MAP_FAILED) return res;
    }
    return real_mmap ? real_mmap(addr, length, prot, flags, fd, offset) : MAP_FAILED;
}

void *mmap64(void *addr, size_t length, int prot, int flags, int fd, off64_t offset) {
    init_pointers();
    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        int index = (int)(offset / 0x1000000);
        void *res = MAP_FAILED;
        pthread_mutex_lock(&h->lock);
        if (index >= 0 && index < MAX_SHIM_MEMFDS && h->memfds[index] >= 0) {
            if (real_mmap64) res = real_mmap64(addr, length, prot, flags, h->memfds[index], 0);
            else res = real_mmap ? real_mmap(addr, length, prot, flags, h->memfds[index], 0) : MAP_FAILED;
        }
        pthread_mutex_unlock(&h->lock);
        shim_put_handle(h);
        if (res != MAP_FAILED) return res;
    }
    if (real_mmap64) return real_mmap64(addr, length, prot, flags, fd, offset);
    return real_mmap ? real_mmap(addr, length, prot, flags, fd, (off_t)offset) : MAP_FAILED;
}

int ioctl(int fd, ioctl_req_t request, ...) {
    init_pointers();
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);

    ShimHandle *h = shim_get_handle(fd);
    if (h) {
        const ShimSubsystemOps *ops = h->ops;
        shim_put_handle(h);
        if (ops && ops->handle_ioctl) {
            return ops->handle_ioctl(fd, (int)request, arg);
        }
        errno = ENOTTY;
        return -1;
    }

    return real_ioctl ? real_ioctl(fd, request, arg) : -1;
}

long syscall(long number, ...) {
    init_pointers();

    va_list args;
    va_start(args, number);
    long a1 = va_arg(args, long);
    long a2 = va_arg(args, long);
    long a3 = va_arg(args, long);
    long a4 = va_arg(args, long);
    long a5 = va_arg(args, long);
    long a6 = va_arg(args, long);
    va_end(args);

    if (number == SYS_ioctl) {
        int fd = (int)a1;
        if (fd >= 0 && fd < 1024 && g_vsouchi_fds[fd]) {
            return ioctl(fd, (ioctl_req_t)a2, (void *)a3);
        }
    }
    else if (number == SYS_mmap) {
        int fd = (int)a5;
        if (fd >= 0 && fd < 1024 && g_vsouchi_fds[fd]) {
            return (long)mmap((void *)a1, (size_t)a2, (int)a3, (int)a4, fd, (off_t)a6);
        }
    }
#ifdef SYS_open
    else if (number == SYS_open) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->open) {
                int handled = 0;
                int vfd = g_subsystems[i]->open((const char *)a1, (int)a2, (mode_t)a3, &handled);
                if (handled) return (long)vfd;
            }
        }
    }
#endif
    else if (number == SYS_openat) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->syscall_openat) {
                int handled = 0;
                long vfd = g_subsystems[i]->syscall_openat(a1, (const char *)a2, a3, a4, &handled);
                if (handled) return vfd;
            }
        }
    }
#ifdef SYS_close
    else if (number == SYS_close) {
        return (long)close((int)a1);
    }
#endif
#ifdef SYS_readlinkat
    else if (number == SYS_readlinkat) {
        for (int i = 0; i < g_subsystem_count; i++) {
            if (g_subsystems[i]->readlink) {
                int handled = 0;
                ssize_t res = g_subsystems[i]->readlink((const char *)a2, (char *)a3, (size_t)a4, &handled);
                if (handled) return (long)res;
            }
        }
    }
#endif
#ifdef SYS_dup
    else if (number == SYS_dup) {
        return (long)dup((int)a1);
    }
#endif
#ifdef SYS_dup2
    else if (number == SYS_dup2) {
        return (long)dup2((int)a1, (int)a2);
    }
#endif
#ifdef SYS_dup3
    else if (number == SYS_dup3) {
        return (long)dup3((int)a1, (int)a2, (int)a3);
    }
#endif

    return real_syscall ? real_syscall(number, a1, a2, a3, a4, a5, a6) : -1;
}
