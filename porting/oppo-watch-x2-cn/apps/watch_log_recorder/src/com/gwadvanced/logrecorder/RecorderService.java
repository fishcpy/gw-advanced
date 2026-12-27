package com.gwadvanced.logrecorder;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.os.Build;
import android.os.IBinder;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Foreground recording service capturing:
 *   - 01_input_events.log   : Every touch, virtual bezel & hardware key event (getevent -lt)
 *   - 02_logcat_all.log     : Full Android system/app reaction (logcat -b all -v threadtime)
 *   - 03_kernel_dmesg.log   : Live kernel reaction (dmesg -w / snapshot)
 *   - 04_timeline.jsonl     : Structured timeline correlating actions, top activity, power/battery/display state & screenshots
 *   - screenshots/*.png     : Action-triggered (touch/key/bezel/activity/manual) + periodic screenshots (when screen is ON)
 *   - 00_meta_and_start.txt / 05_end_snapshot.txt / crashes/* : Full dumpsys + new tombstones/dropbox crashes
 *   - session_<ts>.tar.gz   : Auto-packed archive inside /data/data/com.gwadvanced.logrecorder/files/sessions/
 */
public final class RecorderService extends Service {
    private static final String TAG = "WatchLogRecorder";
    private static final String CHANNEL_ID = "watch_log_recorder_ch";
    private static final int NOTIF_ID = 7051;

    public static final String ACTION_START = "com.gwadvanced.logrecorder.START";
    public static final String ACTION_STOP = "com.gwadvanced.logrecorder.STOP";
    public static final String ACTION_MARK = "com.gwadvanced.logrecorder.MARK";
    public static final String EXTRA_CAPTURE_SCREENSHOTS = "capture_screenshots";

    private static final int MAX_SCREENSHOTS = 80;
    private static final long MIN_ACTION_SHOT_GAP_MS = 1400L;
    private static final long PERIODIC_POLL_MS = 3500L;

    // Live shared state read by MainActivity
    public static volatile boolean sRecording = false;
    public static volatile boolean sPacking = false;
    public static volatile boolean sCaptureScreenshots = true;
    public static volatile long sStartElapsedMs = 0L;
    public static volatile String sCurrentSessionName = "";
    public static volatile String sLastArchivePath = "";
    public static volatile String sStatusMessage = "待机中";
    public static volatile String sLastTopWindow = "";
    public static final AtomicLong sInputEventCount = new AtomicLong(0L);
    public static final AtomicInteger sScreenshotCount = new AtomicInteger(0);
    public static final AtomicInteger sTimelineCount = new AtomicInteger(0);

    private final AtomicBoolean mStopRequested = new AtomicBoolean(false);
    private final AtomicLong mLastShotMs = new AtomicLong(0L);
    private final AtomicLong mLastBezelShotPendingMs = new AtomicLong(0L);
    private final AtomicBoolean mShotInFlight = new AtomicBoolean(false);

    private ExecutorService mShotExec;
    private Thread mInputThread;
    private Thread mPeriodicThread;
    private java.lang.Process mGeteventProc;
    private File mSessionDir;
    private File mShotsDir;
    private File mTimelineFile;
    private File mPidFile;
    private String mSessionName;
    private long mSessionStartWallSec = 0L;
    private final Object mTimelineLock = new Object();

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String act = (intent != null) ? intent.getAction() : null;
        if (ACTION_START.equals(act)) {
            boolean wantShots = intent.getBooleanExtra(EXTRA_CAPTURE_SCREENSHOTS, true);
            startSession(wantShots);
        } else if (ACTION_MARK.equals(act)) {
            if (sRecording && !mStopRequested.get()) {
                triggerCapture("manual_mark", true);
            }
        } else if (ACTION_STOP.equals(act)) {
            stopSessionAndPack();
        }
        return START_NOT_STICKY;
    }

    private void ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
            if (nm != null && nm.getNotificationChannel(CHANNEL_ID) == null) {
                NotificationChannel ch = new NotificationChannel(
                    CHANNEL_ID, "操作日志录制", NotificationManager.IMPORTANCE_LOW);
                ch.setSound(null, null);
                ch.enableVibration(false);
                nm.createNotificationChannel(ch);
            }
        }
    }

    private Notification buildNotification(String text) {
        ensureNotificationChannel();
        Intent openIntent = new Intent(this, MainActivity.class);
        PendingIntent openPi = PendingIntent.getActivity(
            this, 0, openIntent, PendingIntent.FLAG_UPDATE_CURRENT);
        Intent stopIntent = new Intent(this, RecorderService.class);
        stopIntent.setAction(ACTION_STOP);
        PendingIntent stopPi = PendingIntent.getService(
            this, 1, stopIntent, PendingIntent.FLAG_UPDATE_CURRENT);

        Notification.Builder nb = (Build.VERSION.SDK_INT >= 26)
            ? new Notification.Builder(this, CHANNEL_ID)
            : new Notification.Builder(this);
        nb.setContentTitle("操作日志录制中")
          .setContentText(text)
          .setSmallIcon(R.mipmap.ic_launcher)
          .setOngoing(true)
          .setContentIntent(openPi)
          .addAction(0, "停止录制", stopPi);
        return nb.build();
    }

    private void updateNotification(String text) {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm != null) {
            nm.notify(NOTIF_ID, buildNotification(text));
        }
    }

    public static File getSessionsRoot(android.content.Context ctx) {
        File dir = new File(ctx.getFilesDir(), "sessions");
        if (!dir.exists()) {
            dir.mkdirs();
        }
        return dir;
    }

    private void startSession(boolean captureScreenshots) {
        if (sRecording || sPacking) {
            Log.i(TAG, "Already recording or packing");
            return;
        }
        sCaptureScreenshots = captureScreenshots;
        sRecording = true;
        sPacking = false;
        mStopRequested.set(false);
        sStartElapsedMs = SystemClock.elapsedRealtime();
        mSessionStartWallSec = System.currentTimeMillis() / 1000L;
        sInputEventCount.set(0L);
        sScreenshotCount.set(0);
        sTimelineCount.set(0);
        sLastTopWindow = "";
        mLastShotMs.set(0L);
        mLastBezelShotPendingMs.set(0L);
        mShotInFlight.set(false);

        String ts = new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date());
        mSessionName = "session_" + ts;
        sCurrentSessionName = mSessionName;
        sStatusMessage = "正在初始化 Root 录制...";

        File root = getSessionsRoot(this);
        mSessionDir = new File(root, mSessionName);
        mShotsDir = new File(mSessionDir, "screenshots");
        mTimelineFile = new File(mSessionDir, "04_timeline.jsonl");
        mPidFile = new File(mSessionDir, ".pids");
        mShotsDir.mkdirs();

        startForeground(NOTIF_ID, buildNotification("正在记录操作、日志与系统状态..."));
        mShotExec = Executors.newSingleThreadExecutor();

        mShotExec.execute(new Runnable() {
            @Override
            public void run() {
                if (!RootShell.checkOrRequestRoot()) {
                    sStatusMessage = "Root 权限未授予，已停止";
                    sRecording = false;
                    stopForeground(true);
                    stopSelf();
                    return;
                }
                String qDir = RootShell.shellQuote(mSessionDir.getAbsolutePath());
                String qPid = RootShell.shellQuote(mPidFile.getAbsolutePath());
                int uid = Process.myUid();

                // 1. Capture start metadata + system state snapshot + start background logcat & dmesg under su
                String startScript =
                    "DIR=" + qDir + "\n" +
                    "PIDF=" + qPid + "\n" +
                    "mkdir -p \"$DIR/screenshots\" \"$DIR/crashes\"\n" +
                    ": > \"$PIDF\"\n" +
                    "(\n" +
                    "  echo \"=== WatchLogRecorder Session Start: " + mSessionName + " ===\"\n" +
                    "  date\n" +
                    "  echo \"uptime=$(cat /proc/uptime 2>/dev/null)\"\n" +
                    "  uname -a 2>/dev/null\n" +
                    "  echo \"getenforce=$(getenforce 2>/dev/null)\"\n" +
                    "  for p in ro.gw_port.donor ro.gw_port.version ro.gw_port.patch ro.build.display.id ro.product.vendor.model ro.vendor.build.version.incremental; do\n" +
                    "    echo \"$p=$(getprop $p 2>/dev/null)\"\n" +
                    "  done\n" +
                    "  echo '--- dumpsys battery ---'; dumpsys battery 2>/dev/null\n" +
                    "  echo '--- dumpsys power (summary) ---'; dumpsys power 2>/dev/null | head -n 90\n" +
                    "  echo '--- dumpsys display (summary) ---'; dumpsys display 2>/dev/null | head -n 60\n" +
                    "  echo '--- dumpsys vibrator ---'; dumpsys vibrator 2>/dev/null | head -n 45\n" +
                    "  echo '--- battery/panel sysfs ---'\n" +
                    "  for f in /sys/class/backlight/panel/brightness /sys/class/power_supply/battery/status /sys/class/power_supply/battery/capacity /sys/class/power_supply/battery/current_now /sys/class/power_supply/battery/current_avg /sys/class/power_supply/battery/wc_status /sys/class/power_supply/battery/lcd /sys/class/power_supply/wpc/online /sys/class/power_supply/wireless/online /dev/.oww251_display_off; do\n" +
                    "    [ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null | tr '\\n' ' ')\"\n" +
                    "  done\n" +
                    "  echo '--- input devices ---'; cat /proc/bus/input/devices 2>/dev/null | grep -E '^(N:|H:)'\n" +
                    ") > \"$DIR/00_meta_and_start.txt\" 2>&1\n" +
                    "nohup /system/bin/logcat -b all -v threadtime -T 1 > \"$DIR/02_logcat_all.log\" 2>&1 < /dev/null &\n" +
                    "echo $! >> \"$PIDF\"\n" +
                    "dmesg > \"$DIR/03_kernel_dmesg.log\" 2>&1 || true\n" +
                    "nohup /system/bin/sh -c 'dmesg -w >> \"'\"$DIR\"'/03_kernel_dmesg.log\" 2>&1 || (while true; do sleep 5; done)' >/dev/null 2>&1 < /dev/null &\n" +
                    "echo $! >> \"$PIDF\"\n" +
                    "chown -R " + uid + ":" + uid + " \"$DIR\" 2>/dev/null || true\n";

                RootShell.execRoot(startScript, 15000L);
                if (mStopRequested.get()) return;

                sStatusMessage = "录制中（操作 + 日志 + 截图）";
                startInputMonitorThread();
                startPeriodicMonitorThread();
                triggerCapture("session_start", true);
            }
        });
    }

    private void startInputMonitorThread() {
        mInputThread = new Thread(new Runnable() {
            @Override
            public void run() {
                File inputLog = new File(mSessionDir, "01_input_events.log");
                try (BufferedWriter bw = new BufferedWriter(
                        new OutputStreamWriter(new FileOutputStream(inputLog, true), StandardCharsets.UTF_8))) {
                    ProcessBuilder pb = new ProcessBuilder(RootShell.findSuBinary(), "-c", "/system/bin/getevent -lt");
                    pb.redirectErrorStream(true);
                    mGeteventProc = pb.start();
                    try (BufferedReader br = new BufferedReader(
                            new InputStreamReader(mGeteventProc.getInputStream(), StandardCharsets.UTF_8))) {
                        String line;
                        long linesSinceFlush = 0;
                        while (!mStopRequested.get() && (line = br.readLine()) != null) {
                            bw.write(line);
                            bw.newLine();
                            long cnt = sInputEventCount.incrementAndGet();
                            linesSinceFlush++;
                            if (linesSinceFlush >= 32) {
                                bw.flush();
                                linesSinceFlush = 0;
                            }
                            if (line.contains("BTN_TOUCH") && line.contains("UP")) {
                                triggerCapture("touch_up", false);
                            } else if (line.contains("ABS_MT_TRACKING_ID") && line.contains("ffffffff")) {
                                triggerCapture("touch_release", false);
                            } else if (line.contains("EV_KEY") && line.contains("DOWN")
                                    && (line.contains("KEY_POWER") || line.contains("KEY_HOME")
                                        || line.contains("KEY_BACK") || line.contains("KEY_F1")
                                        || line.contains("KEY_F2") || line.contains("KEY_WAKEUP"))) {
                                triggerCapture("key_press", false);
                            } else if (line.contains("REL_WHEEL")) {
                                mLastBezelShotPendingMs.set(SystemClock.elapsedRealtime());
                            }
                            if ((cnt % 250) == 0) {
                                updateNotification("事件:" + cnt + " 截图:" + sScreenshotCount.get());
                            }
                        }
                        bw.flush();
                    }
                } catch (Exception e) {
                    Log.w(TAG, "getevent monitor ended: " + e.getMessage());
                } finally {
                    if (mGeteventProc != null) {
                        try { mGeteventProc.destroyForcibly(); } catch (Throwable ignored) {}
                        mGeteventProc = null;
                    }
                }
            }
        }, "watch-input-mon");
        mInputThread.start();
    }

    private void startPeriodicMonitorThread() {
        mPeriodicThread = new Thread(new Runnable() {
            @Override
            public void run() {
                while (!mStopRequested.get() && sRecording) {
                    try {
                        Thread.sleep(700L);
                    } catch (InterruptedException e) {
                        break;
                    }
                    if (mStopRequested.get() || !sRecording) break;

                    long now = SystemClock.elapsedRealtime();
                    long bezelAt = mLastBezelShotPendingMs.get();
                    if (bezelAt > 0L && (now - bezelAt) >= 450L) {
                        if (mLastBezelShotPendingMs.compareAndSet(bezelAt, 0L)) {
                            triggerCapture("bezel_scroll", false);
                            continue;
                        }
                    }
                    if ((now - mLastShotMs.get()) >= PERIODIC_POLL_MS) {
                        triggerCapture("periodic_state", false);
                    }
                }
            }
        }, "watch-periodic-mon");
        mPeriodicThread.start();
    }

    private void triggerCapture(final String reason, final boolean force) {
        if (!sRecording || mStopRequested.get() || mShotExec == null || mShotExec.isShutdown()) return;
        long now = SystemClock.elapsedRealtime();
        if (!force && (now - mLastShotMs.get()) < MIN_ACTION_SHOT_GAP_MS) {
            return;
        }
        if (!mShotInFlight.compareAndSet(false, true)) {
            return;
        }
        mShotExec.execute(new Runnable() {
            @Override
            public void run() {
                try {
                    if (mStopRequested.get() && !"session_stop".equals(reason)) return;
                    captureTimelineAndOptionalScreenshot(reason, force);
                } finally {
                    mShotInFlight.set(false);
                }
            }
        });
    }

    private void captureTimelineAndOptionalScreenshot(String reason, boolean force) {
        long nowMs = SystemClock.elapsedRealtime();
        mLastShotMs.set(nowMs);

        // Single fast root command reads state + optionally captures screenshot ONLY when display is ON
        boolean wantShot = sCaptureScreenshots && (sScreenshotCount.get() < MAX_SCREENSHOTS);
        int nextIdx = sScreenshotCount.get() + 1;
        String safeReason = reason.replaceAll("[^a-zA-Z0-9_]", "_");
        String relShot = String.format(Locale.US, "screenshots/shot_%03d_%d_%s.png",
            nextIdx, System.currentTimeMillis(), safeReason);
        File absShot = new File(mSessionDir, relShot);

        String cmd =
            "DISP_OFF=$(cat /dev/.oww251_display_off 2>/dev/null | tr -d '\\r\\n')\n" +
            "BL=$(cat /sys/class/backlight/panel/brightness 2>/dev/null | tr -d '\\r\\n')\n" +
            "BAT_CAP=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null | tr -d '\\r\\n')\n" +
            "BAT_ST=$(cat /sys/class/power_supply/battery/status 2>/dev/null | tr -d '\\r\\n')\n" +
            "CUR_NOW=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null | tr -d '\\r\\n')\n" +
            "WPC=$(cat /sys/class/power_supply/wpc/online 2>/dev/null | tr -d '\\r\\n')\n" +
            "WCST=$(cat /sys/class/power_supply/battery/wc_status 2>/dev/null | tr -d '\\r\\n')\n" +
            "LCD=$(cat /sys/class/power_supply/battery/lcd 2>/dev/null | tr -d '\\r\\n')\n" +
            "TOP=$(dumpsys window displays 2>/dev/null | grep -m1 -E 'mCurrentFocus|mFocusedApp' | tr -d '\\r\\n' | cut -c1-160)\n" +
            "SHOT_OK=0\n" +
            (wantShot
                ? ("if [ \"$DISP_OFF\" != \"1\" ] || [ " + (force ? "1" : "0") + " = 1 ]; then\n" +
                   "  if /system/bin/screencap -p " + RootShell.shellQuote(absShot.getAbsolutePath()) + " 2>/dev/null; then\n" +
                   "    if [ -s " + RootShell.shellQuote(absShot.getAbsolutePath()) + " ]; then SHOT_OK=1; fi\n" +
                   "  fi\n" +
                   "fi\n")
                : "") +
            "echo \"STATE|disp_off=${DISP_OFF}|bl=${BL}|cap=${BAT_CAP}|st=${BAT_ST}|cur=${CUR_NOW}|wpc=${WPC}|wc=${WCST}|lcd=${LCD}|shot=${SHOT_OK}|top=${TOP}\"\n";

        RootShell.ExecResult res = RootShell.execRoot(cmd, 8000L);
        String dispOff = "", bl = "", cap = "", st = "", cur = "", wpc = "", wc = "", lcd = "", top = "";
        boolean shotOk = false;
        if (res.stdout != null) {
            for (String line : res.stdout.split("\n")) {
                if (line.startsWith("STATE|")) {
                    String[] parts = line.split("\\|", -1);
                    for (int i = 1; i < parts.length; i++) {
                        int eq = parts[i].indexOf('=');
                        if (eq <= 0) continue;
                        String k = parts[i].substring(0, eq);
                        String v = parts[i].substring(eq + 1);
                        if ("disp_off".equals(k)) dispOff = v;
                        else if ("bl".equals(k)) bl = v;
                        else if ("cap".equals(k)) cap = v;
                        else if ("st".equals(k)) st = v;
                        else if ("cur".equals(k)) cur = v;
                        else if ("wpc".equals(k)) wpc = v;
                        else if ("wc".equals(k)) wc = v;
                        else if ("lcd".equals(k)) lcd = v;
                        else if ("shot".equals(k)) shotOk = "1".equals(v);
                        else if ("top".equals(k)) top = v;
                    }
                }
            }
        }
        if (shotOk) {
            sScreenshotCount.incrementAndGet();
        }
        if (!top.isEmpty()) {
            sLastTopWindow = top;
        }
        String wallIso = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS", Locale.US).format(new Date());
        String jsonLine = "{"
            + "\"wall\":\"" + escJson(wallIso) + "\","
            + "\"elapsed_ms\":" + (nowMs - sStartElapsedMs) + ","
            + "\"reason\":\"" + escJson(reason) + "\","
            + "\"input_events\":" + sInputEventCount.get() + ","
            + "\"screenshot\":" + (shotOk ? ("\"" + escJson(relShot) + "\"") : "null") + ","
            + "\"display_off\":\"" + escJson(dispOff) + "\","
            + "\"brightness\":\"" + escJson(bl) + "\","
            + "\"battery_pct\":\"" + escJson(cap) + "\","
            + "\"battery_status\":\"" + escJson(st) + "\","
            + "\"current_now\":\"" + escJson(cur) + "\","
            + "\"wpc_online\":\"" + escJson(wpc) + "\","
            + "\"wc_status\":\"" + escJson(wc) + "\","
            + "\"lcd\":\"" + escJson(lcd) + "\","
            + "\"top_window\":\"" + escJson(top) + "\""
            + "}\n";

        synchronized (mTimelineLock) {
            try (FileOutputStream fos = new FileOutputStream(mTimelineFile, true)) {
                fos.write(jsonLine.getBytes(StandardCharsets.UTF_8));
            } catch (Exception e) {
                Log.w(TAG, "timeline write failed: " + e.getMessage());
            }
        }
        sTimelineCount.incrementAndGet();
        updateNotification("事件:" + sInputEventCount.get() + " 截图:" + sScreenshotCount.get());
    }

    private void stopSessionAndPack() {
        if (!sRecording || sPacking) {
            stopForeground(true);
            stopSelf();
            return;
        }
        mStopRequested.set(true);
        sRecording = false;
        sPacking = true;
        sStatusMessage = "正在停止录制并打包日志...";
        updateNotification("正在保存并打包会话...");

        if (mGeteventProc != null) {
            try { mGeteventProc.destroyForcibly(); } catch (Throwable ignored) {}
        }

        Thread packer = new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    if (mPeriodicThread != null) {
                        mPeriodicThread.interrupt();
                        mPeriodicThread.join(1500L);
                    }
                    if (mInputThread != null) {
                        mInputThread.join(1500L);
                    }
                    if (mShotExec != null) {
                        mShotExec.shutdown();
                        mShotExec.awaitTermination(4, java.util.concurrent.TimeUnit.SECONDS);
                    }
                } catch (InterruptedException ignored) {}

                captureTimelineAndOptionalScreenshot("session_stop", true);

                File root = getSessionsRoot(RecorderService.this);
                File archive = new File(root, mSessionName + ".tar.gz");
                int uid = Process.myUid();

                String qDir = RootShell.shellQuote(mSessionDir.getAbsolutePath());
                String qPid = RootShell.shellQuote(mPidFile.getAbsolutePath());
                String qRoot = RootShell.shellQuote(root.getAbsolutePath());
                String qArc = RootShell.shellQuote(archive.getAbsolutePath());
                String qName = RootShell.shellQuote(mSessionName);

                String stopScript =
                    "DIR=" + qDir + "\n" +
                    "PIDF=" + qPid + "\n" +
                    "if [ -f \"$PIDF\" ]; then\n" +
                    "  while read -r p; do [ -n \"$p\" ] && kill \"$p\" 2>/dev/null || true; done < \"$PIDF\"\n" +
                    "  sleep 1\n" +
                    "  while read -r p; do [ -n \"$p\" ] && kill -9 \"$p\" 2>/dev/null || true; done < \"$PIDF\"\n" +
                    "  rm -f \"$PIDF\"\n" +
                    "fi\n" +
                    "(\n" +
                    "  echo \"=== WatchLogRecorder Session End: " + mSessionName + " ===\"\n" +
                    "  date\n" +
                    "  echo \"uptime=$(cat /proc/uptime 2>/dev/null)\"\n" +
                    "  echo '--- dumpsys battery ---'; dumpsys battery 2>/dev/null\n" +
                    "  echo '--- dumpsys power (summary) ---'; dumpsys power 2>/dev/null | head -n 90\n" +
                    "  echo '--- dumpsys display (summary) ---'; dumpsys display 2>/dev/null | head -n 60\n" +
                    "  echo '--- dumpsys vibrator ---'; dumpsys vibrator 2>/dev/null | head -n 45\n" +
                    "  echo '--- dumpsys activity top (head 80) ---'; dumpsys activity top 2>/dev/null | head -n 80\n" +
                    "  echo '--- dmesg tail 150 ---'; dmesg 2>/dev/null | tail -n 150\n" +
                    ") > \"$DIR/05_end_snapshot.txt\" 2>&1\n" +
                    "for f in /data/tombstones/tombstone_* /data/system/dropbox/*crash* /data/system/dropbox/*anr*; do\n" +
                    "  [ -f \"$f\" ] || continue\n" +
                    "  mt=$(stat -c %Y \"$f\" 2>/dev/null || echo 0)\n" +
                    "  if [ \"${mt:-0}\" -ge " + (mSessionStartWallSec - 30L) + " ]; then\n" +
                    "    cp \"$f\" \"$DIR/crashes/$(basename \"$f\")\" 2>/dev/null || true\n" +
                    "  fi\n" +
                    "done\n" +
                    "tar -czf " + qArc + " -C " + qRoot + " " + qName + " 2>/dev/null || true\n" +
                    "chown -R " + uid + ":" + uid + " " + qRoot + " 2>/dev/null || true\n" +
                    "chmod -R a+rX " + qRoot + " 2>/dev/null || true\n";

                RootShell.execRoot(stopScript, 25000L);

                if (archive.exists() && archive.length() > 0L) {
                    sLastArchivePath = archive.getAbsolutePath();
                    long kb = Math.max(1L, archive.length() / 1024L);
                    sStatusMessage = "已保存: " + archive.getName() + " (" + kb + " KB)";
                } else {
                    sLastArchivePath = mSessionDir.getAbsolutePath();
                    sStatusMessage = "已保存到目录: " + mSessionName;
                }
                sPacking = false;
                stopForeground(true);
                stopSelf();
            }
        }, "watch-log-packer");
        packer.start();
    }

    private static String escJson(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder(s.length() + 8);
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\') sb.append("\\\\");
            else if (c == '"') sb.append("\\\"");
            else if (c == '\n') sb.append("\\n");
            else if (c == '\r') sb.append("\\r");
            else if (c == '\t') sb.append("\\t");
            else if (c >= 0x20) sb.append(c);
        }
        return sb.toString();
    }
}
