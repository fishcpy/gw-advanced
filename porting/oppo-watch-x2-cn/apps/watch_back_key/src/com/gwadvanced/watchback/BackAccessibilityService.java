package com.gwadvanced.watchback;

import android.accessibilityservice.AccessibilityService;
import android.content.Intent;
import android.view.accessibility.AccessibilityEvent;

/**
 * Ultra-lightweight AccessibilityService dedicated solely to performing
 * GLOBAL_ACTION_BACK when invoked by BackTriggerActivity (bound to lower key).
 */
public final class BackAccessibilityService extends AccessibilityService {
    private static volatile BackAccessibilityService sInstance;

    public static boolean performBack() {
        BackAccessibilityService svc = sInstance;
        if (svc == null) {
            return false;
        }
        try {
            return svc.performGlobalAction(GLOBAL_ACTION_BACK);
        } catch (Throwable ignored) {
            return false;
        }
    }

    public static boolean isConnected() {
        return sInstance != null;
    }

    @Override
    protected void onServiceConnected() {
        super.onServiceConnected();
        sInstance = this;
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
        // Intentionally empty: zero event subscription overhead.
    }

    @Override
    public void onInterrupt() {
        // No-op.
    }

    @Override
    public boolean onUnbind(Intent intent) {
        if (sInstance == this) {
            sInstance = null;
        }
        return super.onUnbind(intent);
    }

    @Override
    public void onDestroy() {
        if (sInstance == this) {
            sInstance = null;
        }
        super.onDestroy();
    }
}
