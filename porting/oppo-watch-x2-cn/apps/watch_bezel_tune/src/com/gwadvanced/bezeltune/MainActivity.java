package com.gwadvanced.bezeltune;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Standalone Wear companion app ("表圈调节") for gw_bezel_daemon (UDP 127.0.0.1:47321).
 *
 * Lets the user tune SM-L705F virtual bezel behavior in real time without root or reboot:
 *   - Global touch-scroll mode (all apps) vs high-sensitivity native rotary crown mode
 *   - Sensitivity 1..100 with quick presets
 *   - Right-side semicircle activation (12-6 o'clock / 1-5 o'clock / full 360°)
 *   - Direction inversion, live angle/filter telemetry, and built-in scroll test list
 */
public class MainActivity extends Activity {

    private static final String DAEMON_HOST = "127.0.0.1";
    private static final int DAEMON_PORT = 47321;
    private static final int UDP_TIMEOUT_MS = 250;
    private static final long POLL_INTERVAL_MS = 300L;

    private static final int COL_BG = 0xFF000000;
    private static final int COL_CARD = 0xFF141B24;
    private static final int COL_CARD_STROKE = 0xFF233042;
    private static final int COL_ACCENT = 0xFF38BDF8;
    private static final int COL_ACCENT_DARK = 0xFF0C4A6E;
    private static final int COL_OK = 0xFF10B981;
    private static final int COL_WARN = 0xFFF59E0B;
    private static final int COL_BTN_OFF = 0xFF1E293B;
    private static final int COL_TEXT = 0xFFF8FAFC;
    private static final int COL_SUBTEXT = 0xFF94A3B8;

    private final ExecutorService ioExec = Executors.newSingleThreadExecutor();
    private final Handler uiHandler = new Handler(Looper.getMainLooper());

    private boolean connected = false;
    private boolean enabled = true;
    private String mode = "rotary";
    private int sensitivity = 55;
    private boolean rightOnly = true;
    private int arcMin = 0;
    private int arcMax = 30;
    private boolean invert = false;
    private boolean accel = true;
    private int lastAngle = -1;
    private long totalEvents = 0;
    private long passedEvents = 0;
    private long filteredEvents = 0;
    private int grabbed = 0;

    private boolean updatingUi = false;
    private boolean draggingSeek = false;
    private boolean pollingActive = false;

    private TextView statusBadge;
    private TextView telemetryText;
    private Switch enableSwitch;
    private Button btnModeRotary;
    private Button btnModeTouch;
    private TextView modeHintText;
    private TextView sensValueText;
    private SeekBar sensSeekBar;
    private Switch rightOnlySwitch;
    private TextView arcSummaryText;
    private Button btnArcHalf;
    private Button btnArcTight;
    private Button btnArcFull;
    private Switch accelSwitch;
    private Switch invertSwitch;

    private final Runnable pollTask = new Runnable() {
        @Override
        public void run() {
            if (!pollingActive) return;
            sendDaemonCommand("GET", false);
            uiHandler.postDelayed(this, POLL_INTERVAL_MS);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        refreshUi();
    }

    @Override
    protected void onResume() {
        super.onResume();
        pollingActive = true;
        sendDaemonCommand("GET", true);
        uiHandler.removeCallbacks(pollTask);
        uiHandler.postDelayed(pollTask, POLL_INTERVAL_MS);
    }

    @Override
    protected void onPause() {
        pollingActive = false;
        uiHandler.removeCallbacks(pollTask);
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        pollingActive = false;
        uiHandler.removeCallbacks(pollTask);
        ioExec.shutdownNow();
        super.onDestroy();
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable roundBg(int fillColor, int strokeColor, int radiusDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(dp(radiusDp));
        if (strokeColor != 0) {
            gd.setStroke(dp(1), strokeColor);
        }
        return gd;
    }

    private LinearLayout makeCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundBg(COL_CARD, COL_CARD_STROKE, 14));
        card.setPadding(dp(12), dp(10), dp(12), dp(10));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(8);
        card.setLayoutParams(lp);
        return card;
    }

    private TextView makeLabel(String text, float sp, int color, boolean bold) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        if (bold) {
            tv.setTypeface(Typeface.DEFAULT_BOLD);
        }
        return tv;
    }

    private Button makeChipButton(String text, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        b.setTextColor(COL_TEXT);
        b.setPadding(dp(6), dp(6), dp(6), dp(6));
        b.setMinHeight(dp(34));
        b.setMinimumHeight(dp(34));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setBackground(roundBg(COL_BTN_OFF, COL_CARD_STROKE, 10));
        b.setOnClickListener(listener);
        return b;
    }

    private Switch makeSwitchRow(LinearLayout parent, String title,
                                 CompoundButton.OnCheckedChangeListener listener) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        TextView tv = makeLabel(title, 13f, COL_TEXT, true);
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        row.addView(tv, tlp);

        Switch sw = new Switch(this);
        sw.setOnCheckedChangeListener(listener);
        row.addView(sw);
        parent.addView(row);
        return sw;
    }

    private View buildUi() {
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(COL_BG);
        sv.setFillViewport(true);
        sv.setVerticalScrollBarEnabled(true);
        sv.setFocusable(true);
        sv.setFocusableInTouchMode(true);
        sv.requestFocus();

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        // Circular watch safe insets (480x480 @ 340dpi)
        root.setPadding(dp(22), dp(30), dp(22), dp(68));
        sv.addView(root, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        // 1. Header + live badge
        TextView title = makeLabel("表圈调节 v2", 16f, COL_TEXT, true);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        statusBadge = makeLabel("连接服务中...", 11f, COL_TEXT, true);
        statusBadge.setGravity(Gravity.CENTER);
        statusBadge.setPadding(dp(10), dp(3), dp(10), dp(3));
        statusBadge.setBackground(roundBg(COL_WARN, 0, 12));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.topMargin = dp(5);
        blp.bottomMargin = dp(8);
        root.addView(statusBadge, blp);

        // 2. Live telemetry card
        LinearLayout teleCard = makeCard();
        telemetryText = makeLabel("滑动右侧表圈查看实时角度", 11.5f, COL_SUBTEXT, false);
        telemetryText.setGravity(Gravity.CENTER);
        teleCard.addView(telemetryText);
        root.addView(teleCard);

        // 3. Master enable card
        LinearLayout enableCard = makeCard();
        enableSwitch = makeSwitchRow(enableCard, "启用增强表圈", (btn, isChecked) -> {
            if (updatingUi) return;
            enabled = isChecked;
            pushCurrentConfig();
        });
        root.addView(enableCard);

        // 4. Mode card
        LinearLayout modeCard = makeCard();
        modeCard.addView(makeLabel("生效模式", 12.5f, COL_TEXT, true));
        LinearLayout modeRow = new LinearLayout(this);
        modeRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams mrlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        mrlp.topMargin = dp(6);
        modeCard.addView(modeRow, mrlp);

        btnModeRotary = makeChipButton("原生表冠(推荐)", v -> {
            mode = "rotary";
            pushCurrentConfig();
        });
        btnModeTouch = makeChipButton("触控兼容", v -> {
            mode = "touch";
            pushCurrentConfig();
        });
        LinearLayout.LayoutParams halfLeft = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        halfLeft.rightMargin = dp(4);
        LinearLayout.LayoutParams halfRight = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        halfRight.leftMargin = dp(4);
        modeRow.addView(btnModeRotary, halfLeft);
        modeRow.addView(btnModeTouch, halfRight);

        modeHintText = makeLabel("", 10.5f, COL_SUBTEXT, false);
        LinearLayout.LayoutParams mhlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        mhlp.topMargin = dp(5);
        modeCard.addView(modeHintText, mhlp);
        root.addView(modeCard);

        // 5. Sensitivity card
        LinearLayout sensCard = makeCard();
        sensValueText = makeLabel("灵敏度: 55", 13f, COL_TEXT, true);
        sensCard.addView(sensValueText);

        sensSeekBar = new SeekBar(this);
        sensSeekBar.setMax(99); // maps 0..99 -> 1..100
        sensSeekBar.setProgress(54);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        slp.topMargin = dp(6);
        slp.bottomMargin = dp(6);
        sensCard.addView(sensSeekBar, slp);

        sensSeekBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                if (!fromUser || updatingUi) return;
                sensitivity = progress + 1;
                updateSensLabel();
            }

            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
                draggingSeek = true;
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                draggingSeek = false;
                sensitivity = seekBar.getProgress() + 1;
                pushCurrentConfig();
            }
        });

        LinearLayout presetRow = new LinearLayout(this);
        presetRow.setOrientation(LinearLayout.HORIZONTAL);
        int[] presets = {25, 55, 80, 100};
        String[] labels = {"低", "中", "高", "极速"};
        for (int i = 0; i < presets.length; i++) {
            final int val = presets[i];
            Button pb = makeChipButton(labels[i], v -> {
                sensitivity = val;
                pushCurrentConfig();
            });
            LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                    0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
            if (i > 0) plp.leftMargin = dp(4);
            presetRow.addView(pb, plp);
        }
        sensCard.addView(presetRow);
        root.addView(sensCard);

        // 6. Active arc / right-only card
        LinearLayout arcCard = makeCard();
        rightOnlySwitch = makeSwitchRow(arcCard, "仅右侧半圈生效", (btn, isChecked) -> {
            if (updatingUi) return;
            rightOnly = isChecked;
            if (rightOnly && arcMin == 0 && arcMax == 59) {
                arcMin = 0;
                arcMax = 30;
            }
            pushCurrentConfig();
        });

        arcSummaryText = makeLabel("", 10.5f, COL_SUBTEXT, false);
        LinearLayout.LayoutParams aslp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        aslp.topMargin = dp(4);
        aslp.bottomMargin = dp(6);
        arcCard.addView(arcSummaryText, aslp);

        btnArcHalf = makeChipButton("右半圈 (12–6点)", v -> {
            rightOnly = true;
            arcMin = 0;
            arcMax = 30;
            pushCurrentConfig();
        });
        btnArcTight = makeChipButton("右侧精简 (1–5点)", v -> {
            rightOnly = true;
            arcMin = 5;
            arcMax = 25;
            pushCurrentConfig();
        });
        btnArcFull = makeChipButton("全圈 360°", v -> {
            rightOnly = false;
            pushCurrentConfig();
        });

        LinearLayout.LayoutParams btnStack = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnStack.bottomMargin = dp(5);
        arcCard.addView(btnArcHalf, btnStack);
        arcCard.addView(btnArcTight, btnStack);
        arcCard.addView(btnArcFull, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(arcCard);

        // 7. Accel + Invert + reset card
        LinearLayout optCard = makeCard();
        accelSwitch = makeSwitchRow(optCard, "快滑惯性加速 (三星手感)", (btn, isChecked) -> {
            if (updatingUi) return;
            accel = isChecked;
            pushCurrentConfig();
        });
        invertSwitch = makeSwitchRow(optCard, "反转滚动方向", (btn, isChecked) -> {
            if (updatingUi) return;
            invert = isChecked;
            pushCurrentConfig();
        });
        Button btnReset = makeChipButton("恢复默认设置", v -> sendDaemonCommand("RESET", true));
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.topMargin = dp(8);
        optCard.addView(btnReset, rlp);
        root.addView(optCard);

        // 8. Built-in scroll test list
        LinearLayout testCard = makeCard();
        TextView testTitle = makeLabel("右侧表圈实时滚动测试区", 12f, COL_ACCENT, true);
        testTitle.setGravity(Gravity.CENTER);
        testCard.addView(testTitle);
        for (int i = 1; i <= 10; i++) {
            TextView row = makeLabel(
                    String.format(Locale.US, "测试行 %02d  ·  滑右边缘感受速度", i),
                    11.5f, (i % 2 == 0) ? COL_TEXT : COL_SUBTEXT, false);
            row.setGravity(Gravity.CENTER);
            row.setPadding(dp(4), dp(8), dp(4), dp(8));
            if (i % 2 == 0) {
                row.setBackground(roundBg(0xFF1B2432, 0, 8));
            }
            LinearLayout.LayoutParams ilp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            ilp.topMargin = dp(4);
            testCard.addView(row, ilp);
        }
        root.addView(testCard);

        return sv;
    }

    private void pushCurrentConfig() {
        String cmd = String.format(
                Locale.US,
                "SET enabled=%d mode=%s sens=%d right_only=%d arc_min=%d arc_max=%d invert=%d accel=%d",
                enabled ? 1 : 0, mode, sensitivity,
                rightOnly ? 1 : 0, arcMin, arcMax, invert ? 1 : 0, accel ? 1 : 0);
        refreshUi();
        sendDaemonCommand(cmd, true);
    }

    private void sendDaemonCommand(final String cmd, final boolean updateControls) {
        ioExec.execute(() -> {
            String reply = null;
            DatagramSocket sock = null;
            try {
                sock = new DatagramSocket();
                sock.setSoTimeout(UDP_TIMEOUT_MS);
                byte[] tx = (cmd + "\n").getBytes(StandardCharsets.UTF_8);
                DatagramPacket out = new DatagramPacket(
                        tx, tx.length, InetAddress.getByName(DAEMON_HOST), DAEMON_PORT);
                sock.send(out);

                byte[] rx = new byte[512];
                DatagramPacket in = new DatagramPacket(rx, rx.length);
                sock.receive(in);
                reply = new String(in.getData(), 0, in.getLength(), StandardCharsets.UTF_8).trim();
            } catch (Exception ignored) {
                reply = null;
            } finally {
                if (sock != null) {
                    sock.close();
                }
            }

            final String finalReply = reply;
            uiHandler.post(() -> applyDaemonReply(finalReply, updateControls));
        });
    }

    private void applyDaemonReply(String reply, boolean updateControls) {
        if (reply == null || !reply.startsWith("OK ")) {
            connected = false;
            refreshUi();
            return;
        }
        connected = true;
        Map<String, String> kv = new HashMap<>();
        String[] parts = reply.substring(3).trim().split("\\s+");
        for (String p : parts) {
            int eq = p.indexOf('=');
            if (eq > 0 && eq < p.length() - 1) {
                kv.put(p.substring(0, eq), p.substring(eq + 1));
            }
        }
        if (updateControls || !draggingSeek) {
            if (kv.containsKey("enabled")) enabled = parseInt(kv.get("enabled"), 1) != 0;
            if (kv.containsKey("mode")) mode = kv.get("mode");
            if (kv.containsKey("sens") && !draggingSeek) {
                sensitivity = Math.max(1, Math.min(100, parseInt(kv.get("sens"), 55)));
            }
            if (kv.containsKey("right_only")) rightOnly = parseInt(kv.get("right_only"), 1) != 0;
            if (kv.containsKey("arc_min")) arcMin = parseInt(kv.get("arc_min"), 0);
            if (kv.containsKey("arc_max")) arcMax = parseInt(kv.get("arc_max"), 30);
            if (kv.containsKey("invert")) invert = parseInt(kv.get("invert"), 0) != 0;
            if (kv.containsKey("accel")) accel = parseInt(kv.get("accel"), 1) != 0;
        }
        if (kv.containsKey("angle")) lastAngle = parseInt(kv.get("angle"), -1);
        if (kv.containsKey("total")) totalEvents = parseLong(kv.get("total"), 0L);
        if (kv.containsKey("passed")) passedEvents = parseLong(kv.get("passed"), 0L);
        if (kv.containsKey("filtered")) filteredEvents = parseLong(kv.get("filtered"), 0L);
        if (kv.containsKey("grabbed")) grabbed = parseInt(kv.get("grabbed"), 0);

        refreshUi();
    }

    private void updateSensLabel() {
        if ("rotary".equals(mode)) {
            int counts = 100 + (sensitivity * 460) / 100;
            int px = Math.round(counts * 0.265625f);
            sensValueText.setText(String.format(
                    Locale.US, "灵敏度: %d (每格约 %dpx · %d 脉冲)", sensitivity, px, counts));
        } else {
            int px = 21 + (sensitivity * 111) / 100;
            sensValueText.setText(String.format(
                    Locale.US, "灵敏度: %d (每格约 %dpx 滑动)", sensitivity, px));
        }
    }

    private void styleToggleButton(Button btn, boolean active) {
        if (active) {
            btn.setBackground(roundBg(COL_ACCENT_DARK, COL_ACCENT, 10));
            btn.setTextColor(COL_TEXT);
        } else {
            btn.setBackground(roundBg(COL_BTN_OFF, COL_CARD_STROKE, 10));
            btn.setTextColor(COL_SUBTEXT);
        }
    }

    private String formatClockHour(int angle) {
        if (angle < 0 || angle > 59) return "--";
        float hour = angle / 5.0f;
        if (hour < 0.05f) hour = 12.0f;
        return String.format(Locale.US, "%.1f点 (%d/60)", hour, angle);
    }

    private void refreshUi() {
        updatingUi = true;
        try {
            if (!connected) {
                statusBadge.setText("未连接守护进程 (需 v0.3.7)");
                statusBadge.setBackground(roundBg(COL_WARN, 0, 12));
            } else if (grabbed == 1) {
                statusBadge.setText("已连接 · 三星调教已接管");
                statusBadge.setBackground(roundBg(COL_OK, 0, 12));
            } else {
                statusBadge.setText("已连接 · 等待表圈设备");
                statusBadge.setBackground(roundBg(COL_ACCENT_DARK, COL_ACCENT, 12));
            }

            if (lastAngle >= 0) {
                telemetryText.setText(String.format(
                        Locale.US, "当前位置: %s\n生效 %d · 拦截 %d (总 %d)",
                        formatClockHour(lastAngle), passedEvents, filteredEvents, totalEvents));
            } else {
                telemetryText.setText(String.format(
                        Locale.US, "滑动右侧边缘查看实时位置\n生效 %d · 拦截 %d",
                        passedEvents, filteredEvents));
            }

            enableSwitch.setChecked(enabled);
            boolean isRotary = "rotary".equals(mode);
            styleToggleButton(btnModeRotary, isRotary);
            styleToggleButton(btnModeTouch, !isRotary);
            modeHintText.setText(isRotary
                    ? "120Hz 原生光学表冠脉冲 + 原厂触感反馈，顺滑不跳屏"
                    : "中轴触控模拟，适合极少数不支持表冠的第三方应用");

            if (!draggingSeek) {
                sensSeekBar.setProgress(Math.max(0, Math.min(99, sensitivity - 1)));
            }
            updateSensLabel();

            rightOnlySwitch.setChecked(rightOnly);
            if (!rightOnly) {
                arcSummaryText.setText("当前范围: 全圈 360° 均响应");
            } else {
                arcSummaryText.setText(String.format(
                        Locale.US, "当前有效弧段: %s ~ %s (左侧误触自动屏蔽)",
                        formatClockHour(arcMin), formatClockHour(arcMax)));
            }
            styleToggleButton(btnArcHalf, rightOnly && arcMin == 0 && arcMax == 30);
            styleToggleButton(btnArcTight, rightOnly && arcMin == 5 && arcMax == 25);
            styleToggleButton(btnArcFull, !rightOnly);

            accelSwitch.setChecked(accel);
            invertSwitch.setChecked(invert);
        } finally {
            updatingUi = false;
        }
    }

    private static int parseInt(String s, int def) {
        if (s == null) return def;
        try {
            return Integer.parseInt(s);
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static long parseLong(String s, long def) {
        if (s == null) return def;
        try {
            return Long.parseLong(s);
        } catch (NumberFormatException e) {
            return def;
        }
    }
}
