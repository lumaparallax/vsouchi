/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import androidx.core.content.ContextCompat;
import java.lang.reflect.Constructor;

public class ForegroundService extends Service {
    private static final String TAG = "vSouchi:Service";
    private static final String CHANNEL_ID = "vsouchi_ipc_channel";
    private static final int NOTIFICATION_ID = 4040;
    private static final String[] DEFAULT_SUBSYSTEM_BRIDGES = {
        "io.github.lumaparallax.vsouchi.v4l2.V4l2Bridge"
    };

    private NativeBridge nativeBridge;
    private volatile boolean bridgeLoopStarted = false;

    @Override
    public void onCreate() {
        super.onCreate();

        NotificationChannel channel = new NotificationChannel(
                CHANNEL_ID,
                "vSouchi IPC Service",
                NotificationManager.IMPORTANCE_LOW
        );

        NotificationManager manager = getSystemService(NotificationManager.class);
        if (manager != null) manager.createNotificationChannel(channel);

        int badgeColor = ContextCompat.getColor(this, R.color.notification_background);
        Notification notification = new Notification.Builder(this, CHANNEL_ID)
                .setContentTitle("vSouchi")
                .setContentText("Rootless Virtual Hardware Bridge")
                .setSmallIcon(R.drawable.ic_notification)
                .setColor(badgeColor)
                .setOngoing(true)
                .setCategory(Notification.CATEGORY_SERVICE)
                .setShowWhen(false)
                .build();

        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA);
            } else {
                startForeground(NOTIFICATION_ID, notification);
            }
        } catch (Exception e) {
            Logger.e(TAG, "Fatal: startForeground denied", e);
            stopSelf();
            return;
        }

        nativeBridge = new NativeBridge();
        for (String className : DEFAULT_SUBSYSTEM_BRIDGES) {
            try {
                Class<?> clazz = Class.forName(className);
                Constructor<?> ctor = clazz.getConstructor(Context.class);
                Object instance = ctor.newInstance(this);
                if (instance instanceof SubsystemBridge) {
                    nativeBridge.registerBridge((SubsystemBridge) instance);
                }
            } catch (ClassNotFoundException e) {
                Logger.e(TAG, "Subsystem bridge class not found (missing module or stripped by R8): " + className, e);
            } catch (Exception e) {
                Logger.e(TAG, "Failed to initialize subsystem bridge: " + className, e);
            }
        }

        Logger.i(TAG, "Bridge Service created.");
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && !bridgeLoopStarted) {
            int socketFd = intent.getIntExtra("socket_fd", -1);
            if (socketFd != -1 && nativeBridge.nativeConnect(socketFd)) {
                bridgeLoopStarted = true;

                new Thread(() -> {
                    nativeBridge.nativeStartLoop(socketFd);

                    Logger.i(TAG, "Daemon disconnected socket. Stopping service.");

                    nativeBridge.notifyBridgeDisconnected();

                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
                        stopForeground(Service.STOP_FOREGROUND_REMOVE);
                    } else {
                        stopForeground(true);
                    }
                    stopSelf();
                }, "NativeBridgeLoop").start();

                new Thread(() -> {
                    nativeBridge.nativeInitProviders();
                    nativeBridge.notifyBridgeConnected();
                }, "BridgeProviderInit").start();
            }
        }
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        super.onDestroy();
        if (nativeBridge != null) {
            nativeBridge.notifyDestroy();
        }
        Logger.i(TAG, "Bridge Service destroyed.");
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
