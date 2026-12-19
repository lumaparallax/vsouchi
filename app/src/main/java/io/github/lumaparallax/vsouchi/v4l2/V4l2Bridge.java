/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi.v4l2;

import android.content.Context;
import android.view.Surface;
import androidx.annotation.Keep;
import io.github.lumaparallax.vsouchi.SubsystemBridge;

@Keep
public class V4l2Bridge implements SubsystemBridge {
    public native void nativeClearCameras();
    public native int nativeAddCamera(int index, String deviceName, String cameraId,
                                      int[] formats, int[] resFormats, int[] resWs, int[] resHs, int[] resFps,
                                      int[] aeFps,
                                      int cfa, boolean hasFocus, float minFocus, boolean hasExposure,
                                      long minExposure, long maxExposure, int orientation, int hflip);

    public native Surface nativeCreateImageReader(int nodeIndex, int width, int height, int format, int maxImages);
    public native void nativeDestroyImageReader(int nodeIndex);
    public native void nativePruneStaleNodes();

    private CameraEngine cameraEngine;
    private CameraHardwareManager hardwareManager;

    @Keep
    public V4l2Bridge(Context context) {
        this.cameraEngine = new CameraEngine(context, this);
        this.hardwareManager = new CameraHardwareManager(context, this, this.cameraEngine);
    }

    @Override
    public String getSubsystemName() {
        return "v4l2";
    }

    @Override
    public void onBridgeConnected() {
        if (hardwareManager != null) {
            hardwareManager.probeAndPushCapabilities();
        }
    }

    @Override
    public void onBridgeDisconnected() {
        if (cameraEngine != null) {
            cameraEngine.destroyAll();
        }
    }

    @Override
    public void onDestroy() {
        if (cameraEngine != null) {
            cameraEngine.destroyAll();
        }
    }

    public void setCameraEngine(CameraEngine engine) {
        this.cameraEngine = engine;
    }

    public void setForceConcurrentOverride(boolean override) {
        if (cameraEngine != null) {
            cameraEngine.setForceConcurrentOverride(override);
        }
    }

    public boolean isForceConcurrentOverride() {
        return cameraEngine != null && cameraEngine.isForceConcurrentOverride();
    }

    public void onSetControl(int nodeIndex, int controlId, int value) {
        if (cameraEngine != null) {
            cameraEngine.applyControl(nodeIndex, controlId, value);
        }
    }

    public int onStreamOn(int nodeIndex, int width, int height, int fps, int format) {
        if (cameraEngine != null) {
            return cameraEngine.start(nodeIndex, width, height, fps, format);
        }
        return -19;
    }

    public void onStreamOff(int nodeIndex) {
        if (cameraEngine != null) {
            cameraEngine.stopStream(nodeIndex);
        }
    }

    public void onDisconnect(int nodeIndex) {
        if (cameraEngine != null) {
            cameraEngine.destroy(nodeIndex);
        }
    }
}
