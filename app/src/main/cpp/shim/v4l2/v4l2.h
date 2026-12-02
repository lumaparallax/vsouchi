/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

#ifndef SHIM_V4L2_H
#define SHIM_V4L2_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>

int shim_v4l2_is_path(const char *pathname);

DIR *shim_v4l2_opendir(const char *name);
int shim_v4l2_stat(const char *pathname, struct stat *statbuf, int is_lstat, int *handled);
int shim_v4l2_stat64(const char *pathname, struct stat64 *statbuf, int is_lstat, int *handled);
int shim_v4l2_fstat(int minor, struct stat *statbuf);
int shim_v4l2_fstat64(int minor, struct stat64 *statbuf);
int shim_v4l2_fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags, int *handled);
int shim_v4l2_fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags, int *handled);
int shim_v4l2_access(const char *pathname, int mode, int *handled);

int shim_v4l2_open(const char *pathname, int flags, mode_t mode, int *handled);
int shim_v4l2_open64(const char *pathname, int flags, mode_t mode, int *handled);
int shim_v4l2_openat(int dirfd, const char *pathname, int flags, mode_t mode, int *handled);
int shim_v4l2_openat64(int dirfd, const char *pathname, int flags, mode_t mode, int *handled);
long shim_v4l2_syscall_openat(long dirfd, const char *path, long flags, long mode, int *handled);

ssize_t shim_v4l2_readlink(const char *pathname, char *buf, size_t bufsiz, int *handled);

int shim_v4l2_has_event(int fd);
void shim_v4l2_event_cleanup(int fd);
int shim_v4l2_handle_ioctl(int fd, int request, void *arg);

#endif // SHIM_V4L2_H
