/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

// Handles V4L2 JNI camera registration and callback dispatch hooks.
#define _GNU_SOURCE
#include <jni.h>
#include <string.h>
#include <stdlib.h>
#include <android/log.h>
#include "vsouchi_ipc.h"
#include "bridge/internal.h"
#include "bridge/v4l2/internal.h"
#include "bridge/v4l2/v4l2.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "vSouchi:BridgeJNI", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "vSouchi:BridgeJNI", __VA_ARGS__)

char g_device_name[32] = "vSouchi Virtual Camera";
char g_bus_info[32] = "platform:vsouchi-cam0";

int g_has_focus = 0;
float g_min_focus_dist = 0.0f;
int g_has_exposure = 0;
long g_min_exposure = 0;
long g_max_exposure = 0;

int g_sensor_orientation = 0;
int g_sensor_hflip = 0;
int g_sensor_vflip = 0;

int g_current_focus_auto = 1;
int g_current_focus_abs = 0;
int g_current_exposure_auto = 0;
int g_current_exposure_abs = 156;

int g_last_ctrl_id = 0;
int g_last_ctrl_val = 0;

static jobject g_v4l2_bridge_obj = NULL;
static jmethodID method_onStreamOn = NULL;
static jmethodID method_onStreamOff = NULL;
static jmethodID method_onDisconnect = NULL;
static jmethodID method_onSetControl = NULL;
static jmethodID method_onSelectInput = NULL;

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativeClearCameras(JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    v4l2_clear_cameras();
}

JNIEXPORT void JNICALL Java_io_github_lumaparallax_vsouchi_v4l2_V4l2Bridge_nativeAddCamera(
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

    v4l2_add_camera((int)index, nameStr, idStr,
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
}

void v4l2_jni_init(JNIEnv *env, jobject thiz) {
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
        method_onStreamOn = (*env)->GetMethodID(env, v4l2Clazz, "onStreamOn", "(IIII)V");
        method_onStreamOff = (*env)->GetMethodID(env, v4l2Clazz, "onStreamOff", "()V");
        method_onDisconnect = (*env)->GetMethodID(env, v4l2Clazz, "onDisconnect", "()V");
        method_onSetControl = (*env)->GetMethodID(env, v4l2Clazz, "onSetControl", "(II)V");
        method_onSelectInput = (*env)->GetMethodID(env, v4l2Clazz, "onSelectInput", "(I)V");
        (*env)->DeleteLocalRef(env, v4l2Clazz);
        (*env)->DeleteLocalRef(env, v4l2BridgeLocal);
    }

    v4l2_start_worker();
}

void v4l2_jni_cleanup(JNIEnv *env, jobject thiz) {
    (void)thiz;
    if (g_v4l2_bridge_obj != NULL && method_onStreamOff != NULL) {
        (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onStreamOff);
    }
    v4l2_stop_worker();
    v4l2_cleanup();

    if (g_v4l2_bridge_obj != NULL) {
        (*env)->DeleteGlobalRef(env, g_v4l2_bridge_obj);
        g_v4l2_bridge_obj = NULL;
    }
    method_onStreamOn = NULL;
    method_onStreamOff = NULL;
    method_onDisconnect = NULL;
    method_onSetControl = NULL;
    method_onSelectInput = NULL;
}

int v4l2_jni_dispatch(JNIEnv *env, jobject thiz, int socket_fd, uint32_t client_fd, uint32_t cmd, uint32_t kernel_version) {
    int signal = v4l2_handle_command(socket_fd, client_fd, cmd, g_device_name, kernel_version);
    if (signal < 0) {
        v4l2_jni_cleanup(env, thiz);
        return -1;
    }

    if (g_v4l2_bridge_obj != NULL) {
        if (signal == 1) {
            (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onStreamOn,
                                   v4l2_get_sensor_width(), v4l2_get_sensor_height(),
                                   v4l2_get_fps(), v4l2_get_android_format());
        } else if (signal == 2) {
            (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onStreamOff);
        } else if (signal == 3) {
            (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onDisconnect);
        } else if (signal == 4) {
            (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onSetControl, g_last_ctrl_id, g_last_ctrl_val);
        } else if (signal == 5) {
            (*env)->CallVoidMethod(env, g_v4l2_bridge_obj, method_onSelectInput, g_active_camera_idx);
        }
    }

    return 0;
}

static const BridgeSubsystemOps kV4l2BridgeOps = {
    .name = "v4l2",
    .init = v4l2_jni_init,
    .dispatch = v4l2_jni_dispatch,
    .cleanup = v4l2_jni_cleanup,
};

__attribute__((constructor)) static void v4l2_bridge_register(void) {
    bridge_register_subsystem(&kV4l2BridgeOps);
}
