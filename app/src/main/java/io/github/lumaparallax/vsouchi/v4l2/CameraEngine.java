/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi.v4l2;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.*;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Range;
import android.view.Surface;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import io.github.lumaparallax.vsouchi.Logger;

public class CameraEngine {
    private static final String TAG = "vSouchi:Camera";
    private static final int ERR_EBUSY = -16;
    private static final int ERR_EIO = -5;

    private final Context context;
    private final V4l2Bridge bridge;
    private final Map<Integer, CameraSessionSlot> slots = new HashMap<>();
    private Set<Set<String>> concurrentCameraSets = Collections.emptySet();
    private volatile boolean forceConcurrentOverride = Boolean.getBoolean("vsouchi.v4l2.force_parallel");

    private static final class CameraSessionSlot {
        final int nodeIndex;
        final String cameraId;
        final CaptureSessionController sessionController;

        CameraDevice cameraDevice;
        CameraCaptureSession captureSession;
        Surface activeSurface;

        HandlerThread backgroundThread;
        Handler backgroundHandler;

        volatile boolean isStreaming = false;
        volatile boolean isStarting = false;
        volatile boolean isCameraBooting = false;
        int activeWidth = 0;
        int activeHeight = 0;
        int activeFps = 30;
        int activeFormat = ImageFormat.YUV_420_888;

        CameraSessionSlot(int nodeIndex, String cameraId) {
            this.nodeIndex = nodeIndex;
            this.cameraId = cameraId;
            this.sessionController = new CaptureSessionController();
        }
    }

    public CameraEngine(Context context, V4l2Bridge bridge) {
        this.context = context;
        this.bridge = bridge;
    }

    private CameraSessionSlot getSlot(int nodeIndex) {
        synchronized (slots) {
            return slots.get(nodeIndex);
        }
    }

    public void registerCameraNode(int nodeIndex, String cameraId, float maxFocusDiopters) {
        CameraSessionSlot newSlot = new CameraSessionSlot(nodeIndex, cameraId);
        if (maxFocusDiopters > 0.0f) {
            newSlot.sessionController.setMaxFocusDiopters(maxFocusDiopters);
        }

        CameraSessionSlot previous;
        synchronized (slots) {
            previous = slots.put(nodeIndex, newSlot);
        }
        if (previous != null) {
            destroySlot(previous);
        }
    }

    public void clearNodes() {
        List<CameraSessionSlot> snapshot;
        synchronized (slots) {
            snapshot = new ArrayList<>(slots.values());
            slots.clear();
        }
        for (CameraSessionSlot slot : snapshot) {
            destroySlot(slot);
        }
    }

    public void setConcurrentCameraSets(Set<Set<String>> sets) {
        Set<Set<String>> copy = new HashSet<>();
        if (sets != null) {
            for (Set<String> group : sets) {
                if (group != null && !group.isEmpty()) {
                    copy.add(Collections.unmodifiableSet(new HashSet<>(group)));
                }
            }
        }
        synchronized (slots) {
            this.concurrentCameraSets = Collections.unmodifiableSet(copy);
        }
    }

    public void setForceConcurrentOverride(boolean override) {
        this.forceConcurrentOverride = override;
    }

    public boolean isForceConcurrentOverride() {
        return this.forceConcurrentOverride;
    }

    private boolean isConcurrentAllowedLocked(int requestedNodeIndex, String requestedCameraId) {
        Set<String> requiredIds = new HashSet<>();
        requiredIds.add(requestedCameraId);

        for (CameraSessionSlot other : slots.values()) {
            if (other.nodeIndex == requestedNodeIndex) {
                continue;
            }
            if (other.isStreaming || other.isStarting || other.isCameraBooting) {
                requiredIds.add(other.cameraId);
            }
        }

        if (requiredIds.size() <= 1) {
            return true;
        }

        if (forceConcurrentOverride) {
            return true;
        }

        for (Set<String> group : concurrentCameraSets) {
            if (group.containsAll(requiredIds)) {
                return true;
            }
        }
        return false;
    }

    @SuppressLint("MissingPermission")
    public int start(int nodeIndex, int width, int height, int fps, int format) {
        boolean weReservedBoot = false;
        boolean weReservedStart = false;
        boolean openCameraDispatched = false;
        CameraSessionSlot slot;

        synchronized (slots) {
            slot = slots.get(nodeIndex);
            if (slot == null) {
                Logger.e(TAG, "start() called for unregistered nodeIndex=" + nodeIndex);
                return ERR_EIO;
            }

            synchronized (slot) {
                if (slot.isStreaming &&
                    width == slot.activeWidth &&
                    height == slot.activeHeight &&
                    fps == slot.activeFps &&
                    format == slot.activeFormat) {
                    return 0;
                }

                if (!slot.isStreaming || (slot.cameraDevice == null && !slot.isCameraBooting)) {
                    if (!isConcurrentAllowedLocked(nodeIndex, slot.cameraId)) {
                        Logger.e(TAG, "Blocked concurrent camera start for node " + nodeIndex +
                                " (camera " + slot.cameraId + "): unsupported combination");
                        return ERR_EBUSY;
                    }
                    if (slot.cameraDevice == null && !slot.isCameraBooting) {
                        slot.isCameraBooting = true;
                        weReservedBoot = true;
                    }
                }
                slot.isStarting = true;
                weReservedStart = true;
            }
        }

        try {
            if (getSlot(nodeIndex) != slot) {
                return ERR_EIO;
            }

            synchronized (slot) {
                if (weReservedBoot && !slot.isCameraBooting) {
                    return ERR_EIO;
                }

                if (slot.isStreaming &&
                    width == slot.activeWidth &&
                    height == slot.activeHeight &&
                    fps == slot.activeFps &&
                    format == slot.activeFormat) {
                    return 0;
                }
                slot.isStreaming = false;

                if (slot.backgroundThread == null) {
                    slot.backgroundThread = new HandlerThread("CameraThread-" + nodeIndex);
                    slot.backgroundThread.start();
                    slot.backgroundHandler = new Handler(slot.backgroundThread.getLooper());
                }

                boolean needsNewReader = (slot.activeSurface == null ||
                        width != slot.activeWidth ||
                        height != slot.activeHeight ||
                        format != slot.activeFormat);

                int template = (format == ImageFormat.RAW_SENSOR)
                        ? CameraDevice.TEMPLATE_STILL_CAPTURE
                        : CameraDevice.TEMPLATE_RECORD;
                slot.sessionController.setTemplateType(template);

                if (needsNewReader) {
                    bridge.nativeDestroyImageReader(nodeIndex);
                    slot.activeSurface = bridge.nativeCreateImageReader(nodeIndex, width, height, format, 4);

                    if (slot.activeSurface == null) {
                        Logger.e(TAG, "FATAL: C-Bridge failed to allocate NDK ImageReader for node " + nodeIndex);
                        return ERR_EIO;
                    }

                    slot.activeWidth = width;
                    slot.activeHeight = height;
                    slot.activeFps = fps;
                    slot.activeFormat = format;

                    if (slot.cameraDevice != null) {
                        if (slot.captureSession != null) {
                            try {
                                slot.captureSession.stopRepeating();
                                slot.captureSession.abortCaptures();
                                slot.captureSession.close();
                            } catch (Exception ignored) {}
                            slot.captureSession = null;
                        }
                        createSession(slot);
                    }
                } else if (slot.cameraDevice != null && slot.captureSession != null) {
                    slot.activeFps = fps;
                    slot.sessionController.updateRepeatingRequest(
                            slot.cameraDevice, slot.activeSurface, slot.activeFps,
                            slot.captureSession, slot.backgroundHandler);
                }

                if (slot.cameraDevice == null && (weReservedBoot || !slot.isCameraBooting)) {
                    slot.isCameraBooting = true;
                    try {
                        CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
                        if (manager == null) {
                            slot.isCameraBooting = false;
                            return ERR_EIO;
                        }

                        try {
                            CameraCharacteristics chars = manager.getCameraCharacteristics(slot.cameraId);
                            Float minFocus = chars.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                            if (minFocus != null && minFocus > 0.0f) {
                                slot.sessionController.setMaxFocusDiopters(minFocus);
                            }
                            Range<Integer>[] ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
                            slot.sessionController.setAvailableFpsRanges(ranges);
                        } catch (Exception ignored) {}

                        manager.openCamera(slot.cameraId, new CameraDevice.StateCallback() {
                            @Override
                            public void onOpened(CameraDevice camera) {
                                synchronized (slot) {
                                    slot.isCameraBooting = false;
                                    if (!slot.isStreaming) {
                                        camera.close();
                                        return;
                                    }
                                    slot.cameraDevice = camera;
                                    createSession(slot);
                                }
                            }

                            @Override
                            public void onDisconnected(CameraDevice c) {
                                synchronized (slot) {
                                    slot.isCameraBooting = false;
                                    slot.isStreaming = false;
                                    c.close();
                                    if (slot.cameraDevice == c) {
                                        slot.cameraDevice = null;
                                    }
                                    slot.captureSession = null;
                                }
                            }

                            @Override
                            public void onError(CameraDevice c, int e) {
                                synchronized (slot) {
                                    slot.isCameraBooting = false;
                                    slot.isStreaming = false;
                                    c.close();
                                    if (slot.cameraDevice == c) {
                                        slot.cameraDevice = null;
                                    }
                                    slot.captureSession = null;
                                }
                            }
                        }, slot.backgroundHandler);
                        openCameraDispatched = true;
                    } catch (Exception e) {
                        slot.isCameraBooting = false;
                        Logger.e(TAG, "Failed to open camera " + slot.cameraId + " for node " + nodeIndex, e);
                        return ERR_EIO;
                    }
                } else if (weReservedBoot && slot.cameraDevice != null) {
                    slot.isCameraBooting = false;
                }

                slot.isStreaming = true;
                return 0;
            }
        } finally {
            if (weReservedStart || (weReservedBoot && !openCameraDispatched)) {
                synchronized (slot) {
                    if (weReservedStart) {
                        slot.isStarting = false;
                    }
                    if (weReservedBoot && !openCameraDispatched) {
                        slot.isCameraBooting = false;
                    }
                }
            }
        }
    }

    private void createSession(CameraSessionSlot slot) {
        if (slot.activeSurface == null || slot.cameraDevice == null) return;

        try {
            slot.cameraDevice.createCaptureSession(Arrays.asList(slot.activeSurface), new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession session) {
                    synchronized (slot) {
                        /* Do not start repeating requests if stream was stopped during session creation */
                        if (!slot.isStreaming || slot.cameraDevice == null) {
                            session.close();
                            return;
                        }
                        slot.captureSession = session;
                        slot.sessionController.updateRepeatingRequest(
                                slot.cameraDevice, slot.activeSurface, slot.activeFps,
                                slot.captureSession, slot.backgroundHandler);
                    }
                }

                @Override
                public void onConfigureFailed(CameraCaptureSession s) {
                    Logger.e(TAG, "Hardware REJECTED capture session for node " + slot.nodeIndex + " (camera " + slot.cameraId + ")");
                }
            }, slot.backgroundHandler);
        } catch (Exception e) {
            Logger.e(TAG, "Session creation failed for node " + slot.nodeIndex, e);
        }
    }

    public void applyControl(int nodeIndex, int controlId, int value) {
        CameraSessionSlot slot = getSlot(nodeIndex);
        if (slot == null) return;

        synchronized (slot) {
            if (slot.isStreaming) {
                slot.sessionController.applyControl(
                        controlId, value, slot.cameraDevice, slot.activeSurface,
                        slot.activeFps, slot.captureSession, slot.backgroundHandler);
            } else {
                slot.sessionController.applyControl(
                        controlId, value, null, null, slot.activeFps, null, null);
            }
        }
    }

    public void stopStream(int nodeIndex) {
        CameraSessionSlot slot = getSlot(nodeIndex);
        if (slot == null) return;

        synchronized (slot) {
            slot.isStreaming = false;
            if (slot.captureSession != null) {
                try {
                    slot.captureSession.stopRepeating();
                    slot.captureSession.abortCaptures();
                } catch (Exception ignored) {}
            }
        }
    }

    public void destroy(int nodeIndex) {
        CameraSessionSlot slot = getSlot(nodeIndex);
        if (slot != null) {
            destroySlot(slot);
        }
    }

    public void destroyAll() {
        clearNodes();
    }

    private void destroySlot(CameraSessionSlot slot) {
        HandlerThread threadToStop;
        synchronized (slot) {
            slot.isStreaming = false;
            slot.isStarting = false;

            if (slot.captureSession != null) {
                try { slot.captureSession.stopRepeating(); slot.captureSession.abortCaptures(); } catch (Exception ignored) {}
                try { slot.captureSession.close(); } catch (Exception ignored) {}
                slot.captureSession = null;
            }

            if (slot.cameraDevice != null) {
                slot.cameraDevice.close();
                slot.cameraDevice = null;
            }

            bridge.nativeDestroyImageReader(slot.nodeIndex);
            slot.activeSurface = null;

            threadToStop = slot.backgroundThread;
            slot.backgroundThread = null;
            slot.backgroundHandler = null;

            slot.activeWidth = 0;
            slot.activeHeight = 0;
            slot.isCameraBooting = false;
        }

        if (threadToStop != null) {
            threadToStop.quitSafely();
            try { threadToStop.join(500); } catch (Exception ignored) {}
        }
    }
}
