/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public class NativeBridge {
    static { System.loadLibrary("vsouchi_bridge"); }

    private final Map<String, SubsystemBridge> bridges = new HashMap<>();

    public synchronized void registerBridge(SubsystemBridge bridge) {
        if (bridge != null) {
            String name = bridge.getSubsystemName();
            if (name != null && !name.isEmpty()) {
                bridges.put(name, bridge);
            }
        }
    }

    public synchronized Object getBridge(String subsystem) {
        return bridges.get(subsystem);
    }

    private synchronized List<SubsystemBridge> snapshotBridges() {
        return new ArrayList<>(bridges.values());
    }

    public void notifyBridgeConnected() {
        for (SubsystemBridge bridge : snapshotBridges()) {
            bridge.onBridgeConnected();
        }
    }

    public void notifyBridgeDisconnected() {
        for (SubsystemBridge bridge : snapshotBridges()) {
            bridge.onBridgeDisconnected();
        }
    }

    public void notifyDestroy() {
        for (SubsystemBridge bridge : snapshotBridges()) {
            bridge.onDestroy();
        }
    }

    public native boolean nativeConnect(int udsFd);
    public native void nativeInitProviders();
    public native void nativeStartLoop(int socketFd);
}
