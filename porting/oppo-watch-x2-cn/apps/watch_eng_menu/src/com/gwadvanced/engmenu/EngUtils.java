package com.gwadvanced.engmenu;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Shared UI helpers, root shell execution, and smart Activity launcher for WatchEngMenu.
 *
 * Launching non-exported or signature-protected OPPO engineering activities automatically
 * falls back to `su -c am start --user 0 -n <pkg>/<cls>` so every menu entry opens with one tap.
 */
final class EngUtils {
    static final int COL_BG = 0xFF000000;
    static final int COL_CARD = 0xFF141B24;
    static final int COL_CARD_STROKE = 0xFF233042;
    static final int COL_ACCENT = 0xFF38BDF8;
    static final int COL_ACCENT_DARK = 0xFF0C4A6E;
    static final int COL_OK = 0xFF10B981;
    static final int COL_WARN = 0xFFF59E0B;
    static final int COL_ERR = 0xFFEF4444;
    static final int COL_BTN = 0xFF1E293B;
    static final int COL_TEXT = 0xFFF8FAFC;
    static final int COL_SUBTEXT = 0xFF94A3B8;

    private static final ExecutorService EXEC = Executors.newSingleThreadExecutor();
    private static final Handler UI = new Handler(Looper.getMainLooper());

    private EngUtils() {}

    static int dp(Context ctx, int v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, ctx.getResources().getDisplayMetrics()));
    }

    static GradientDrawable roundBg(Context ctx, int fillColor, int strokeColor, int radiusDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(dp(ctx, radiusDp));
        if (strokeColor != 0) {
            gd.setStroke(dp(ctx, 1), strokeColor);
        }
        return gd;
    }

    static LinearLayout makeCard(Context ctx) {
        LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundBg(ctx, COL_CARD, COL_CARD_STROKE, 14));
        card.setPadding(dp(ctx, 11), dp(ctx, 9), dp(ctx, 11), dp(ctx, 9));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(ctx, 8);
        card.setLayoutParams(lp);
        return card;
    }

    static TextView makeLabel(Context ctx, String text, float sp, int color, boolean bold) {
        TextView tv = new TextView(ctx);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        if (bold) {
            tv.setTypeface(Typeface.DEFAULT_BOLD);
        }
        return tv;
    }

    static Button makeMenuButton(Context ctx, String title, String subtitle,
                                 int bgColor, int strokeColor, android.view.View.OnClickListener l) {
        Button b = new Button(ctx);
        b.setAllCaps(false);
        b.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        b.setText(subtitle == null || subtitle.isEmpty() ? title : (title + "\n" + subtitle));
        b.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f);
        b.setTextColor(COL_TEXT);
        b.setPadding(dp(ctx, 10), dp(ctx, 7), dp(ctx, 10), dp(ctx, 7));
        b.setMinHeight(dp(ctx, 38));
        b.setMinimumHeight(dp(ctx, 38));
        b.setBackground(roundBg(ctx, bgColor, strokeColor, 10));
        b.setOnClickListener(l);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(ctx, 5);
        b.setLayoutParams(lp);
        return b;
    }

    static String readFirstLine(String path) {
        File f = new File(path);
        if (!f.exists() || !f.canRead()) return null;
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(f), StandardCharsets.UTF_8))) {
            String line = br.readLine();
            return line == null ? "" : line.trim();
        } catch (Exception e) {
            return null;
        }
    }

    static String runRootCommand(String cmd) {
        Process p = null;
        try {
            p = new ProcessBuilder("su", "-c", cmd).redirectErrorStream(true).start();
            StringBuilder sb = new StringBuilder();
            try (BufferedReader br = new BufferedReader(
                    new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                String line;
                int lines = 0;
                while ((line = br.readLine()) != null && lines < 64) {
                    if (sb.length() > 0) sb.append('\n');
                    sb.append(line);
                    lines++;
                }
            }
            p.waitFor();
            return sb.toString().trim();
        } catch (Exception e) {
            return "ERR: " + e.getMessage();
        } finally {
            if (p != null) {
                try { p.destroy(); } catch (Exception ignored) {}
            }
        }
    }

    static boolean hasRoot() {
        String out = runRootCommand("id -u");
        return "0".equals(out);
    }

    static boolean isPackageInstalled(Context ctx, String pkg) {
        try {
            ctx.getPackageManager().getPackageInfo(pkg, 0);
            return true;
        } catch (PackageManager.NameNotFoundException e) {
            return false;
        }
    }

    static String sanitizeShellToken(String s) {
        if (s == null) return "";
        StringBuilder out = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '$' || c == '-' || c == '/') {
                out.append(c);
            }
        }
        return out.toString();
    }

    static void launchComponent(final Activity act, final String label,
                                final String pkg, final String cls) {
        final String fullCls = (cls != null && cls.startsWith(".")) ? (pkg + cls) : cls;
        try {
            Intent intent;
            if (fullCls == null || fullCls.isEmpty()) {
                intent = act.getPackageManager().getLaunchIntentForPackage(pkg);
                if (intent == null) {
                    throw new SecurityException("no launcher intent");
                }
            } else {
                intent = new Intent();
                intent.setComponent(new ComponentName(pkg, fullCls));
            }
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            act.startActivity(intent);
            return;
        } catch (Exception ignored) {
            // Fall through to root `am start` for non-exported / signature-protected activities
        }

        final String safePkg = sanitizeShellToken(pkg);
        final String safeCls = sanitizeShellToken(fullCls);
        if (safePkg.isEmpty()) {
            Toast.makeText(act, "无效包名: " + label, Toast.LENGTH_SHORT).show();
            return;
        }
        Toast.makeText(act, "Root 启动: " + label, Toast.LENGTH_SHORT).show();
        EXEC.execute(() -> {
            final String cmd = safeCls.isEmpty()
                    ? ("monkey -p " + safePkg + " -c android.intent.category.LAUNCHER 1")
                    : ("am start --user 0 -n " + safePkg + "/" + safeCls);
            final String out = runRootCommand(cmd);
            final boolean ok = !out.contains("Error") && !out.contains("Exception") &&
                    !out.startsWith("ERR:");
            UI.post(() -> {
                if (!ok) {
                    String shortOut = out.length() > 90 ? out.substring(0, 90) : out;
                    Toast.makeText(act, "启动失败: " + (shortOut.isEmpty() ? label : shortOut),
                            Toast.LENGTH_LONG).show();
                }
            });
        });
    }

    static void launchAction(final Activity act, final String label, final String action) {
        try {
            Intent intent = new Intent(action);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            act.startActivity(intent);
        } catch (Exception e) {
            final String safeAct = sanitizeShellToken(action);
            EXEC.execute(() -> {
                final String out = runRootCommand("am start --user 0 -a " + safeAct);
                final boolean ok = !out.contains("Error") && !out.contains("Exception") &&
                        !out.startsWith("ERR:");
                UI.post(() -> {
                    if (!ok) {
                        Toast.makeText(act, "无法打开 " + label, Toast.LENGTH_SHORT).show();
                    }
                });
            });
        }
    }

    static void runAsync(Runnable task) {
        EXEC.execute(task);
    }

    static void runUi(Runnable task) {
        UI.post(task);
    }
}
