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

    private enum SlotState {
        IDLE,
        STARTING,
        OPENING,
        STREAMING,
        WARM_IDLE
    }

    private static final class CameraSessionSlot {
        final int nodeIndex;
        final String cameraId;
        final CaptureSessionController sessionController;

        CameraDevice cameraDevice;
        CameraCaptureSession captureSession;
        Surface activeSurface;

        HandlerThread backgroundThread;
        Handler backgroundHandler;

        volatile SlotState state = SlotState.IDLE;
        int deviceGen = 0;
        int sessionGen = 0;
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
            SlotState st = other.state;
            if (st == SlotState.STARTING || st == SlotState.OPENING || st == SlotState.STREAMING) {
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
        CameraSessionSlot slot;
        SlotState prevState;

        synchronized (slots) {
            slot = slots.get(nodeIndex);
            if (slot == null) {
                Logger.e(TAG, "start() called for unregistered nodeIndex=" + nodeIndex);
                return ERR_EIO;
            }

            synchronized (slot) {
                if (slot.state == SlotState.STREAMING &&
                    width == slot.activeWidth &&
                    height == slot.activeHeight &&
                    fps == slot.activeFps &&
                    format == slot.activeFormat) {
                    return 0;
                }

                if (slot.state != SlotState.STREAMING) {
                    if (!isConcurrentAllowedLocked(nodeIndex, slot.cameraId)) {
                        Logger.e(TAG, "Blocked concurrent camera start for node " + nodeIndex +
                                " (camera " + slot.cameraId + "): unsupported combination");
                        return ERR_EBUSY;
                    }
                }
                prevState = slot.state;
                slot.state = SlotState.STARTING;
            }
        }

        try {
            if (getSlot(nodeIndex) != slot) {
                return ERR_EIO;
            }

            synchronized (slot) {
                if (slot.state != SlotState.STARTING) {
                    return ERR_EIO;
                }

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
                            slot.sessionGen++;
                            try {
                                slot.captureSession.stopRepeating();
                                slot.captureSession.abortCaptures();
                                slot.captureSession.close();
                            } catch (Exception ignored) {}
                            slot.captureSession = null;
                        }
                        slot.state = SlotState.STREAMING;
                        if (!createSession(slot)) {
                            slot.state = SlotState.WARM_IDLE;
                            return ERR_EIO;
                        }
                    }
                } else if (slot.cameraDevice != null) {
                    slot.activeFps = fps;
                    slot.state = SlotState.STREAMING;
                    if (slot.captureSession != null) {
                        slot.sessionController.updateRepeatingRequest(
                                slot.cameraDevice, slot.activeSurface, slot.activeFps,
                                slot.captureSession, slot.backgroundHandler);
                    } else if (!createSession(slot)) {
                        slot.state = SlotState.WARM_IDLE;
                        return ERR_EIO;
                    }
                } else {
                    slot.activeFps = fps;
                }

                if (slot.cameraDevice == null) {
                    if (prevState == SlotState.OPENING) {
                        slot.state = SlotState.OPENING;
                        return 0;
                    }
                    try {
                        CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
                        if (manager == null) {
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

                        final int devGen = ++slot.deviceGen;
                        manager.openCamera(slot.cameraId, new CameraDevice.StateCallback() {
                            @Override
                            public void onOpened(CameraDevice camera) {
                                boolean shouldNotify = false;
                                synchronized (slot) {
                                    if (devGen != slot.deviceGen) {
                                        camera.close();
                                        return;
                                    }
                                    if (slot.state == SlotState.OPENING) {
                                        slot.cameraDevice = camera;
                                        slot.state = SlotState.STREAMING;
                                        if (!createSession(slot)) {
                                            slot.state = SlotState.WARM_IDLE;
                                            shouldNotify = true;
                                        }
                                    } else if (slot.state == SlotState.STARTING) {
                                        slot.cameraDevice = camera;
                                    } else {
                                        slot.deviceGen++;
                                        camera.close();
                                    }
                                }
                                if (shouldNotify) {
                                    bridge.nativeOnCameraStopped(slot.nodeIndex);
                                }
                            }

                            @Override
                            public void onDisconnected(CameraDevice c) {
                                handleDeviceClosed(slot, c, devGen);
                            }

                            @Override
                            public void onError(CameraDevice c, int e) {
                                handleDeviceClosed(slot, c, devGen);
                            }
                        }, slot.backgroundHandler);
                        slot.state = SlotState.OPENING;
                    } catch (Exception e) {
                        Logger.e(TAG, "Failed to open camera " + slot.cameraId + " for node " + nodeIndex, e);
                        return ERR_EIO;
                    }
                }

                return 0;
            }

        } finally {
            synchronized (slot) {
                if (slot.state == SlotState.STARTING) {
                    slot.state = (slot.cameraDevice != null) ? SlotState.WARM_IDLE : SlotState.IDLE;
                }
            }
        }
    }

    private void handleDeviceClosed(CameraSessionSlot slot, CameraDevice c, int devGen) {
        boolean shouldNotify = false;
        synchronized (slot) {
            c.close();
            if (devGen != slot.deviceGen) {
                return;
            }
            slot.deviceGen++;
            slot.sessionGen++;
            if (slot.cameraDevice == c) {
                slot.cameraDevice = null;
            }
            slot.captureSession = null;
            if (slot.state != SlotState.IDLE) {
                slot.state = SlotState.IDLE;
                shouldNotify = true;
            }
        }
        if (shouldNotify) {
            bridge.nativeOnCameraStopped(slot.nodeIndex);
        }
    }

    private boolean createSession(CameraSessionSlot slot) {
        if (slot.activeSurface == null || slot.cameraDevice == null) return false;

        final int sessGen = ++slot.sessionGen;
        try {
            slot.cameraDevice.createCaptureSession(Arrays.asList(slot.activeSurface), new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession session) {
                    synchronized (slot) {
                        /* Do not start repeating requests if stream was stopped or replaced during session creation */
                        if (sessGen != slot.sessionGen || slot.state != SlotState.STREAMING || slot.cameraDevice == null) {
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
                    boolean shouldNotify = false;
                    synchronized (slot) {
                        try { s.close(); } catch (Exception ignored) {}
                        if (sessGen != slot.sessionGen) {
                            return;
                        }
                        slot.sessionGen++;
                        slot.captureSession = null;
                        if (slot.state == SlotState.STREAMING || slot.state == SlotState.OPENING) {
                            slot.state = (slot.cameraDevice != null) ? SlotState.WARM_IDLE : SlotState.IDLE;
                            shouldNotify = true;
                        }
                    }
                    if (shouldNotify) {
                        bridge.nativeOnCameraStopped(slot.nodeIndex);
                    }
                }
            }, slot.backgroundHandler);
            return true;
        } catch (Exception e) {
            Logger.e(TAG, "Session creation failed for node " + slot.nodeIndex, e);
            return false;
        }
    }

    public void applyControl(int nodeIndex, int controlId, int value) {
        CameraSessionSlot slot = getSlot(nodeIndex);
        if (slot == null) return;

        synchronized (slot) {
            if (slot.state == SlotState.STREAMING) {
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
            slot.state = (slot.cameraDevice != null) ? SlotState.WARM_IDLE : SlotState.IDLE;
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
            slot.state = SlotState.IDLE;
            slot.deviceGen++;
            slot.sessionGen++;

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
        }

        if (threadToStop != null) {
            threadToStop.quitSafely();
            try { threadToStop.join(500); } catch (Exception ignored) {}
        }
    }
}
