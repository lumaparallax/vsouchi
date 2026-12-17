/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi.v4l2;

import android.view.Surface;

public class V4l2Bridge {
    public native void nativeClearCameras();
    public native int nativeAddCamera(int index, String deviceName, String cameraId,
                                      int[] formats, int[] resFormats, int[] resWs, int[] resHs, int[] resFps,
                                      int[] aeFps,
                                      int cfa, boolean hasFocus, float minFocus, boolean hasExposure,
                                      long minExposure, long maxExposure, int orientation, int hflip);

    public native Surface nativeCreateImageReader(int nodeIndex, int width, int height, int format, int maxImages);
    public native void nativeDestroyImageReader(int nodeIndex);

    private CameraEngine cameraEngine;

    public void setCameraEngine(CameraEngine engine) {
        this.cameraEngine = engine;
    }

    public void onSetControl(int nodeIndex, int controlId, int value) {
        if (cameraEngine != null) {
            cameraEngine.applyControl(nodeIndex, controlId, value);
        }
    }

    public void onStreamOn(int nodeIndex, int width, int height, int fps, int format) {
        if (cameraEngine != null) {
            cameraEngine.start(nodeIndex, width, height, fps, format);
        }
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
