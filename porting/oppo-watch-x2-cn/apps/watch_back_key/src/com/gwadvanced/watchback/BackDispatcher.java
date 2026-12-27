package com.gwadvanced.watchback;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.widget.Toast;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Dispatches system BACK cleanly after the transparent trigger activity finishes
 * so focus returns to the underlying foreground app first.
 *
 * Execution strategy:
 *   1. Fast path (<5 ms, zero fork): BackAccessibilityService.performBack().
 *   2. Root fallback (works out of the box with BakaSU): `su -c "input keyevent 4"`,
 *      plus one-shot auto-enable of BackAccessibilityService so subsequent presses
 *      take the instant Accessibility fast path with zero root toast or shell fork.
 */
public final class BackDispatcher {
    private static final long DEBOUNCE_MS = 180L;
    private static final long FOCUS_SETTLE_MS = 85L;
    private static final String SERVICE_COMPONENT =
            "com.gwadvanced.watchback/com.gwadvanced.watchback.BackAccessibilityService";

    private static final ExecutorService EXECUTOR = Executors.newSingleThreadExecutor();
    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static final AtomicLong LAST_TRIGGER_MS = new AtomicLong(0L);
    private static final AtomicBoolean BOOTSTRAP_ATTEMPTED = new AtomicBoolean(false);

    private BackDispatcher() {}

    public static void triggerBack(final Context appCtx) {
        final long now = SystemClock.uptimeMillis();
        final long prev = LAST_TRIGGER_MS.get();
        if (now - prev < DEBOUNCE_MS) {
            return;
        }
        if (!LAST_TRIGGER_MS.compareAndSet(prev, now)) {
            return;
        }

        EXECUTOR.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    Thread.sleep(FOCUS_SETTLE_MS);
                } catch (InterruptedException ignored) {
                    Thread.currentThread().interrupt();
                }

                if (BackAccessibilityService.performBack()) {
                    return;
                }

                boolean rootOk = runSuCommand("input keyevent 4");
                if (rootOk) {
                    if (BOOTSTRAP_ATTEMPTED.compareAndSet(false, true)) {
                        enableAccessibilityViaSu();
                    }
                    return;
                }

                MAIN.post(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(
                                appCtx,
                                "请授予「返回」Root 或开启无障碍服务",
                                Toast.LENGTH_SHORT
                        ).show();
                    }
                });
            }
        });
    }

    private static void enableAccessibilityViaSu() {
        final String cmd =
                "cur=$(settings get secure enabled_accessibility_services 2>/dev/null); "
                        + "case \"$cur\" in "
                        + "  *\"" + SERVICE_COMPONENT + "\"*) ;; "
                        + "  \"\"|null) settings put secure enabled_accessibility_services \"" + SERVICE_COMPONENT + "\" ;; "
                        + "  *) settings put secure enabled_accessibility_services \"${cur}:" + SERVICE_COMPONENT + "\" ;; "
                        + "esac; "
                        + "settings put secure accessibility_enabled 1";
        runSuCommand(cmd);
    }

    private static boolean runSuCommand(String shellCmd) {
        Process proc = null;
        try {
            proc = new ProcessBuilder("su", "-c", shellCmd)
                    .redirectErrorStream(true)
                    .start();
            int code = proc.waitFor();
            return code == 0;
        } catch (Throwable ignored) {
            return false;
        } finally {
            if (proc != null) {
                try {
                    proc.destroy();
                } catch (Throwable ignored) {
                }
            }
        }
    }
}
