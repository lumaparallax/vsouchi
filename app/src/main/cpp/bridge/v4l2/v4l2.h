/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Internal declarations for the Android NDK Bridge's multi-node V4L2 state machine.
#ifndef BRIDGE_V4L2_H
#define BRIDGE_V4L2_H

#include <jni.h>
#include <stdint.h>
#include "vsouchi_ipc.h"
#include "vsouchi_v4l2.h"
#include "bridge/internal.h"

typedef struct V4l2NodeContext V4l2NodeContext;

void v4l2_jni_init(JNIEnv *env, jobject thiz);
void v4l2_jni_cleanup(JNIEnv *env, jobject thiz);

void v4l2_clear_cameras(void);
int v4l2_add_camera(int index, const char* name, const char* id,
                    int* formats, int fmt_count,
                    int* res_fmts, int* res_ws, int* res_hs, int* res_fps, int res_count,
                    int* ae_fps, int ae_fps_count,
                    int cfa, int has_focus, float min_focus, int has_exp,
                    long min_exp, long max_exp, int orientation, int hflip);

int v4l2_is_supported_command(uint32_t cmd);
int v4l2_handle_command(BridgeProviderChannel *channel, V4l2NodeContext *node,
                        const IpcOutboundHeader *hdr, const void *payload,
                        uint32_t kernel_version);

void v4l2_start_worker(void);
void v4l2_stop_worker(void);
void v4l2_cleanup(void);

int v4l2_get_width(const V4l2NodeContext *node);
int v4l2_get_height(const V4l2NodeContext *node);
int v4l2_get_sensor_width(const V4l2NodeContext *node);
int v4l2_get_sensor_height(const V4l2NodeContext *node);
int v4l2_get_fps(const V4l2NodeContext *node);
int v4l2_get_android_format(const V4l2NodeContext *node);
uint32_t v4l2_get_current_format(const V4l2NodeContext *node);

void* v4l2_get_buffer_ptr(V4l2NodeContext *node, int index);
void v4l2_set_buffer_bytesused(V4l2NodeContext *node, int index, uint32_t size);
void v4l2_set_buffer_meta(V4l2NodeContext *node, int index, uint32_t sequence, uint64_t timestamp_ns);
uint32_t v4l2_get_buffer_size(V4l2NodeContext *node, int index);
int v4l2_get_queued_index(V4l2NodeContext *node);
void v4l2_push_filled_buffer(V4l2NodeContext *node, int index);
void v4l2_abort_write(V4l2NodeContext *node, int index);
int v4l2_is_buffer_ready_for_write(V4l2NodeContext *node, int index);

#endif // BRIDGE_V4L2_H
