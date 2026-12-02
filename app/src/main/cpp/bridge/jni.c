/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Generic JNI transport setup and blocking IPC socket loop for the Android Bridge.
#define _GNU_SOURCE
#include <jni.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/utsname.h>
#include "vsouchi_ipc.h"
#include "bridge/v4l2/v4l2.h"

#ifndef KERNEL_VERSION
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#endif

static int g_socket_fd = -1;
static uint32_t g_kernel_version = 0;

static uint32_t get_real_kernel_version(void) {
    struct utsname un;
    if (uname(&un) == 0) {
        int major = 0, minor = 0, rev = 0;
        sscanf(un.release, "%d.%d.%d", &major, &minor, &rev);
        return KERNEL_VERSION(major, minor, rev);
    }
    return KERNEL_VERSION(5, 10, 0);
}

static int read_exact_ipc(int fd, void *buf, size_t count) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < count) {
        ssize_t n = read(fd, p + total, count - total);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    JNIEnv* env;
    if ((*vm)->GetEnv(vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) return -1;
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_NativeBridge_nativeConnect(JNIEnv *env, jobject thiz, jint uds_fd) {
    (void)env;
    (void)thiz;
    if (uds_fd < 0) return JNI_FALSE;
    g_socket_fd = uds_fd;
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_NativeBridge_nativeStartLoop(JNIEnv *env, jobject thiz, jint socket_fd) {
    if (g_kernel_version == 0) {
        g_kernel_version = get_real_kernel_version();
    }

    v4l2_jni_init(env, thiz);

    while (1) {
        IpcOutboundHeader req;
        if (read_exact_ipc(socket_fd, &req, sizeof(IpcOutboundHeader)) != 0) {
            v4l2_jni_cleanup(env, thiz);
            break;
        }

        if (v4l2_jni_dispatch(env, thiz, socket_fd, req.client_fd, req.cmd, g_kernel_version) < 0) {
            break;
        }
    }
}
