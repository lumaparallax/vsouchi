/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Per-node V4L2 state, buffer pool, and FIFO worker definitions for the Android Bridge.
#ifndef BRIDGE_V4L2_INTERNAL_H
#define BRIDGE_V4L2_INTERNAL_H

#include <stdint.h>
#include <pthread.h>
#include <unistd.h>
#include <linux/videodev2.h>
#include <media/NdkImageReader.h>
#include "vsouchi_ipc.h"
#include "vsouchi_v4l2.h"
#include "bridge/internal.h"

#define MAX_BUFFERS              8
#define MAX_FPS_PER_RES          16
#define MAX_V4L2_NODES           16
#define NODE_WORK_QUEUE_SIZE     32
#define NODE_DQ_QUEUE_SIZE       8
#define V4L2_CAMERA_PROVIDER_ID  1U

typedef struct {
    uint32_t pixelformat;
    char description[32];
    int android_format;
    uint32_t flags;
} FormatMap;

typedef struct {
    int android_format;
    uint32_t width;
    uint32_t height;
    uint32_t max_fps;
    uint32_t fps_count;
    uint32_t fps_list[MAX_FPS_PER_RES];
} ResolutionMap;

typedef struct {
    char name[32];
    char camera_id[16];
    char bus_info[32];
    FormatMap supported_formats[32];
    int supported_format_count;
    ResolutionMap resolutions[256];
    int res_count;
    int cfa_pattern;
    int has_focus;
    float min_focus_dist;
    int has_exposure;
    long min_exposure;
    long max_exposure;
    int orientation;
    int hflip;
} CameraProfile;

typedef struct {
    BridgeProviderChannel *channel;
    IpcOutboundHeader hdr;
    uint8_t payload[VSOUCHI_MAX_PAYLOAD];
    uint32_t kernel_version;
} V4l2WorkItem;

typedef struct {
    BridgeProviderChannel *channel;
    uint32_t client_fd;
    IpcV4l2Buffer buf;
} V4l2DqbufItem;

typedef struct V4l2NodeContext {
    int in_use;
    int registered;
    int camera_slot;
    int node_index;

    CameraProfile profile;

    uint32_t current_width;
    uint32_t current_height;
    uint32_t current_fps;
    uint32_t current_format;
    int current_android_format;
    int current_rotate;

    int current_hflip;
    int current_vflip;
    int current_focus_auto;
    int current_focus_abs;
    int current_exposure_auto;
    int current_exposure_abs;

    int last_ctrl_id;
    int last_ctrl_val;

    int buffer_fds[MAX_BUFFERS];
    uint32_t buffer_lengths[MAX_BUFFERS];
    void *buffer_ptrs[MAX_BUFFERS];
    uint32_t buffer_count;
    uint32_t buffer_bytesused[MAX_BUFFERS];
    uint32_t buffer_sequence[MAX_BUFFERS];
    uint64_t buffer_timestamp[MAX_BUFFERS];
    uint32_t frame_sequence;
    int buffer_state[MAX_BUFFERS]; // 0 = Dequeued, 1 = Queued, 2 = Done, 3 = Leased
    int next_write_idx;
    int next_read_idx;
    int event_fd;

    int in_flight_writes;
    pthread_cond_t write_done_cond;

    volatile int is_streaming;
    pthread_mutex_t mutex;
    pthread_cond_t cond;

    // NDK ImageReader and per-node scratch buffer owned by frame.c
    pthread_mutex_t reader_mutex;
    AImageReader *ndk_reader;
    uint8_t *temp_i420_buffer;
    uint32_t temp_i420_size;

    // Per-node FIFO worker queue preserving intra-node command ordering
    V4l2WorkItem work_queue[NODE_WORK_QUEUE_SIZE];
    int work_head;
    int work_tail;
    int work_count;
    int work_running;
    int work_stopping;
    pthread_t work_tid;
    pthread_mutex_t work_mutex;
    pthread_cond_t work_cond;

    // Per-node lazy DQBUF worker isolating blocked frame waits across cameras
    V4l2DqbufItem dq_queue[NODE_DQ_QUEUE_SIZE];
    int dq_head;
    int dq_tail;
    int dq_count;
    int dq_running;
    pthread_t dq_tid;
    pthread_mutex_t dq_mutex;
    pthread_cond_t dq_cond;
} V4l2NodeContext;

extern V4l2NodeContext g_v4l2_nodes[MAX_V4L2_NODES];

V4l2NodeContext *v4l2_find_node_by_index(int node_index);
V4l2NodeContext *v4l2_get_node_by_slot(int camera_slot);
void v4l2_bind_node_index(int camera_slot, int node_index);

uint32_t get_correct_colorspace(uint32_t width, uint32_t height);
uint32_t v4l2_get_current_frame_size(const V4l2NodeContext *node);
uint32_t get_max_fps_for_res(const V4l2NodeContext *node, uint32_t w, uint32_t h);

void v4l2_free_buffers(V4l2NodeContext *node);
void v4l2_destroy_reader(V4l2NodeContext *node);
void v4l2_abort_streaming(V4l2NodeContext *node);
void v4l2_queue_dqbuf_request(BridgeProviderChannel *channel, V4l2NodeContext *node,
                              uint32_t client_fd, const IpcV4l2Buffer *buf);

int v4l2_enqueue_node_work(BridgeProviderChannel *channel, V4l2NodeContext *node,
                           const IpcOutboundHeader *hdr, const void *payload,
                           uint32_t kernel_version);
void v4l2_stop_all_node_workers(void);
int v4l2_jni_notify_stream_on(V4l2NodeContext *node);
void v4l2_jni_notify_signal(V4l2NodeContext *node, int signal);

static inline int is_node_rotated_90_270(const V4l2NodeContext *node) {
    return (node->current_rotate == 90 || node->current_rotate == 270);
}

#endif // BRIDGE_V4L2_INTERNAL_H
