package com.gwadvanced.engmenu;

import android.app.Activity;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * Dynamic PackageManager Activity Scanner inside WatchEngMenu.
 * Enumerates all installed engineering / factory / RF / LogKit / diagnostic / Settings
 * packages (or all installed packages on toggle) and launches any Activity directly or via Root.
 */
public class ActivityScannerActivity extends Activity {

    private LinearLayout listContainer;
    private TextView headerText;
    private Button btnToggleAll;
    private boolean showAllPackages = false;
    private String selectedPkg = null;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        loadPackages();
    }

    @Override
    public void onBackPressed() {
        if (selectedPkg != null) {
            selectedPkg = null;
            loadPackages();
            return;
        }
        super.onBackPressed();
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

        headerText = EngUtils.makeLabel(this, "扫描工程应用...", 14.5f, EngUtils.COL_TEXT, true);
        headerText.setGravity(Gravity.CENTER);
        root.addView(headerText);

        btnToggleAll = EngUtils.makeMenuButton(
                this, "切换：显示全部系统应用", "当前仅显示工程/测试/射频/设置包",
                EngUtils.COL_ACCENT_DARK, EngUtils.COL_ACCENT, v -> {
                    if (selectedPkg != null) {
                        selectedPkg = null;
                    } else {
                        showAllPackages = !showAllPackages;
                    }
                    loadPackages();
                });
        root.addView(btnToggleAll);

        listContainer = new LinearLayout(this);
        listContainer.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = EngUtils.dp(this, 6);
        root.addView(listContainer, lp);

        return sv;
    }

    private static boolean isEngineeringPackage(String pkg) {
        String p = pkg.toLowerCase(Locale.US);
        return p.contains("engineer") || p.contains("test") || p.contains("logkit") ||
                p.contains("factory") || p.contains("diag") || p.contains("mmi") ||
                p.contains("debug") || p.contains("gwadvanced") ||
                p.equals("com.android.settings") || p.equals("com.android.phone") ||
                p.equals("com.heytap.wearable.oobe");
    }

    private void loadPackages() {
        listContainer.removeAllViews();
        headerText.setText(showAllPackages ? "全部系统应用 (按包浏览)" : "工程 / 测试 / 设置包");
        btnToggleAll.setText(showAllPackages
                ? "切回：仅看工程/测试/设置包"
                : "切换：显示本机全部应用");

        EngUtils.runAsync(() -> {
            PackageManager pm = getPackageManager();
            List<PackageInfo> pkgs = pm.getInstalledPackages(PackageManager.GET_ACTIVITIES);
            final List<PackageInfo> filtered = new ArrayList<>();
            for (PackageInfo pi : pkgs) {
                if (pi.activities == null || pi.activities.length == 0) continue;
                if (showAllPackages || isEngineeringPackage(pi.packageName)) {
                    filtered.add(pi);
                }
            }
            Collections.sort(filtered, (a, b) -> a.packageName.compareTo(b.packageName));

            EngUtils.runUi(() -> {
                listContainer.removeAllViews();
                LinearLayout card = EngUtils.makeCard(this);
                card.addView(EngUtils.makeLabel(this,
                        String.format(Locale.US, "共发现 %d 个应用 (点击展开全部 Activity)", filtered.size()),
                        11f, EngUtils.COL_SUBTEXT, false));
                for (final PackageInfo pi : filtered) {
                    CharSequence appLabel = pi.applicationInfo != null
                            ? pm.getApplicationLabel(pi.applicationInfo) : pi.packageName;
                    String title = String.valueOf(appLabel);
                    String sub = String.format(Locale.US, "%s (%d 页)",
                            pi.packageName, pi.activities.length);
                    card.addView(EngUtils.makeMenuButton(this, title, sub,
                            EngUtils.COL_BTN, EngUtils.COL_CARD_STROKE,
                            v -> showPackageActivities(pi)));
                }
                listContainer.addView(card);
            });
        });
    }

    private void showPackageActivities(final PackageInfo pi) {
        selectedPkg = pi.packageName;
        headerText.setText(pi.packageName);
        btnToggleAll.setText("返回包列表");
        listContainer.removeAllViews();

        LinearLayout card = EngUtils.makeCard(this);
        ActivityInfo[] acts = pi.activities;
        if (acts == null || acts.length == 0) {
            card.addView(EngUtils.makeLabel(this, "无可用 Activity", 11.5f, EngUtils.COL_SUBTEXT, false));
            listContainer.addView(card);
            return;
        }
        List<ActivityInfo> sorted = new ArrayList<>(acts.length);
        Collections.addAll(sorted, acts);
        Collections.sort(sorted, (a, b) -> a.name.compareTo(b.name));

        card.addView(EngUtils.makeLabel(this,
                String.format(Locale.US, "共 %d 个 Activity (点击直接/Root 启动)", sorted.size()),
                11f, EngUtils.COL_SUBTEXT, false));
        for (final ActivityInfo ai : sorted) {
            String shortName = ai.name;
            int lastDot = shortName.lastIndexOf('.');
            if (lastDot >= 0 && lastDot + 1 < shortName.length()) {
                shortName = shortName.substring(lastDot + 1);
            }
            final String label = shortName;
            String tag = ai.exported ? "[公开] " : "[Root] ";
            card.addView(EngUtils.makeMenuButton(
                    this, label, tag + ai.name,
                    ai.exported ? EngUtils.COL_BTN : 0xFF1A2230,
                    ai.exported ? EngUtils.COL_CARD_STROKE : 0xFF334155,
                    v -> EngUtils.launchComponent(this, label, pi.packageName, ai.name)));
        }
        listContainer.addView(card);
    }
}
