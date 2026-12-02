/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// V4L2 filesystem, sysfs, udev, and broker socket connection helpers for the shim.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/eventfd.h>
#include <dirent.h>
#include "shim/internal.h"
#include "shim/v4l2/v4l2.h"
#include "vsouchi_ipc.h"

void *v4l2_mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    return mmap64(addr, length, prot, flags, fd, (off64_t)offset);
}

static int get_udev_data_minor(const char *path, int *out_minor) {
    if (!path) return 0;
    const char *p = NULL;
    if (strncmp(path, "/run/udev/data/c81:", 19) == 0) {
        p = path + 19;
    } else if (strncmp(path, "/var/run/udev/data/c81:", 23) == 0) {
        p = path + 23;
    }
    if (!p || *p < '0' || *p > '9') return 0;

    int minor = atoi(p);
    while (*p >= '0' && *p <= '9') p++;
    if (*p != '\0') return 0;

    if (out_minor) *out_minor = minor;
    return 1;
}

static int translate_udev_data_path(const char *pathname, char *out_path, size_t max_len) {
    int minor = 0;
    if (!get_udev_data_minor(pathname, &minor)) return 0;

    const char *base_dir = vsouchi_get_vdev_path();
    int n = snprintf(out_path, max_len, "%s/run/udev/data/c81:%d", base_dir, minor);
    return (n >= 0 && (size_t)n < max_len) ? 1 : 0;
}

static int shim_v4l2_is_path(const char *path) {
    if (!path) return 0;
    if (path[0] == '/') {
        if (path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' && path[5] == 'v') {
            return (strncmp(path, "/dev/video", 10) == 0 && path[10] >= '0' && path[10] <= '9');
        }
        if (path[1] == 's' && path[2] == 'y' && path[3] == 's' && path[4] == '/') {
            return (strncmp(path, "/sys/dev/char/81:", 17) == 0 ||
                    strncmp(path, "/sys/class/video4linux", 22) == 0 ||
                    strncmp(path, "/sys/devices/virtual/video4linux", 32) == 0);
        }
        if (strncmp(path, "/run/udev/data/c81:", 19) == 0 ||
            strncmp(path, "/var/run/udev/data/c81:", 23) == 0) {
            return 1;
        }
    } else {
        if (strncmp(path, "video", 5) == 0 && path[5] >= '0' && path[5] <= '9') return 1;
    }
    return 0;
}

static inline int is_potential_v4l2_at_path(int dirfd, const char *path) {
    if (!path) return 0;
    if (path[0] != '/' && dirfd != AT_FDCWD) return 0;
    return shim_v4l2_is_path(path);
}

static const ShimSubsystemOps kV4l2ShimOps;

static int parse_minor_from_path(const char *path) {
    if (!path) return 0;
    const char *p = strstr(path, "81:");
    if (p && p[3] >= '0' && p[3] <= '9') {
        return atoi(p + 3);
    }
    p = path;
    while ((p = strstr(p, "video")) != NULL) {
        if (strncmp(p, "video4linux", 11) == 0) {
            p += 11;
            continue;
        }
        if (p[5] >= '0' && p[5] <= '9') {
            return atoi(p + 5);
        }
        p += 5;
    }
    return 0;
}

static const char *get_rel_video_node(const char *pathname) {
    if (!pathname) return NULL;
    if (strncmp(pathname, "/dev/video", 10) == 0 && pathname[10] >= '0' && pathname[10] <= '9') {
        return pathname + 5;
    }
    if (strncmp(pathname, "video", 5) == 0 && pathname[5] >= '0' && pathname[5] <= '9') {
        return pathname;
    }
    return NULL;
}

static int get_virtual_sock_path(const char *pathname, char *out_path, size_t max_len) {
    const char *rel_node = get_rel_video_node(pathname);
    if (!rel_node) return 0;

    const char *base_dir = vsouchi_get_vdev_path();
    int n = snprintf(out_path, max_len, "%s/%s", base_dir, rel_node);
    return (n >= 0 && (size_t)n < max_len) ? 1 : 0;
}

static int is_virtual_node_active(const char *pathname) {
    if (!pathname) return 0;
    init_pointers();

    char sock_path[VSOUCHI_PATH_MAX];
    int udev_minor = 0;
    if (strncmp(pathname, "/sys/", 5) == 0) {
        int minor = parse_minor_from_path(pathname);
        const char *base_dir = vsouchi_get_vdev_path();
        int n = snprintf(sock_path, sizeof(sock_path), "%s/video%d", base_dir, minor);
        if (n < 0 || (size_t)n >= sizeof(sock_path)) return 0;
    } else if (get_udev_data_minor(pathname, &udev_minor)) {
        const char *base_dir = vsouchi_get_vdev_path();
        int n = snprintf(sock_path, sizeof(sock_path), "%s/video%d", base_dir, udev_minor);
        if (n < 0 || (size_t)n >= sizeof(sock_path)) return 0;
    } else if (!get_virtual_sock_path(pathname, sock_path, sizeof(sock_path))) {
        return 0;
    }

    return (real_access ? (real_access(sock_path, F_OK) == 0) : (access(sock_path, F_OK) == 0));
}

static int open_broker_socket(const char *base_dir, const char *rel_node, const char *real_path, int minor) {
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
        .video_index = (uint32_t)minor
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

static int connect_to_broker(const char *pathname, int flags) {
    const char *rel_node = get_rel_video_node(pathname);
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

    int minor = parse_minor_from_path(pathname);
    int broker_fd = open_broker_socket(base_dir, rel_node, real_path, minor);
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
    h->ops = &kV4l2ShimOps;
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

/* Virtual stat helpers */
static int shim_v4l2_fstat(int minor, struct stat *st) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0666;
    st->st_rdev = makedev(81, minor);
    st->st_uid = getuid();
    st->st_gid = getgid();
    return 0;
}

static int shim_v4l2_fstat64(int minor, struct stat64 *st) {
    memset(st, 0, sizeof(*st));
    st->st_mode = S_IFCHR | 0666;
    st->st_rdev = makedev(81, minor);
    st->st_uid = getuid();
    st->st_gid = getgid();
    return 0;
}

/* Virtual sysfs uevent helper */
static int provide_virtual_uevent(int minor) {
    const char *base_dir = vsouchi_get_vdev_path();
    char tmp_path[VSOUCHI_PATH_MAX];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s/.vsouchi_uevent_%d", base_dir, minor);
    if (n < 0 || (size_t)n >= sizeof(tmp_path)) return -1;

    init_pointers();
    int fd = real_open ? real_open(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0666) : -1;
    if (fd >= 0) {
        char uevent_data[128];
        snprintf(uevent_data, sizeof(uevent_data), "MAJOR=81\nMINOR=%d\nDEVNAME=video%d\n", minor, minor);
        write(fd, uevent_data, strlen(uevent_data));
        lseek(fd, 0, SEEK_SET);
        return fd;
    }
    return -1;
}

static int translate_sysfs_path(const char *pathname, char *out_path, size_t max_len) {
    if (!pathname) return 0;
    const char *base_dir = vsouchi_get_vdev_path();

    if (strncmp(pathname, "/sys/class/video4linux", 22) == 0 &&
        (pathname[22] == '\0' || pathname[22] == '/')) {
        int n = snprintf(out_path, max_len, "%s/sys/%s", base_dir, pathname + 5);
        return (n >= 0 && (size_t)n < max_len) ? 1 : 0;
    }

    if (strncmp(pathname, "/sys/devices/virtual/video4linux", 32) == 0 &&
        (pathname[32] == '\0' || pathname[32] == '/')) {
        int n = snprintf(out_path, max_len, "%s/sys/class/video4linux%s", base_dir, pathname + 32);
        return (n >= 0 && (size_t)n < max_len) ? 1 : 0;
    }

    if (strncmp(pathname, "/sys/dev/char/81:", 17) == 0) {
        const char *rest = pathname + 17;
        if (*rest < '0' || *rest > '9') return 0;

        int minor = atoi(rest);
        while (*rest >= '0' && *rest <= '9') rest++;
        if (*rest != '\0' && *rest != '/') return 0;

        char vpath[VSOUCHI_PATH_MAX];
        int vn = snprintf(vpath, sizeof(vpath), "%s/video%d", base_dir, minor);
        if (vn < 0 || (size_t)vn >= sizeof(vpath)) return 0;
        if (!(real_access ? (real_access(vpath, F_OK) == 0) : (access(vpath, F_OK) == 0))) {
            return 0;
        }

        int n;
        if (strcmp(rest, "/device") == 0) {
            n = snprintf(out_path, max_len, "%s/sys/class/video4linux", base_dir);
        } else {
            n = snprintf(out_path, max_len, "%s/sys/class/video4linux/video%d%s", base_dir, minor, rest);
        }
        return (n >= 0 && (size_t)n < max_len) ? 1 : 0;
    }

    return 0;
}

static DIR *shim_v4l2_opendir(const char *name) {
    char virtual_dir[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(name, virtual_dir, sizeof(virtual_dir))) {
        return real_opendir ? real_opendir(virtual_dir) : NULL;
    }
    return NULL;
}

static int is_sys_dir_target(const char *path) {
    if (strcmp(path, "/sys/class/video4linux") == 0 ||
        strcmp(path, "/sys/class/video4linux/") == 0 ||
        strcmp(path, "/sys/devices/virtual/video4linux") == 0 ||
        strcmp(path, "/sys/devices/virtual/video4linux/") == 0) {
        return 1;
    }
    if (strncmp(path, "/sys/devices/virtual/video4linux/video", 38) == 0) {
        const char *p = path + 38;
        while (*p >= '0' && *p <= '9') p++;
        return (*p == '\0' || strcmp(p, "/") == 0);
    }
    return 0;
}

static int is_sys_symlink_target(const char *path) {
    if (strncmp(path, "/sys/dev/char/81:", 17) == 0) {
        const char *p = path + 17;
        while (*p >= '0' && *p <= '9') p++;
        return (*p == '\0' || strcmp(p, "/device") == 0 || strcmp(p, "/subsystem") == 0);
    }
    if (strncmp(path, "/sys/class/video4linux/video", 28) == 0) {
        const char *p = path + 28;
        while (*p >= '0' && *p <= '9') p++;
        return (*p == '\0' || strcmp(p, "/device") == 0 || strcmp(p, "/subsystem") == 0);
    }
    if (strncmp(path, "/sys/devices/virtual/video4linux/video", 38) == 0) {
        const char *p = path + 38;
        while (*p >= '0' && *p <= '9') p++;
        return (strcmp(p, "/subsystem") == 0);
    }
    return 0;
}

static int fill_virtual_path_stat(const char *pathname, struct stat *st, int is_lstat) {
    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        if (real_stat && real_stat(v_udev, st) == 0) return 0;
        memset(st, 0, sizeof(*st));
        st->st_uid = getuid();
        st->st_gid = getgid();
        st->st_mode = S_IFREG | 0644;
        st->st_size = 128;
        return 0;
    }

    int minor = parse_minor_from_path(pathname);
    if (strncmp(pathname, "/sys/", 5) != 0) {
        return shim_v4l2_fstat(minor, st);
    }

    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();

    if (is_sys_dir_target(pathname)) {
        st->st_mode = S_IFDIR | 0755;
    } else if (is_sys_symlink_target(pathname)) {
        st->st_mode = is_lstat ? (S_IFLNK | 0777) : (S_IFDIR | 0755);
    } else {
        st->st_mode = S_IFREG | 0644;
        st->st_size = 4096;
    }
    return 0;
}

static int fill_virtual_path_stat64(const char *pathname, struct stat64 *st, int is_lstat) {
    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        if (real_stat64 && real_stat64(v_udev, st) == 0) return 0;
        memset(st, 0, sizeof(*st));
        st->st_uid = getuid();
        st->st_gid = getgid();
        st->st_mode = S_IFREG | 0644;
        st->st_size = 128;
        return 0;
    }

    int minor = parse_minor_from_path(pathname);
    if (strncmp(pathname, "/sys/", 5) != 0) {
        return shim_v4l2_fstat64(minor, st);
    }

    memset(st, 0, sizeof(*st));
    st->st_uid = getuid();
    st->st_gid = getgid();

    if (is_sys_dir_target(pathname)) {
        st->st_mode = S_IFDIR | 0755;
    } else if (is_sys_symlink_target(pathname)) {
        st->st_mode = is_lstat ? (S_IFLNK | 0777) : (S_IFDIR | 0755);
    } else {
        st->st_mode = S_IFREG | 0644;
        st->st_size = 4096;
    }
    return 0;
}

static int shim_v4l2_stat(const char *pathname, struct stat *statbuf, int is_lstat, int *handled) {
    *handled = 0;
    if (!shim_v4l2_is_path(pathname)) return -1;
    if (is_virtual_node_active(pathname)) {
        *handled = 1;
        return fill_virtual_path_stat(pathname, statbuf, is_lstat);
    }
    return -1;
}

static int shim_v4l2_stat64(const char *pathname, struct stat64 *statbuf, int is_lstat, int *handled) {
    *handled = 0;
    if (!shim_v4l2_is_path(pathname)) return -1;
    if (is_virtual_node_active(pathname)) {
        *handled = 1;
        return fill_virtual_path_stat64(pathname, statbuf, is_lstat);
    }
    return -1;
}

static int shim_v4l2_fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags, int *handled) {
    *handled = 0;
    if (!is_potential_v4l2_at_path(dirfd, pathname)) return -1;
    if (is_virtual_node_active(pathname)) {
        *handled = 1;
        return fill_virtual_path_stat(pathname, statbuf, (flags & AT_SYMLINK_NOFOLLOW) != 0);
    }
    return -1;
}

static int shim_v4l2_fstatat64(int dirfd, const char *pathname, struct stat64 *statbuf, int flags, int *handled) {
    *handled = 0;
    if (!is_potential_v4l2_at_path(dirfd, pathname)) return -1;
    if (is_virtual_node_active(pathname)) {
        *handled = 1;
        return fill_virtual_path_stat64(pathname, statbuf, (flags & AT_SYMLINK_NOFOLLOW) != 0);
    }
    return -1;
}

static int shim_v4l2_access(const char *pathname, int mode, int *handled) {
    (void)mode;
    *handled = 0;
    if (!shim_v4l2_is_path(pathname)) return -1;
    if (is_virtual_node_active(pathname)) {
        *handled = 1;
        return 0;
    }
    return -1;
}

static int shim_v4l2_open(const char *pathname, int flags, mode_t mode, int *handled) {
    *handled = 0;
    if (!shim_v4l2_is_path(pathname)) return -1;

    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        int fd = real_open ? real_open(v_udev, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
    }

    char v_sysfs[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(pathname, v_sysfs, sizeof(v_sysfs))) {
        int fd = real_open ? real_open(v_sysfs, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
        if (strstr(pathname, "uevent")) {
            *handled = 1;
            return provide_virtual_uevent(parse_minor_from_path(pathname));
        }
    }

    if (strncmp(pathname, "/dev/video", 10) == 0 || (strncmp(pathname, "video", 5) == 0 && pathname[5] >= '0' && pathname[5] <= '9')) {
        int vfd = connect_to_broker(pathname, flags);
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }
    return -1;
}

static int shim_v4l2_open64(const char *pathname, int flags, mode_t mode, int *handled) {
    *handled = 0;
    if (!shim_v4l2_is_path(pathname)) return -1;

    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        int fd = real_open64 ? real_open64(v_udev, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
    }

    char v_sysfs[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(pathname, v_sysfs, sizeof(v_sysfs))) {
        int fd = real_open64 ? real_open64(v_sysfs, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
        if (strstr(pathname, "uevent")) {
            *handled = 1;
            return provide_virtual_uevent(parse_minor_from_path(pathname));
        }
    }

    if (strncmp(pathname, "/dev/video", 10) == 0 || (strncmp(pathname, "video", 5) == 0 && pathname[5] >= '0' && pathname[5] <= '9')) {
        int vfd = connect_to_broker(pathname, flags);
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }
    return -1;
}

static int shim_v4l2_openat(int dirfd, const char *pathname, int flags, mode_t mode, int *handled) {
    *handled = 0;
    if (!is_potential_v4l2_at_path(dirfd, pathname)) return -1;

    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        int fd = real_openat ? real_openat(dirfd, v_udev, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
    }

    char v_sysfs[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(pathname, v_sysfs, sizeof(v_sysfs))) {
        int fd = real_openat ? real_openat(dirfd, v_sysfs, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
        if (strstr(pathname, "uevent")) {
            *handled = 1;
            return provide_virtual_uevent(parse_minor_from_path(pathname));
        }
    }

    if (strncmp(pathname, "/dev/video", 10) == 0 || (strncmp(pathname, "video", 5) == 0 && pathname[5] >= '0' && pathname[5] <= '9')) {
        int vfd = connect_to_broker(pathname, flags);
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }
    return -1;
}

static int shim_v4l2_openat64(int dirfd, const char *pathname, int flags, mode_t mode, int *handled) {
    *handled = 0;
    if (!is_potential_v4l2_at_path(dirfd, pathname)) return -1;

    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(pathname, v_udev, sizeof(v_udev))) {
        int fd = real_openat64 ? real_openat64(dirfd, v_udev, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
    }

    char v_sysfs[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(pathname, v_sysfs, sizeof(v_sysfs))) {
        int fd = real_openat64 ? real_openat64(dirfd, v_sysfs, flags, mode) : -1;
        if (fd >= 0) {
            *handled = 1;
            return fd;
        }
        if (strstr(pathname, "uevent")) {
            *handled = 1;
            return provide_virtual_uevent(parse_minor_from_path(pathname));
        }
    }

    if (strncmp(pathname, "/dev/video", 10) == 0 || (strncmp(pathname, "video", 5) == 0 && pathname[5] >= '0' && pathname[5] <= '9')) {
        int vfd = connect_to_broker(pathname, flags);
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }
    return -1;
}

static long shim_v4l2_syscall_openat(long dirfd, const char *path, long flags, long mode, int *handled) {
    *handled = 0;
    if (!is_potential_v4l2_at_path((int)dirfd, path)) return -1;

    char v_udev[VSOUCHI_PATH_MAX];
    if (translate_udev_data_path(path, v_udev, sizeof(v_udev))) {
        long vfd = real_syscall ? real_syscall(SYS_openat, dirfd, (long)v_udev, flags, mode) : -1;
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }

    char v_sysfs[VSOUCHI_PATH_MAX];
    if (translate_sysfs_path(path, v_sysfs, sizeof(v_sysfs))) {
        long vfd = real_syscall ? real_syscall(SYS_openat, dirfd, (long)v_sysfs, flags, mode) : -1;
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
        if (strstr(path, "uevent")) {
            *handled = 1;
            return provide_virtual_uevent(parse_minor_from_path(path));
        }
    }

    if (strncmp(path, "/dev/video", 10) == 0 || (strncmp(path, "video", 5) == 0 && path[5] >= '0' && path[5] <= '9')) {
        int vfd = connect_to_broker(path, (int)flags);
        if (vfd >= 0) {
            *handled = 1;
            return vfd;
        }
    }
    return -1;
}

static ssize_t shim_v4l2_readlink(const char *pathname, char *buf, size_t bufsiz, int *handled) {
    *handled = 0;
    if (!pathname) return -1;

    const char *sub = NULL;
    if (strncmp(pathname, "/sys/dev/char/81:", 17) == 0) {
        sub = pathname + 17;
    } else if (strncmp(pathname, "/sys/class/video4linux/video", 28) == 0) {
        sub = pathname + 28;
    } else if (strncmp(pathname, "/sys/devices/virtual/video4linux/video", 38) == 0) {
        sub = pathname + 38;
    }

    if (!sub || *sub < '0' || *sub > '9') return -1;

    int minor = atoi(sub);
    while (*sub >= '0' && *sub <= '9') sub++;

    int is_dev_link = (*sub == '\0' && strncmp(pathname, "/sys/devices/", 13) != 0);
    int is_subsys_link = (strcmp(sub, "/subsystem") == 0);
    if (!is_dev_link && !is_subsys_link) return -1;

    const char *base_dir = vsouchi_get_vdev_path();
    char vpath[VSOUCHI_PATH_MAX];
    int n = snprintf(vpath, sizeof(vpath), "%s/video%d", base_dir, minor);
    if (n < 0 || (size_t)n >= sizeof(vpath)) return -1;
    if (!(real_access ? (real_access(vpath, F_OK) == 0) : (access(vpath, F_OK) == 0))) {
        return -1;
    }

    *handled = 1;
    char mock_link[128];
    if (is_subsys_link) {
        snprintf(mock_link, sizeof(mock_link), "../../../../class/video4linux");
    } else {
        snprintf(mock_link, sizeof(mock_link), "../../../devices/virtual/video4linux/video%d", minor);
    }

    size_t len = strlen(mock_link);
    if (len > bufsiz) len = bufsiz;
    memcpy(buf, mock_link, len);
    return (ssize_t)len;
}

static const ShimSubsystemOps kV4l2ShimOps = {
    .name = "v4l2",
    .is_path = shim_v4l2_is_path,
    .opendir = shim_v4l2_opendir,
    .stat = shim_v4l2_stat,
    .stat64 = shim_v4l2_stat64,
    .fstat = shim_v4l2_fstat,
    .fstat64 = shim_v4l2_fstat64,
    .fstatat = shim_v4l2_fstatat,
    .fstatat64 = shim_v4l2_fstatat64,
    .access = shim_v4l2_access,
    .open = shim_v4l2_open,
    .open64 = shim_v4l2_open64,
    .openat = shim_v4l2_openat,
    .openat64 = shim_v4l2_openat64,
    .syscall_openat = shim_v4l2_syscall_openat,
    .readlink = shim_v4l2_readlink,
    .has_event = shim_v4l2_has_event,
    .event_cleanup = shim_v4l2_event_cleanup,
    .handle_ioctl = shim_v4l2_handle_ioctl,
};

__attribute__((constructor)) static void v4l2_shim_register(void) {
    shim_register_subsystem(&kV4l2ShimOps);
}
