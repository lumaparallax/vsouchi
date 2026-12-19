/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi;

public interface SubsystemBridge {
    String getSubsystemName();
    void onBridgeConnected();
    void onBridgeDisconnected();
    void onDestroy();
}
