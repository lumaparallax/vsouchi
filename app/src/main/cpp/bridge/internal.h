/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Internal subsystem registration and dispatch definitions for the Android Bridge.
#ifndef BRIDGE_INTERNAL_H
#define BRIDGE_INTERNAL_H

#include <jni.h>
#include <stdint.h>

#define MAX_BRIDGE_SUBSYSTEMS 8

typedef struct {
    const char *name;
    void (*init)(JNIEnv *env, jobject thiz);
    int (*dispatch)(JNIEnv *env, jobject thiz, int socket_fd, uint32_t client_fd, uint32_t cmd, uint32_t kernel_version);
    void (*cleanup)(JNIEnv *env, jobject thiz);
} BridgeSubsystemOps;

int bridge_register_subsystem(const BridgeSubsystemOps *ops);
void bridge_subsystems_init(JNIEnv *env, jobject thiz);
int bridge_subsystems_dispatch(JNIEnv *env, jobject thiz, int socket_fd, uint32_t client_fd, uint32_t cmd, uint32_t kernel_version);
void bridge_subsystems_cleanup(JNIEnv *env, jobject thiz);

#endif // BRIDGE_INTERNAL_H
