package com.gwadvanced.engmenu;

import android.app.Activity;
import android.content.Context;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.util.Locale;

/**
 * Built-in read-only SM-L705F hardware, power, charging, deep-sleep, touch & vibrator
 * diagnostic view inside WatchEngMenu (zero background activity when paused).
 */
public class HwDiagActivity extends Activity {

    private static final long REFRESH_MS = 2000L;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean active = false;

    private TextView batteryText;
    private TextView displayTouchText;
    private TextView sleepText;
    private Button btnBootLogToggle;

    private final Runnable refreshTask = new Runnable() {
        @Override
        public void run() {
            if (!active) return;
            refreshSnapshot();
            handler.postDelayed(this, REFRESH_MS);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
    }

    @Override
    protected void onResume() {
        super.onResume();
        active = true;
        refreshSnapshot();
        handler.removeCallbacks(refreshTask);
        handler.postDelayed(refreshTask, REFRESH_MS);
    }

    @Override
    protected void onPause() {
        active = false;
        handler.removeCallbacks(refreshTask);
        super.onPause();
    }

    private View buildUi() {
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(EngUtils.COL_BG);
        sv.setFillViewport(true);
        sv.setVerticalScrollBarEnabled(true);
        sv.setFocusable(true);
        sv.setFocusableInTouchMode(true);
        sv.requestFocus();

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setPadding(EngUtils.dp(this, 22), EngUtils.dp(this, 30),
                EngUtils.dp(this, 22), EngUtils.dp(this, 72));
        sv.addView(root, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = EngUtils.makeLabel(this, "硬件与电源实时诊断", 15f, EngUtils.COL_TEXT, true);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        LinearLayout batCard = EngUtils.makeCard(this);
        batCard.addView(EngUtils.makeLabel(this, "电池与充电 (sec-battery)", 12f, EngUtils.COL_ACCENT, true));
        batteryText = EngUtils.makeLabel(this, "读取中...", 11f, EngUtils.COL_TEXT, false);
        batCard.addView(batteryText);
        root.addView(batCard);

        LinearLayout dispCard = EngUtils.makeCard(this);
        dispCard.addView(EngUtils.makeLabel(this, "显示 / 背光 / ZTM730 触控", 12f, EngUtils.COL_ACCENT, true));
        displayTouchText = EngUtils.makeLabel(this, "读取中...", 11f, EngUtils.COL_TEXT, false);
        dispCard.addView(displayTouchText);
        root.addView(dispCard);

        LinearLayout sleepCard = EngUtils.makeCard(this);
        sleepCard.addView(EngUtils.makeLabel(this, "深睡 (S2R) 与唤醒源", 12f, EngUtils.COL_ACCENT, true));
        sleepText = EngUtils.makeLabel(this, "读取中...", 11f, EngUtils.COL_TEXT, false);
        sleepCard.addView(sleepText);
        root.addView(sleepCard);

        LinearLayout actCard = EngUtils.makeCard(this);
        actCard.addView(EngUtils.makeLabel(this, "硬件快速自检", 12f, EngUtils.COL_OK, true));
        actCard.addView(EngUtils.makeMenuButton(
                this, "测试震动 (CS40L26 轻/中/重)",
                "依次触发 TICK -> CLICK -> 60ms 强震",
                EngUtils.COL_ACCENT_DARK, EngUtils.COL_ACCENT,
                v -> runVibratorSelfTest()));
        btnBootLogToggle = EngUtils.makeMenuButton(
                this, "开机持久 Logcat: 检测中...",
                "默认关闭以省电，排错时可一键开启",
                EngUtils.COL_BTN, EngUtils.COL_CARD_STROKE,
                v -> toggleBootLogcat());
        actCard.addView(btnBootLogToggle);
        root.addView(actCard);

        return sv;
    }

    private void runVibratorSelfTest() {
        Vibrator vib = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
        if (vib == null || !vib.hasVibrator()) {
            Toast.makeText(this, "系统未检测到 Vibrator 服务", Toast.LENGTH_SHORT).show();
            return;
        }
        try {
            if (Build.VERSION.SDK_INT >= 29) {
                vib.vibrate(VibrationEffect.createPredefined(VibrationEffect.EFFECT_TICK));
                handler.postDelayed(() ->
                        vib.vibrate(VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK)), 180);
                handler.postDelayed(() ->
                        vib.vibrate(VibrationEffect.createOneShot(70, 255)), 380);
            } else {
                vib.vibrate(VibrationEffect.createOneShot(70, 255));
            }
            Toast.makeText(this, "已发送 3 段测试震动 (TICK/CLICK/70ms)", Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Toast.makeText(this, "震动调用异常: " + e.getMessage(), Toast.LENGTH_SHORT).show();
        }
    }

    private void toggleBootLogcat() {
        EngUtils.runAsync(() -> {
            String cur = EngUtils.runRootCommand("[ -f /cache/.gw_want_boot_logcat ] && echo 1 || echo 0");
            if ("1".equals(cur)) {
                EngUtils.runRootCommand("rm -f /cache/.gw_want_boot_logcat");
                EngUtils.runUi(() -> Toast.makeText(this, "已关闭开机持续日志（重启后省电生效）", Toast.LENGTH_SHORT).show());
            } else {
                EngUtils.runRootCommand("touch /cache/.gw_want_boot_logcat");
                EngUtils.runUi(() -> Toast.makeText(this, "已开启下次开机完整日志录制", Toast.LENGTH_SHORT).show());
            }
            refreshSnapshot();
        });
    }

    private static String safeRead(String path) {
        String s = EngUtils.readFirstLine(path);
        return (s == null || s.isEmpty()) ? "--" : s;
    }

    private static String formatCurrentMa(String raw) {
        if (raw == null || "--".equals(raw)) return "--";
        try {
            long v = Long.parseLong(raw.trim());
            // Samsung sec-battery current_now is in mA (small magnitudes) or uA (>20000)
            if (Math.abs(v) > 20000) {
                return String.format(Locale.US, "%.1f mA", v / 1000.0);
            }
            return v + " mA";
        } catch (NumberFormatException e) {
            return raw;
        }
    }

    private static String formatTempC(String raw) {
        if (raw == null || "--".equals(raw)) return "--";
        try {
            return String.format(Locale.US, "%.1f °C", Integer.parseInt(raw.trim()) / 10.0);
        } catch (NumberFormatException e) {
            return raw;
        }
    }

    private static String formatVoltMv(String raw) {
        if (raw == null || "--".equals(raw)) return "--";
        try {
            long v = Long.parseLong(raw.trim());
            if (v > 100000) return String.format(Locale.US, "%.0f mV", v / 1000.0);
            return v + " mV";
        } catch (NumberFormatException e) {
            return raw;
        }
    }

    private void refreshSnapshot() {
        EngUtils.runAsync(() -> {
            final String cap = safeRead("/sys/class/power_supply/battery/capacity");
            final String st = safeRead("/sys/class/power_supply/battery/status");
            final String cur = formatCurrentMa(safeRead("/sys/class/power_supply/battery/current_now"));
            final String avg = formatCurrentMa(safeRead("/sys/class/power_supply/battery/current_avg"));
            final String volt = formatVoltMv(safeRead("/sys/class/power_supply/battery/voltage_now"));
            final String temp = formatTempC(safeRead("/sys/class/power_supply/battery/temp"));
            final String lcd = safeRead("/sys/class/power_supply/battery/lcd");

            final String br = safeRead("/sys/class/backlight/panel/brightness");
            final String offGuard = safeRead("/dev/.oww251_display_off");
            final String tspEn = safeRead("/sys/class/sec/tsp/input/enabled");

            final String rootStats = EngUtils.runRootCommand(
                    "s_ok=$(cat /sys/power/suspend_stats/success 2>/dev/null || echo ?); " +
                    "s_fail=$(cat /sys/power/suspend_stats/failed_suspend 2>/dev/null || echo ?); " +
                    "drm_ws=$(grep '138d0000.drmdsim' /sys/kernel/debug/wakeup_sources /d/wakeup_sources 2>/dev/null | head -n1 | awk '{print \"act=\"$2\" rel=\"$3\" active_ms=\"$6}'); " +
                    "bl=$( [ -f /cache/.gw_want_boot_logcat ] && echo 1 || echo 0 ); " +
                    "echo \"S2R=$s_ok FAIL=$s_fail|DRM=${drm_ws:-none}|BL=$bl\"");

            final String batStr = String.format(Locale.US,
                    "电量: %s%% (%s)\n实时电流: %s  平均: %s\n电压: %s  温度: %s\nsec-battery lcd标志: %s",
                    cap, st, cur, avg, volt, temp, lcd);
            final String dispStr = String.format(Locale.US,
                    "AMOLED 亮度: %s / 599\n息屏守卫 (.oww251_display_off): %s\nZTM730 触控电源 (tsp/enabled): %s",
                    br, offGuard, tspEn);

            String s2rLine = "需要 Root 读取深睡统计";
            boolean bootLogOn = false;
            if (rootStats != null && rootStats.contains("|")) {
                String[] parts = rootStats.split("\\|");
                String p0 = parts.length > 0 ? parts[0] : "";
                String p1 = parts.length > 1 ? parts[1] : "";
                String p2 = parts.length > 2 ? parts[2] : "";
                bootLogOn = p2.endsWith("=1");
                s2rLine = p0 + "\ndrmdsim 唤醒源: " + p1.replace("DRM=", "");
            } else {
                bootLogOn = new File("/cache/.gw_want_boot_logcat").exists();
            }
            final String finalSleepStr = s2rLine;
            final boolean finalBootLogOn = bootLogOn;

            EngUtils.runUi(() -> {
                batteryText.setText(batStr);
                displayTouchText.setText(dispStr);
                sleepText.setText(finalSleepStr);
                btnBootLogToggle.setText(finalBootLogOn
                        ? "开机持久 Logcat: 已开启 (点此关闭省电)\n下次重启不再常驻写 /cache"
                        : "开机持久 Logcat: 已关闭 (省电模式)\n点此开启以便抓取下次开机日志");
            });
        });
    }
}
