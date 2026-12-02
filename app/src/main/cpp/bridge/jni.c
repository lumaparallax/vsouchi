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
#include "bridge/internal.h"

#ifndef KERNEL_VERSION
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#endif

static int g_socket_fd = -1;
static uint32_t g_kernel_version = 0;

static const BridgeSubsystemOps *g_subsystems[MAX_BRIDGE_SUBSYSTEMS];
static int g_subsystem_count = 0;

int bridge_register_subsystem(const BridgeSubsystemOps *ops) {
    if (!ops || g_subsystem_count >= MAX_BRIDGE_SUBSYSTEMS) {
        return -1;
    }
    g_subsystems[g_subsystem_count++] = ops;
    return 0;
}

void bridge_subsystems_init(JNIEnv *env, jobject thiz) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->init) {
            g_subsystems[i]->init(env, thiz);
        }
    }
}

int bridge_subsystems_dispatch(JNIEnv *env, jobject thiz, int socket_fd, uint32_t client_fd, uint32_t cmd, uint32_t kernel_version) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->dispatch) {
            int rc = g_subsystems[i]->dispatch(env, thiz, socket_fd, client_fd, cmd, kernel_version);
            if (rc != 0) {
                return rc;
            }
        }
    }
    return 0;
}

void bridge_subsystems_cleanup(JNIEnv *env, jobject thiz) {
    for (int i = 0; i < g_subsystem_count; i++) {
        if (g_subsystems[i]->cleanup) {
            g_subsystems[i]->cleanup(env, thiz);
        }
    }
}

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

    bridge_subsystems_init(env, thiz);

    while (1) {
        IpcOutboundHeader req;
        if (read_exact_ipc(socket_fd, &req, sizeof(IpcOutboundHeader)) != 0) {
            bridge_subsystems_cleanup(env, thiz);
            break;
        }

        if (bridge_subsystems_dispatch(env, thiz, socket_fd, req.client_fd, req.cmd, g_kernel_version) < 0) {
            break;
        }
    }
}

