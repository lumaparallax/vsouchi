/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Per-node V4L2 state machine, memory provisioning, FIFO workers, and DQBUF threading.
#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <linux/memfd.h>
#include <sys/syscall.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <android/log.h>

#include "bridge/v4l2/v4l2.h"
#include "bridge/v4l2/internal.h"

#define TAG "vSouchi:V4L2State"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#ifndef V4L2_PIX_FMT_MJPEG
#define V4L2_PIX_FMT_MJPEG v4l2_fourcc('M', 'J', 'P', 'G')
#endif
#ifndef V4L2_PIX_FMT_SRGGB16
#define V4L2_PIX_FMT_SRGGB16 v4l2_fourcc('R', 'G', '1', '6')
#endif
#ifndef V4L2_FMT_FLAG_COMPRESSED
#define V4L2_FMT_FLAG_COMPRESSED 0x0001
#endif

static const FormatMap kMasterFormats[] = {
    { v4l2_fourcc('N', 'V', '1', '2'), "Y/UV 4:2:0",                 35,  0 },
    { v4l2_fourcc('Y', 'U', 'Y', 'V'), "YUYV 4:2:2",                 35,  0 },
    { v4l2_fourcc('N', 'V', '2', '1'), "Y/VU 4:2:0",                 35,  0 },
    { v4l2_fourcc('Y', 'U', '1', '2'), "Planar YUV 4:2:0",          35,  0 },
    { v4l2_fourcc('Y', 'V', '1', '2'), "Planar YVU 4:2:0",          35,  0 },
    { V4L2_PIX_FMT_MJPEG,              "Motion-JPEG",               256,  V4L2_FMT_FLAG_COMPRESSED },
    { V4L2_PIX_FMT_SRGGB16,            "16-bit Bayer RGRG/GBGB",     32,  0 }
};

#define MASTER_FORMAT_COUNT (sizeof(kMasterFormats) / sizeof(kMasterFormats[0]))

V4l2NodeContext g_v4l2_nodes[MAX_V4L2_NODES];
static int g_nodes_initialized = 0;
static pthread_mutex_t g_v4l2_registry_mutex = PTHREAD_MUTEX_INITIALIZER;

static void ensure_nodes_initialized(void) {
    pthread_mutex_lock(&g_v4l2_registry_mutex);
    if (!g_nodes_initialized) {
        for (int i = 0; i < MAX_V4L2_NODES; i++) {
            V4l2NodeContext *n = &g_v4l2_nodes[i];
            memset(n, 0, sizeof(*n));
            n->camera_slot = i;
            n->node_index = -1;
            n->event_fd = -1;
            for (int b = 0; b < MAX_BUFFERS; b++) {
                n->buffer_fds[b] = -1;
            }
            pthread_mutex_init(&n->mutex, NULL);

            pthread_condattr_t cond_attr;
            pthread_condattr_init(&cond_attr);
            pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
            pthread_cond_init(&n->cond, &cond_attr);
            pthread_condattr_destroy(&cond_attr);

            pthread_cond_init(&n->write_done_cond, NULL);
            pthread_mutex_init(&n->reader_mutex, NULL);
            pthread_mutex_init(&n->work_mutex, NULL);
            pthread_cond_init(&n->work_cond, NULL);
            pthread_mutex_init(&n->dq_mutex, NULL);
            pthread_cond_init(&n->dq_cond, NULL);
        }
        g_nodes_initialized = 1;
    }
    pthread_mutex_unlock(&g_v4l2_registry_mutex);
}

V4l2NodeContext *v4l2_find_node_by_index(int node_index) {
    if (node_index < 0) return NULL;
    ensure_nodes_initialized();

    V4l2NodeContext *found = NULL;
    pthread_mutex_lock(&g_v4l2_registry_mutex);
    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        if (g_v4l2_nodes[i].in_use && g_v4l2_nodes[i].registered &&
            g_v4l2_nodes[i].node_index == node_index) {
            found = &g_v4l2_nodes[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_v4l2_registry_mutex);
    return found;
}

V4l2NodeContext *v4l2_get_node_by_slot(int camera_slot) {
    if (camera_slot < 0 || camera_slot >= MAX_V4L2_NODES) return NULL;
    ensure_nodes_initialized();
    return &g_v4l2_nodes[camera_slot];
}

void v4l2_bind_node_index(int camera_slot, int node_index) {
    if (camera_slot < 0 || camera_slot >= MAX_V4L2_NODES) return;
    ensure_nodes_initialized();

    pthread_mutex_lock(&g_v4l2_registry_mutex);
    g_v4l2_nodes[camera_slot].node_index = node_index;
    g_v4l2_nodes[camera_slot].registered = (node_index >= 0) ? 1 : 0;
    pthread_mutex_unlock(&g_v4l2_registry_mutex);
}

uint32_t get_correct_colorspace(uint32_t width, uint32_t height) {
    if (width >= 1280 || height >= 720) return V4L2_COLORSPACE_REC709;
    return V4L2_COLORSPACE_SMPTE170M;
}

uint32_t v4l2_get_current_frame_size(const V4l2NodeContext *node) {
    if (!node) return 0;
    if (node->current_format == V4L2_PIX_FMT_MJPEG) {
        return node->current_width * node->current_height * 2;
    } else if (node->current_format == v4l2_fourcc('R', 'G', '1', '6') ||
               node->current_format == v4l2_fourcc('G', 'R', '1', '6') ||
               node->current_format == v4l2_fourcc('G', 'B', '1', '6') ||
               node->current_format == v4l2_fourcc('B', 'G', '1', '6') ||
               node->current_format == v4l2_fourcc('Y', 'U', 'Y', 'V')) {
        return node->current_width * node->current_height * 2;
    }
    return (node->current_width * node->current_height * 3) / 2;
}

uint32_t get_max_fps_for_res(const V4l2NodeContext *node, uint32_t w, uint32_t h) {
    if (!node) return 30;
    uint32_t sw = is_node_rotated_90_270(node) ? h : w;
    uint32_t sh = is_node_rotated_90_270(node) ? w : h;
    for (int i = 0; i < node->profile.res_count; i++) {
        if (node->profile.resolutions[i].android_format == node->current_android_format &&
            node->profile.resolutions[i].width == sw &&
            node->profile.resolutions[i].height == sh) {
            return node->profile.resolutions[i].max_fps;
        }
    }
    return 30;
}

static void* node_fifo_worker_func(void* arg) {
    V4l2NodeContext *node = (V4l2NodeContext *)arg;

    while (1) {
        pthread_mutex_lock(&node->work_mutex);
        while (node->work_count == 0 && !node->work_stopping) {
            pthread_cond_wait(&node->work_cond, &node->work_mutex);
        }

        if (node->work_stopping && node->work_count == 0) {
            node->work_running = 0;
            pthread_mutex_unlock(&node->work_mutex);
            break;
        }

        V4l2WorkItem item = node->work_queue[node->work_head];
        node->work_head = (node->work_head + 1) % NODE_WORK_QUEUE_SIZE;
        node->work_count--;
        pthread_mutex_unlock(&node->work_mutex);

        int signal = v4l2_handle_command(item.channel, node, &item.hdr,
                                         (item.hdr.payload_size > 0) ? item.payload : NULL,
                                         item.kernel_version);
        if (signal > 0) {
            v4l2_jni_notify_signal(node, signal);
        }

        bridge_channel_release(item.channel);
    }

    return NULL;
}

static void stop_node_worker(V4l2NodeContext *node) {
    pthread_t work_tid;
    pthread_t dq_tid;
    int join_work = 0;
    int join_dq = 0;

    pthread_mutex_lock(&node->work_mutex);
    while (__atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
        pthread_cond_wait(&node->work_cond, &node->work_mutex);
    }
    __atomic_store_n(&node->work_stopping, 1, __ATOMIC_RELEASE);
    while (node->work_count > 0) {
        V4l2WorkItem item = node->work_queue[node->work_head];
        node->work_head = (node->work_head + 1) % NODE_WORK_QUEUE_SIZE;
        node->work_count--;
        bridge_channel_release(item.channel);
    }
    if (node->work_running) {
        pthread_cond_broadcast(&node->work_cond);
        work_tid = node->work_tid;
        join_work = 1;
    }
    pthread_mutex_unlock(&node->work_mutex);

    pthread_mutex_lock(&node->mutex);
    pthread_cond_broadcast(&node->cond);
    pthread_mutex_unlock(&node->mutex);

    pthread_mutex_lock(&node->dq_mutex);
    while (node->dq_count > 0) {
        V4l2DqbufItem item = node->dq_queue[node->dq_head];
        node->dq_head = (node->dq_head + 1) % NODE_DQ_QUEUE_SIZE;
        node->dq_count--;
        bridge_channel_release(item.channel);
    }
    if (node->dq_running) {
        pthread_cond_broadcast(&node->dq_cond);
        dq_tid = node->dq_tid;
        join_dq = 1;
    }
    pthread_mutex_unlock(&node->dq_mutex);

    if (join_work) {
        pthread_join(work_tid, NULL);
    }
    if (join_dq) {
        pthread_join(dq_tid, NULL);
    }

    pthread_mutex_lock(&node->dq_mutex);
    node->dq_running = 0;
    node->dq_head = 0;
    node->dq_tail = 0;
    node->dq_count = 0;
    pthread_cond_broadcast(&node->dq_cond);
    pthread_mutex_unlock(&node->dq_mutex);

    pthread_mutex_lock(&node->work_mutex);
    node->work_running = 0;
    node->work_head = 0;
    node->work_tail = 0;
    node->work_count = 0;
    __atomic_store_n(&node->work_stopping, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&node->work_cond);
    pthread_mutex_unlock(&node->work_mutex);
}

void v4l2_stop_all_node_workers(void) {
    ensure_nodes_initialized();
    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        stop_node_worker(&g_v4l2_nodes[i]);
    }
}

int v4l2_enqueue_node_work(BridgeProviderChannel *channel, V4l2NodeContext *node,
                           const IpcOutboundHeader *hdr, const void *payload,
                           uint32_t kernel_version) {
    if (!channel || !node || !hdr) return -EINVAL;

    bridge_channel_retain(channel);

    pthread_mutex_lock(&node->work_mutex);
    if (!node->in_use || __atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&node->work_mutex);
        bridge_channel_release(channel);
        return -ENODEV;
    }

    if (node->work_count >= NODE_WORK_QUEUE_SIZE) {
        pthread_mutex_unlock(&node->work_mutex);
        bridge_channel_release(channel);
        return -EBUSY;
    }

    if (!node->work_running) {
        node->work_stopping = 0;
        if (pthread_create(&node->work_tid, NULL, node_fifo_worker_func, node) != 0) {
            pthread_mutex_unlock(&node->work_mutex);
            bridge_channel_release(channel);
            return -ENOMEM;
        }
        node->work_running = 1;
    }

    V4l2WorkItem *slot = &node->work_queue[node->work_tail];
    slot->channel = channel;
    slot->hdr = *hdr;
    slot->kernel_version = kernel_version;
    if (payload && hdr->payload_size > 0) {
        memcpy(slot->payload, payload, hdr->payload_size);
    }

    node->work_tail = (node->work_tail + 1) % NODE_WORK_QUEUE_SIZE;
    node->work_count++;
    pthread_cond_signal(&node->work_cond);
    pthread_mutex_unlock(&node->work_mutex);

    return 0;
}

void v4l2_clear_cameras(void) {
    ensure_nodes_initialized();

    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        V4l2NodeContext *node = &g_v4l2_nodes[i];
        int was_registered = 0;
        int old_node_index = -1;

        pthread_mutex_lock(&g_v4l2_registry_mutex);
        if (node->in_use) {
            was_registered = node->registered;
            old_node_index = node->node_index;
            node->registered = 0;
            node->node_index = -1;
        }
        pthread_mutex_unlock(&g_v4l2_registry_mutex);

        stop_node_worker(node);

        if (was_registered && old_node_index >= 0) {
            bridge_unregister_node(SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID, old_node_index);
        }

        pthread_mutex_lock(&node->mutex);
        node->is_streaming = 0;
        pthread_cond_broadcast(&node->cond);
        pthread_mutex_unlock(&node->mutex);

        v4l2_free_buffers(node);

        pthread_mutex_lock(&g_v4l2_registry_mutex);
        node->in_use = 0;
        pthread_mutex_unlock(&g_v4l2_registry_mutex);
    }
}

int v4l2_add_camera(int index, const char* name, const char* id,
                    int* formats, int fmt_count,
                    int* res_fmts, int* res_ws, int* res_hs, int* res_fps, int res_count,
                    int* ae_fps, int ae_fps_count,
                    int cfa, int has_focus, float min_focus, int has_exp,
                    long min_exp, long max_exp, int orientation, int hflip) {
    if (index < 0 || index >= MAX_V4L2_NODES) return -1;
    ensure_nodes_initialized();

    V4l2NodeContext *node = &g_v4l2_nodes[index];
    stop_node_worker(node);
    v4l2_free_buffers(node);

    pthread_mutex_lock(&node->mutex);
    CameraProfile *cam = &node->profile;
    memset(cam, 0, sizeof(CameraProfile));

    snprintf(cam->name, sizeof(cam->name), "%s", name ? name : "vSouchi Virtual Camera");
    snprintf(cam->camera_id, sizeof(cam->camera_id), "%s", id ? id : "0");
    snprintf(cam->bus_info, sizeof(cam->bus_info), "platform:vsouchi-cam%s", cam->camera_id);

    uint32_t bayer_fourcc = V4L2_PIX_FMT_SRGGB16;
    const char *bayer_desc = "16-bit Bayer RGRG/GBGB";
    if (cfa == 1) { bayer_fourcc = v4l2_fourcc('G', 'R', '1', '6'); bayer_desc = "16-bit Bayer GRGR/BGBG"; }
    else if (cfa == 2) { bayer_fourcc = v4l2_fourcc('G', 'B', '1', '6'); bayer_desc = "16-bit Bayer GBGB/RGRG"; }
    else if (cfa == 3) { bayer_fourcc = v4l2_fourcc('B', 'G', '1', '6'); bayer_desc = "16-bit Bayer BGBG/GRGR"; }

    cam->supported_format_count = 0;
    for (size_t m = 0; m < MASTER_FORMAT_COUNT; ++m) {
        int req_android_fmt = kMasterFormats[m].android_format;
        int is_supported = 0;

        for (int i = 0; i < fmt_count; ++i) {
            if (formats[i] == req_android_fmt) {
                is_supported = 1;
                break;
            }
        }

        if (is_supported && cam->supported_format_count < 32) {
            FormatMap fmt = kMasterFormats[m];
            if (req_android_fmt == 32) {
                fmt.pixelformat = bayer_fourcc;
                snprintf(fmt.description, sizeof(fmt.description), "%s", bayer_desc);
            }
            cam->supported_formats[cam->supported_format_count++] = fmt;
        }
    }

    cam->res_count = (res_count > 256) ? 256 : res_count;
    for (int i = 0; i < cam->res_count; i++) {
        cam->resolutions[i].android_format = res_fmts[i];
        cam->resolutions[i].width = (uint32_t)res_ws[i];
        cam->resolutions[i].height = (uint32_t)res_hs[i];
        uint32_t max_f = (uint32_t)res_fps[i];
        cam->resolutions[i].max_fps = max_f;

        uint32_t count = 0;

        /* If max_fps is not in ae_fps, insert it first */
        int has_exact_max = 0;
        for (int f = 0; f < ae_fps_count; f++) {
            if ((uint32_t)ae_fps[f] == max_f) {
                has_exact_max = 1;
                break;
            }
        }
        if (!has_exact_max && max_f > 0 && count < MAX_FPS_PER_RES) {
            cam->resolutions[i].fps_list[count++] = max_f;
        }

        for (int f = 0; f < ae_fps_count && count < MAX_FPS_PER_RES; f++) {
            uint32_t rate = (uint32_t)ae_fps[f];
            if (rate <= max_f && rate > 0) {
                if (rate != max_f) {
                    cam->resolutions[i].fps_list[count++] = rate;
                } else if (has_exact_max && count == 0) {
                    cam->resolutions[i].fps_list[count++] = rate;
                }
            }
        }

        if (count == 0) {
            cam->resolutions[i].fps_list[count++] = (max_f > 0) ? max_f : 30;
        }
        cam->resolutions[i].fps_count = count;
    }

    cam->cfa_pattern = cfa;
    cam->has_focus = has_focus;
    cam->min_focus_dist = min_focus;
    cam->has_exposure = has_exp;
    cam->min_exposure = min_exp;
    cam->max_exposure = max_exp;
    cam->orientation = orientation;
    cam->hflip = hflip;

    node->current_hflip = hflip;
    node->current_vflip = 0;
    node->current_rotate = 0;
    node->current_focus_auto = 1;
    node->current_focus_abs = 0;
    node->current_exposure_auto = 0;
    node->current_exposure_abs = 156;
    node->is_streaming = 0;

    if (cam->supported_format_count > 0) {
        node->current_format = cam->supported_formats[0].pixelformat;
        node->current_android_format = cam->supported_formats[0].android_format;
    } else {
        node->current_format = v4l2_fourcc('N', 'V', '1', '2');
        node->current_android_format = 35;
    }

    int target_idx = -1;
    for (int i = 0; i < cam->res_count; ++i) {
        if (cam->resolutions[i].android_format == node->current_android_format &&
            cam->resolutions[i].width == 1920 && cam->resolutions[i].height == 1080) {
            target_idx = i;
            break;
        }
    }
    if (target_idx == -1) {
        for (int i = 0; i < cam->res_count; ++i) {
            if (cam->resolutions[i].android_format == node->current_android_format &&
                cam->resolutions[i].width == 1280 && cam->resolutions[i].height == 720) {
                target_idx = i;
                break;
            }
        }
    }
    if (target_idx == -1) {
        for (int i = 0; i < cam->res_count; ++i) {
            if (cam->resolutions[i].android_format == node->current_android_format) {
                target_idx = i;
                break;
            }
        }
    }
    if (target_idx == -1) target_idx = 0;

    if (cam->res_count > 0) {
        node->current_width = cam->resolutions[target_idx].width;
        node->current_height = cam->resolutions[target_idx].height;
        node->current_fps = get_max_fps_for_res(node, node->current_width, node->current_height);
    } else {
        node->current_width = 1280;
        node->current_height = 720;
        node->current_fps = 30;
    }
    pthread_mutex_unlock(&node->mutex);

    pthread_mutex_lock(&g_v4l2_registry_mutex);
    node->in_use = 1;
    node->registered = 0;
    node->node_index = -1;
    pthread_mutex_unlock(&g_v4l2_registry_mutex);

    return 0;
}

int v4l2_get_android_format(const V4l2NodeContext *node) { return node ? node->current_android_format : 35; }
int v4l2_get_sensor_width(const V4l2NodeContext *node) {
    if (!node) return 0;
    return is_node_rotated_90_270(node) ? (int)node->current_height : (int)node->current_width;
}
int v4l2_get_sensor_height(const V4l2NodeContext *node) {
    if (!node) return 0;
    return is_node_rotated_90_270(node) ? (int)node->current_width : (int)node->current_height;
}
int v4l2_get_fps(const V4l2NodeContext *node) { return node ? (int)node->current_fps : 30; }

void v4l2_free_buffers(V4l2NodeContext *node) {
    if (!node) return;
    pthread_mutex_lock(&node->mutex);

    /* Drain in-flight frame conversions before unmapping memory */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 50000000L; // 50ms cap
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    while (node->in_flight_writes > 0) {
        if (pthread_cond_timedwait(&node->write_done_cond, &node->mutex, &ts) != 0) {
            break;
        }
    }

    if (node->event_fd >= 0) {
        close(node->event_fd);
        node->event_fd = -1;
    }
    for (int i = 0; i < MAX_BUFFERS; i++) {
        if (node->buffer_ptrs[i] != NULL && node->buffer_ptrs[i] != MAP_FAILED) {
            munmap(node->buffer_ptrs[i], node->buffer_lengths[i]);
            node->buffer_ptrs[i] = NULL;
        }
        if (node->buffer_fds[i] >= 0) {
            close(node->buffer_fds[i]);
            node->buffer_fds[i] = -1;
        }
        node->buffer_lengths[i] = 0;
        node->buffer_bytesused[i] = 0;
        node->buffer_sequence[i] = 0;
        node->buffer_timestamp[i] = 0;
        node->buffer_state[i] = 0;
    }
    node->buffer_count = 0;
    node->next_write_idx = 0;
    node->next_read_idx = 0;
    pthread_mutex_unlock(&node->mutex);
}

void v4l2_abort_streaming(V4l2NodeContext *node) {
    if (!node) return;
    pthread_mutex_lock(&node->mutex);
    node->is_streaming = 0;
    for (uint32_t i = 0; i < node->buffer_count; i++) {
        if (node->buffer_state[i] != 3) {
            node->buffer_state[i] = 0;
        }
    }
    if (node->event_fd >= 0) {
        uint64_t wake_val = 1;
        ssize_t ignored = write(node->event_fd, &wake_val, sizeof(wake_val));
        (void)ignored;
    }
    pthread_cond_broadcast(&node->cond);
    pthread_mutex_unlock(&node->mutex);
}

void v4l2_cleanup(void) {
    ensure_nodes_initialized();
    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        V4l2NodeContext *node = &g_v4l2_nodes[i];
        pthread_mutex_lock(&node->mutex);
        node->is_streaming = 0;
        pthread_cond_broadcast(&node->cond);
        pthread_mutex_unlock(&node->mutex);

        /* Destroy ImageReader outside node->mutex so in-flight callbacks finish before unmapping */
        v4l2_destroy_reader(node);
        v4l2_free_buffers(node);
    }
}

static void* node_dqbuf_worker_func(void* arg) {
    V4l2NodeContext *node = (V4l2NodeContext *)arg;

    while (1) {
        pthread_mutex_lock(&node->dq_mutex);
        while (node->dq_count == 0 && !__atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&node->dq_cond, &node->dq_mutex);
        }

        if (__atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE) && node->dq_count == 0) {
            pthread_mutex_unlock(&node->dq_mutex);
            break;
        }

        V4l2DqbufItem item = node->dq_queue[node->dq_head];
        node->dq_head = (node->dq_head + 1) % NODE_DQ_QUEUE_SIZE;
        node->dq_count--;
        pthread_mutex_unlock(&node->dq_mutex);

        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += 2; // Bounded under the Broker's 4-second reply timer

        pthread_mutex_lock(&node->mutex);
        int idx = -1;
        int timed_out = 0;
        while (node->is_streaming && !__atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
            for (int i = 0; i < (int)node->buffer_count; i++) {
                int candidate = (node->next_read_idx + i) % (int)node->buffer_count;
                if (node->buffer_state[candidate] == 2) {
                    idx = candidate;
                    node->next_read_idx = (candidate + 1) % (int)node->buffer_count;
                    break;
                }
            }
            if (idx != -1) break;
            if (pthread_cond_timedwait(&node->cond, &node->mutex, &ts) == ETIMEDOUT) {
                timed_out = 1;
                break;
            }
        }

        int send_eagain = 0;
        if (idx != -1) {
            node->buffer_state[idx] = 0;
            item.buf.index = (uint32_t)idx;
            item.buf.bytesused = node->buffer_bytesused[idx];
            item.buf.length = node->buffer_lengths[idx];
            item.buf.flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
            item.buf.sequence = node->buffer_sequence[idx];
            item.buf.timestamp_ns = node->buffer_timestamp[idx];
        } else if (timed_out && node->is_streaming &&
                   !__atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
            send_eagain = 1;
        } else {
            item.buf.length = 0xFFFFFFFF;
        }
        uint32_t node_idx = (uint32_t)node->node_index;
        pthread_mutex_unlock(&node->mutex);

        if (send_eagain) {
            bridge_provider_send_error(item.channel, SUBSYSTEM_ID_V4L2, node_idx,
                                       item.client_fd, EAGAIN);
        } else {
            bridge_provider_send_reply(item.channel, SUBSYSTEM_ID_V4L2, node_idx,
                                       item.client_fd, 0, &item.buf, sizeof(IpcV4l2Buffer));
        }
        bridge_channel_release(item.channel);
    }

    return NULL;
}

void v4l2_queue_dqbuf_request(BridgeProviderChannel *channel, V4l2NodeContext *node,
                              uint32_t client_fd, const IpcV4l2Buffer *buf) {
    if (!channel || !node || !buf) return;

    IpcV4l2Buffer reply_buf = *buf;
    int immediate_reply = 0;
    uint32_t node_idx = 0;

    pthread_mutex_lock(&node->mutex);
    node_idx = (uint32_t)node->node_index;
    if (!node->is_streaming || __atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
        reply_buf.length = 0xFFFFFFFF;
        immediate_reply = 1;
    } else {
        for (int i = 0; i < (int)node->buffer_count; i++) {
            int candidate = (node->next_read_idx + i) % (int)node->buffer_count;
            if (node->buffer_state[candidate] == 2) {
                node->next_read_idx = (candidate + 1) % (int)node->buffer_count;
                node->buffer_state[candidate] = 0;
                reply_buf.index = (uint32_t)candidate;
                reply_buf.bytesused = node->buffer_bytesused[candidate];
                reply_buf.length = node->buffer_lengths[candidate];
                reply_buf.flags = V4L2_BUF_FLAG_MAPPED | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
                reply_buf.sequence = node->buffer_sequence[candidate];
                reply_buf.timestamp_ns = node->buffer_timestamp[candidate];
                immediate_reply = 1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&node->mutex);

    if (immediate_reply) {
        bridge_provider_send_reply(channel, SUBSYSTEM_ID_V4L2, node_idx,
                                   client_fd, 0, &reply_buf, sizeof(IpcV4l2Buffer));
        return;
    }

    bridge_channel_retain(channel);

    int reject_err = 0;
    pthread_mutex_lock(&node->dq_mutex);
    if (!node->in_use || __atomic_load_n(&node->work_stopping, __ATOMIC_ACQUIRE)) {
        reject_err = ENODEV;
    } else if (node->dq_count >= NODE_DQ_QUEUE_SIZE) {
        LOGE("CRITICAL: Node %d DQBUF Queue Overflow! App is requesting frames too fast.", node->node_index);
        reject_err = EBUSY;
    } else {
        if (!node->dq_running) {
            if (pthread_create(&node->dq_tid, NULL, node_dqbuf_worker_func, node) != 0) {
                reject_err = ENOMEM;
            } else {
                node->dq_running = 1;
            }
        }
        if (reject_err == 0) {
            V4l2DqbufItem *slot = &node->dq_queue[node->dq_tail];
            slot->channel = channel;
            slot->client_fd = client_fd;
            slot->buf = *buf;
            node->dq_tail = (node->dq_tail + 1) % NODE_DQ_QUEUE_SIZE;
            node->dq_count++;
            pthread_cond_signal(&node->dq_cond);
        }
    }
    pthread_mutex_unlock(&node->dq_mutex);

    if (reject_err != 0) {
        if (reject_err == ENODEV) {
            reply_buf.length = 0xFFFFFFFF;
            bridge_provider_send_reply(channel, SUBSYSTEM_ID_V4L2, node_idx,
                                       client_fd, 0, &reply_buf, sizeof(IpcV4l2Buffer));
        } else {
            bridge_provider_send_error(channel, SUBSYSTEM_ID_V4L2, node_idx,
                                       client_fd, reject_err);
        }
        bridge_channel_release(channel);
    }
}

int v4l2_is_buffer_ready_for_write(V4l2NodeContext *node, int index) {
    if (!node || index < 0 || index >= (int)node->buffer_count) return 0;
    int ready = 0;
    pthread_mutex_lock(&node->mutex);
    if (node->buffer_state[index] == 3 && node->is_streaming) ready = 1;
    pthread_mutex_unlock(&node->mutex);
    return ready;
}

void* v4l2_get_buffer_ptr(V4l2NodeContext *node, int index) {
    if (!node || index < 0 || index >= (int)node->buffer_count) return NULL;
    return node->buffer_ptrs[index];
}

uint32_t v4l2_get_buffer_size(V4l2NodeContext *node, int index) {
    if (!node || index < 0 || index >= (int)node->buffer_count) return 0;
    return node->buffer_lengths[index];
}

int v4l2_get_queued_index(V4l2NodeContext *node) {
    if (!node) return -1;
    pthread_mutex_lock(&node->mutex);
    if (!node->is_streaming) {
        pthread_mutex_unlock(&node->mutex);
        return -1;
    }
    for (int i = 0; i < (int)node->buffer_count; i++) {
        int candidate = (node->next_write_idx + i) % (int)node->buffer_count;
        if (node->buffer_state[candidate] == 1) {
            node->next_write_idx = (candidate + 1) % (int)node->buffer_count;
            node->buffer_state[candidate] = 3;
            node->in_flight_writes++;
            pthread_mutex_unlock(&node->mutex);
            return candidate;
        }
    }
    pthread_mutex_unlock(&node->mutex);
    return -1;
}

void v4l2_push_filled_buffer(V4l2NodeContext *node, int index) {
    if (!node) return;
    pthread_mutex_lock(&node->mutex);
    if (index >= 0 && index < (int)node->buffer_count) {
        if (node->is_streaming) {
            node->buffer_state[index] = 2;
            if (node->event_fd >= 0) {
                uint64_t val = 1;
                ssize_t ignored = write(node->event_fd, &val, sizeof(val));
                (void)ignored;
            }
            pthread_cond_signal(&node->cond);
        } else {
            node->buffer_state[index] = 0;
        }
    }
    if (node->in_flight_writes > 0) {
        node->in_flight_writes--;
        if (node->in_flight_writes == 0) {
            pthread_cond_broadcast(&node->write_done_cond);
        }
    }
    pthread_mutex_unlock(&node->mutex);
}

void v4l2_abort_write(V4l2NodeContext *node, int index) {
    if (!node) return;
    pthread_mutex_lock(&node->mutex);
    if (index >= 0 && index < (int)node->buffer_count) {
        node->buffer_state[index] = node->is_streaming ? 1 : 0;
    }
    if (node->in_flight_writes > 0) {
        node->in_flight_writes--;
        if (node->in_flight_writes == 0) {
            pthread_cond_broadcast(&node->write_done_cond);
        }
    }
    pthread_mutex_unlock(&node->mutex);
}

void v4l2_set_buffer_bytesused(V4l2NodeContext *node, int index, uint32_t size) {
    if (node && index >= 0 && index < (int)node->buffer_count) {
        node->buffer_bytesused[index] = size;
    }
}

void v4l2_set_buffer_meta(V4l2NodeContext *node, int index, uint32_t sequence, uint64_t timestamp_ns) {
    if (node && index >= 0 && index < (int)node->buffer_count) {
        node->buffer_sequence[index] = sequence;
        node->buffer_timestamp[index] = timestamp_ns;
    }
}
