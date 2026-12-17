/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi;

import java.util.HashMap;
import java.util.Map;

public class NativeBridge {
    static { System.loadLibrary("vsouchi_bridge"); }

    private final Map<String, Object> bridges = new HashMap<>();

    public synchronized void registerBridge(String subsystem, Object bridge) {
        if (subsystem != null && bridge != null) {
            bridges.put(subsystem, bridge);
        }
    }

    public synchronized Object getBridge(String subsystem) {
        return bridges.get(subsystem);
    }

    public native boolean nativeConnect(int udsFd);
    public native void nativeInitProviders();
    public native void nativeStartLoop(int socketFd);
}
