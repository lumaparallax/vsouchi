/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// V4L2 provider channel lifecycle, dynamic camera node registration, and Java callback dispatch.
#define _GNU_SOURCE
#include <jni.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <linux/videodev2.h>
#include <android/log.h>
#include "vsouchi_ipc.h"
#include "bridge/internal.h"
#include "bridge/v4l2/internal.h"
#include "bridge/v4l2/v4l2.h"

#define TAG "vSouchi:BridgeJNI"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

static JavaVM *g_v4l2_jvm = NULL;
static jobject g_v4l2_bridge_obj = NULL;

static jmethodID method_onStreamOn = NULL;
static jmethodID method_onStreamOff = NULL;
static jmethodID method_onDisconnect = NULL;
static jmethodID method_onSetControl = NULL;
static jmethodID method_onBridgeConnected = NULL;

typedef enum {
    V4L2_REC_IDLE = 0,
    V4L2_REC_RUNNING,
    V4L2_REC_RERUN,
    V4L2_REC_SHUTDOWN
} V4l2RecoveryState;

static BridgeProviderChannel *g_v4l2_channel = NULL;
static pthread_mutex_t g_v4l2_channel_mutex = PTHREAD_MUTEX_INITIALIZER;
static V4l2RecoveryState g_recovery_state = V4L2_REC_IDLE;
static int g_recovery_joinable = 0;
static pthread_t g_recovery_tid;

static int v4l2_provider_dispatch(BridgeProviderChannel *channel, const IpcOutboundHeader *hdr,
                                  const void *payload, uint32_t kernel_version) {
    if (!channel || !hdr) return -EINVAL;

    if (!v4l2_is_supported_command(hdr->cmd)) {
        return -ENOSYS;
    }

    V4l2NodeContext *node = v4l2_find_node_by_index((int)hdr->node_index);
    if (!node) {
        bridge_provider_send_error(channel, hdr->subsystem_id, hdr->node_index,
                                   hdr->client_fd, ENODEV);
        return 0;
    }

    if (hdr->cmd == CMD_DQBUF) {
        if (!payload || hdr->payload_size < sizeof(IpcV4l2Buffer)) {
            bridge_provider_send_error(channel, hdr->subsystem_id, hdr->node_index,
                                       hdr->client_fd, EINVAL);
            return 0;
        }
        IpcV4l2Buffer buf;
        memcpy(&buf, payload, sizeof(buf));
        v4l2_queue_dqbuf_request(channel, node, hdr->client_fd, &buf);
        return 0;
    }

    int rc = v4l2_enqueue_node_work(channel, node, hdr, payload, kernel_version);
    if (rc < 0) {
        bridge_provider_send_error(channel, hdr->subsystem_id, hdr->node_index,
                                   hdr->client_fd, -rc);
    }
    return 0;
}

static const BridgeProviderOps kV4l2ProviderOps;

static void *v4l2_recovery_thread_func(void *arg) {
    (void)arg;

    while (1) {
        int need_register = 0;
        pthread_mutex_lock(&g_v4l2_channel_mutex);
        if (g_recovery_state == V4L2_REC_SHUTDOWN) {
            pthread_mutex_unlock(&g_v4l2_channel_mutex);
            return NULL;
        }
        g_recovery_state = V4L2_REC_RUNNING;
        need_register = (g_v4l2_channel == NULL);
        pthread_mutex_unlock(&g_v4l2_channel_mutex);

        int reg_ok = 1;
        if (need_register) {
            BridgeProviderChannel *ch = bridge_register_provider(
                SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID, "v4l2-camera", &kV4l2ProviderOps, NULL);

            if (ch != NULL) {
                int adopt = 0;
                int rerun_or_stop = 0;
                pthread_mutex_lock(&g_v4l2_channel_mutex);
                if (g_recovery_state == V4L2_REC_RUNNING && g_v4l2_channel == NULL) {
                    g_v4l2_channel = ch;
                    adopt = 1;
                } else if (g_recovery_state != V4L2_REC_RUNNING) {
                    rerun_or_stop = 1;
                }
                pthread_mutex_unlock(&g_v4l2_channel_mutex);

                if (!adopt) {
                    bridge_unregister_provider(ch);
                    bridge_channel_release(ch);
                    if (rerun_or_stop) {
                        continue;
                    }
                }
            } else {
                reg_ok = 0;
            }
        }

        if (!reg_ok) {
            int should_prune = 0;
            int loop_again = 0;
            pthread_mutex_lock(&g_v4l2_channel_mutex);
            if (g_recovery_state == V4L2_REC_RUNNING) {
                should_prune = 1;
            } else if (g_recovery_state == V4L2_REC_RERUN) {
                loop_again = 1;
            }
            pthread_mutex_unlock(&g_v4l2_channel_mutex);

            if (loop_again) {
                continue;
            }
            if (!should_prune) {
                return NULL;
            }

            LOGE("V4L2 provider re-registration failed; pruning orphaned grace nodes");
            bridge_prune_stale_nodes(SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID);

            pthread_mutex_lock(&g_v4l2_channel_mutex);
            if (g_recovery_state == V4L2_REC_RERUN) {
                pthread_mutex_unlock(&g_v4l2_channel_mutex);
                continue;
            }
            if (g_recovery_state == V4L2_REC_RUNNING) {
                g_recovery_state = V4L2_REC_IDLE;
            }
            pthread_mutex_unlock(&g_v4l2_channel_mutex);
            return NULL;
        }

        JavaVM *jvm = g_v4l2_jvm;
        jobject bridge_obj = NULL;
        jmethodID on_connected_mid = NULL;
        int proceed_probe = 0;

        pthread_mutex_lock(&g_v4l2_channel_mutex);
        if (g_recovery_state == V4L2_REC_RUNNING && g_v4l2_channel != NULL) {
            bridge_obj = g_v4l2_bridge_obj;
            on_connected_mid = method_onBridgeConnected;
            proceed_probe = 1;
        }
        pthread_mutex_unlock(&g_v4l2_channel_mutex);

        if (proceed_probe && jvm && bridge_obj && on_connected_mid) {
            JNIEnv *env = NULL;
            int attached = 0;
            jint res = (*jvm)->GetEnv(jvm, (void **)&env, JNI_VERSION_1_6);
            if (res == JNI_EDETACHED) {
                if ((*jvm)->AttachCurrentThread(jvm, &env, NULL) == 0) {
                    attached = 1;
                }
            }
            if (env) {
                (*env)->CallVoidMethod(env, bridge_obj, on_connected_mid);
                if ((*env)->ExceptionCheck(env)) {
                    (*env)->ExceptionClear(env);
                }
            }
            if (attached) {
                (*jvm)->DetachCurrentThread(jvm);
            }
        }

        pthread_mutex_lock(&g_v4l2_channel_mutex);
        if (g_recovery_state == V4L2_REC_RERUN) {
            pthread_mutex_unlock(&g_v4l2_channel_mutex);
            continue;
        }
        if (g_recovery_state == V4L2_REC_RUNNING) {
            g_recovery_state = V4L2_REC_IDLE;
        }
        pthread_mutex_unlock(&g_v4l2_channel_mutex);
        return NULL;
    }
}

static void v4l2_provider_on_reset(BridgeProviderChannel *channel, int32_t reason_status) {
    LOGI("V4L2 provider channel reset (status=%d)", reason_status);

    BridgeProviderChannel *to_release = NULL;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    if (g_v4l2_channel == channel) {
        to_release = g_v4l2_channel;
        g_v4l2_channel = NULL;
    }
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (to_release) {
        bridge_channel_release(to_release);
    }

    v4l2_stop_all_node_workers();

    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        V4l2NodeContext *node = v4l2_get_node_by_slot(i);
        if (node && node->in_use && node->registered && node->node_index >= 0) {
            v4l2_jni_notify_signal(node, 3);
        }
    }

    v4l2_cleanup();

    for (int i = 0; i < MAX_V4L2_NODES; i++) {
        V4l2NodeContext *node = v4l2_get_node_by_slot(i);
        if (node && node->in_use && node->registered && node->node_index >= 0) {
            v4l2_bind_node_index(i, -1);
        }
    }

    pthread_t stale_tid;
    int need_join = 0;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    if (g_recovery_state == V4L2_REC_RUNNING || g_recovery_state == V4L2_REC_RERUN) {
        g_recovery_state = V4L2_REC_RERUN;
        pthread_mutex_unlock(&g_v4l2_channel_mutex);
        return;
    }
    if (g_recovery_state == V4L2_REC_SHUTDOWN) {
        pthread_mutex_unlock(&g_v4l2_channel_mutex);
        return;
    }
    if (g_recovery_joinable) {
        stale_tid = g_recovery_tid;
        g_recovery_joinable = 0;
        need_join = 1;
    }
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (need_join) {
        pthread_join(stale_tid, NULL);
    }

    pthread_mutex_lock(&g_v4l2_channel_mutex);
    if (g_recovery_state == V4L2_REC_IDLE && !g_recovery_joinable) {
        g_recovery_state = V4L2_REC_RUNNING;
        if (pthread_create(&g_recovery_tid, NULL, v4l2_recovery_thread_func, NULL) == 0) {
            g_recovery_joinable = 1;
        } else {
            g_recovery_state = V4L2_REC_IDLE;
            LOGE("Failed to spawn V4L2 recovery thread");
        }
    } else if (g_recovery_state == V4L2_REC_RUNNING) {
        g_recovery_state = V4L2_REC_RERUN;
    }
    pthread_mutex_unlock(&g_v4l2_channel_mutex);
}

static void v4l2_provider_cleanup(BridgeProviderChannel *channel) {
    BridgeProviderChannel *to_release = NULL;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    if (g_v4l2_channel == channel) {
        to_release = g_v4l2_channel;
        g_v4l2_channel = NULL;
    }
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (to_release) {
        bridge_channel_release(to_release);
    }
}

static const BridgeProviderOps kV4l2ProviderOps = {
    .subsystem_id = SUBSYSTEM_ID_V4L2,
    .name         = "v4l2-camera",
    .dispatch     = v4l2_provider_dispatch,
    .on_reset     = v4l2_provider_on_reset,
    .cleanup      = v4l2_provider_cleanup,
};

static int register_node_with_broker(V4l2NodeContext *node) {
    if (!node || !node->in_use) return -EINVAL;

    IpcV4l2NodeMeta meta = {
        .device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_EXT_PIX_FORMAT | V4L2_CAP_STREAMING
    };

    int assigned_idx = -1;
    int rc = bridge_register_node(SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID,
                                  node->profile.name, node->profile.bus_info,
                                  &meta, sizeof(meta), &assigned_idx);
    if (rc < 0 || assigned_idx < 0) {
        LOGE("Failed to register V4L2 node '%s' with Broker: rc=%d", node->profile.name, rc);
        return (rc < 0) ? rc : -EIO;
    }

    v4l2_bind_node_index(node->camera_slot, assigned_idx);
    LOGI("Registered V4L2 camera slot %d ('%s') as /dev/video%d",
         node->camera_slot, node->profile.name, assigned_idx);
    return assigned_idx;
}

int v4l2_jni_notify_stream_on(V4l2NodeContext *node) {
    if (!node || !g_v4l2_jvm || !g_v4l2_bridge_obj || method_onStreamOn == NULL) {
        return -ENODEV;
    }

    JNIEnv *env = NULL;
    int attached = 0;
    jint res = (*g_v4l2_jvm)->GetEnv(g_v4l2_jvm, (void **)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_v4l2_jvm)->AttachCurrentThread(g_v4l2_jvm, &env, NULL) == 0) {
            attached = 1;
        }
    }
    if (!env) return -EIO;

    pthread_mutex_lock(&node->mutex);
    jint node_idx = (jint)node->node_index;
    jint sw = (jint)v4l2_get_sensor_width(node);
    jint sh = (jint)v4l2_get_sensor_height(node);
    jint fps = (jint)v4l2_get_fps(node);
    jint afmt = (jint)v4l2_get_android_format(node);
    pthread_mutex_unlock(&node->mutex);

    jint rc = (*env)->CallIntMethod(env, g_v4l2_bridge_obj, method_onStreamOn,
                                    node_idx, sw, sh, fps, afmt);

    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        rc = -EIO;
    }
    if (attached) {
        (*g_v4l2_jvm)->DetachCurrentThread(g_v4l2_jvm);
    }
    return (int)rc;
}

void v4l2_jni_notify_signal(V4l2NodeContext *node, int signal) {
    if (!node || !g_v4l2_jvm || !g_v4l2_bridge_obj) return;

    JNIEnv *env = NULL;
    int attached = 0;
    jint res = (*g_v4l2_jvm)->GetEnv(g_v4l2_jvm, (void **)&env, JNI_VERSION_1_6);
    if (res == JNI_EDETACHED) {
        if ((*g_v4l2_jvm)->AttachCurrentThread(g_v4l2_jvm, &env, NULL) == 0) {
            attached = 1;
        }
    }
    if (!env) return;

    jint node_idx = (jint)node->node_index;

    if (signal == 2 && method_onStreamOff != NULL) {
        (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onStreamOff, node_idx);
    } else if (signal == 3 && method_onDisconnect != NULL) {
        (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onDisconnect, node_idx);
    } else if (signal == 4 && method_onSetControl != NULL) {
        pthread_mutex_lock(&node->mutex);
        jint cid = (jint)node->last_ctrl_id;
        jint cval = (jint)node->last_ctrl_val;
        pthread_mutex_unlock(&node->mutex);

        (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onSetControl,
                               node_idx, cid, cval);
    }

    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    if (attached) {
        (*g_v4l2_jvm)->DetachCurrentThread(g_v4l2_jvm);
    }
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativeClearCameras(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    v4l2_clear_cameras();
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativePruneStaleNodes(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    int has_channel = 0;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    has_channel = (g_v4l2_channel != NULL && g_v4l2_channel->active);
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (!has_channel) {
        return;
    }
    bridge_prune_stale_nodes(SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID);
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativeOnCameraStopped(
        JNIEnv *env, jobject thiz, jint node_index) {
    (void)env;
    (void)thiz;
    v4l2_abort_streaming(v4l2_find_node_by_index((int)node_index));
}

JNIEXPORT jint JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativeAddCamera(
        JNIEnv *env, jobject thiz, jint index, jstring deviceName, jstring cameraId,
        jintArray formats, jintArray resFormats, jintArray resWs, jintArray resHs, jintArray resFps,
        jintArray aeFps,
        jint cfa, jboolean hasFocus, jfloat minFocus, jboolean hasExposure,
        jlong minExposure, jlong maxExposure, jint orientation, jint hflip) {
    (void)thiz;

    const char *nameStr = (*env)->GetStringUTFChars(env, deviceName, 0);
    const char *idStr = (*env)->GetStringUTFChars(env, cameraId, 0);

    jsize fmtLen = (*env)->GetArrayLength(env, formats);
    jint *fmtBody = (*env)->GetIntArrayElements(env, formats, 0);

    jsize resLen = (*env)->GetArrayLength(env, resWs);
    jint *rf = (*env)->GetIntArrayElements(env, resFormats, 0);
    jint *rw = (*env)->GetIntArrayElements(env, resWs, 0);
    jint *rh = (*env)->GetIntArrayElements(env, resHs, 0);
    jint *rr = (*env)->GetIntArrayElements(env, resFps, 0);

    jsize aeFpsLen = (*env)->GetArrayLength(env, aeFps);
    jint *aeBody = (*env)->GetIntArrayElements(env, aeFps, 0);

    int rc = v4l2_add_camera((int)index, nameStr, idStr,
                             (int*)fmtBody, (int)fmtLen,
                             (int*)rf, (int*)rw, (int*)rh, (int*)rr, (int)resLen,
                             (int*)aeBody, (int)aeFpsLen,
                             (int)cfa, (int)hasFocus, (float)minFocus, (int)hasExposure,
                             (long)minExposure, (long)maxExposure, (int)orientation, (int)hflip);

    (*env)->ReleaseIntArrayElements(env, formats, fmtBody, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, resFormats, rf, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, resWs, rw, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, resHs, rh, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, resFps, rr, JNI_ABORT);
    (*env)->ReleaseIntArrayElements(env, aeFps, aeBody, JNI_ABORT);
    (*env)->ReleaseStringUTFChars(env, deviceName, nameStr);
    (*env)->ReleaseStringUTFChars(env, cameraId, idStr);

    if (rc < 0) return -1;

    int has_channel = 0;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    has_channel = (g_v4l2_channel != NULL && g_v4l2_channel->active);
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (!has_channel) {
        return -1;
    }

    V4l2NodeContext *node = v4l2_get_node_by_slot((int)index);
    return (jint)register_node_with_broker(node);
}

void v4l2_jni_init(JNIEnv *env, jobject thiz) {
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    g_recovery_state = V4L2_REC_IDLE;
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    (*env)->GetJavaVM(env, &g_v4l2_jvm);

    if (g_v4l2_bridge_obj != NULL) {
        (*env)->DeleteGlobalRef(env, g_v4l2_bridge_obj);
        g_v4l2_bridge_obj = NULL;
    }

    jclass nativeBridgeClazz = (*env)->GetObjectClass(env, thiz);
    jmethodID getBridgeMid = (*env)->GetMethodID(env, nativeBridgeClazz, "getBridge", "(Ljava/lang/String;)Ljava/lang/Object;");
    jstring subName = (*env)->NewStringUTF(env, "v4l2");
    jobject v4l2BridgeLocal = (*env)->CallObjectMethod(env, thiz, getBridgeMid, subName);
    (*env)->DeleteLocalRef(env, subName);
    (*env)->DeleteLocalRef(env, nativeBridgeClazz);

    if (v4l2BridgeLocal != NULL) {
        g_v4l2_bridge_obj = (*env)->NewGlobalRef(env, v4l2BridgeLocal);
        jclass v4l2Clazz = (*env)->GetObjectClass(env, v4l2BridgeLocal);
        method_onStreamOn = (*env)->GetMethodID(env, v4l2Clazz, "onStreamOn", "(IIIII)I");
        method_onStreamOff = (*env)->GetMethodID(env, v4l2Clazz, "onStreamOff", "(I)V");
        method_onDisconnect = (*env)->GetMethodID(env, v4l2Clazz, "onDisconnect", "(I)V");
        method_onSetControl = (*env)->GetMethodID(env, v4l2Clazz, "onSetControl", "(III)V");
        method_onBridgeConnected = (*env)->GetMethodID(env, v4l2Clazz, "onBridgeConnected", "()V");
        (*env)->DeleteLocalRef(env, v4l2Clazz);
        (*env)->DeleteLocalRef(env, v4l2BridgeLocal);
    }

    BridgeProviderChannel *ch = bridge_register_provider(
        SUBSYSTEM_ID_V4L2, V4L2_CAMERA_PROVIDER_ID, "v4l2-camera", &kV4l2ProviderOps, NULL);

    BridgeProviderChannel *prev = NULL;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    prev = g_v4l2_channel;
    g_v4l2_channel = ch;
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (prev != NULL) {
        bridge_channel_release(prev);
    }

    if (ch != NULL) {
        for (int i = 0; i < MAX_V4L2_NODES; i++) {
            V4l2NodeContext *node = v4l2_get_node_by_slot(i);
            if (node && node->in_use && !node->registered) {
                register_node_with_broker(node);
            }
        }
    }
}

void v4l2_jni_cleanup(JNIEnv *env, jobject thiz) {
    (void)thiz;

    pthread_t recovery_tid;
    int join_recovery = 0;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    g_recovery_state = V4L2_REC_SHUTDOWN;
    if (g_recovery_joinable) {
        recovery_tid = g_recovery_tid;
        g_recovery_joinable = 0;
        join_recovery = 1;
    }
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (join_recovery) {
        pthread_join(recovery_tid, NULL);
    }

    v4l2_stop_all_node_workers();

    BridgeProviderChannel *ch = NULL;
    pthread_mutex_lock(&g_v4l2_channel_mutex);
    ch = g_v4l2_channel;
    g_v4l2_channel = NULL;
    pthread_mutex_unlock(&g_v4l2_channel_mutex);

    if (ch != NULL) {
        bridge_unregister_provider(ch);
        bridge_channel_release(ch);
    }

    if (g_v4l2_bridge_obj != NULL && method_onDisconnect != NULL) {
        for (int i = 0; i < MAX_V4L2_NODES; i++) {
            V4l2NodeContext *node = v4l2_get_node_by_slot(i);
            if (node && node->in_use && node->registered && node->node_index >= 0) {
                (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onDisconnect, (jint)node->node_index);
                if ((*env)->ExceptionCheck(env)) {
                    (*env)->ExceptionClear(env);
                }
            }
        }
    }

    v4l2_cleanup();
    v4l2_clear_cameras();

    if (g_v4l2_bridge_obj != NULL) {
        (*env)->DeleteGlobalRef(env, g_v4l2_bridge_obj);
        g_v4l2_bridge_obj = NULL;
    }
    method_onStreamOn = NULL;
    method_onStreamOff = NULL;
    method_onDisconnect = NULL;
    method_onSetControl = NULL;
    method_onBridgeConnected = NULL;
}

static const BridgeSubsystemOps kV4l2BridgeOps = {
    .name    = "v4l2",
    .init    = v4l2_jni_init,
    .cleanup = v4l2_jni_cleanup,
};

__attribute__((constructor)) static void v4l2_bridge_register(void) {
    bridge_register_subsystem(&kV4l2BridgeOps);
}
