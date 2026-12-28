package com.gwadvanced.engmenu;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

/**
 * WatchEngMenu ("工程菜单") — All-in-one Wear launcher for OPPO Watch X2 engineering,
 * factory/MMI, RF, LogKit, Android hidden menus, dynamic Activity scanner, and live
 * SM-L705F hardware/power/vibrator diagnostics.
 */
public class MainActivity extends Activity {

    private static final class Entry {
        final String title;
        final String subtitle;
        final String pkg;
        final String cls;
        final String action;

        Entry(String title, String subtitle, String pkg, String cls) {
            this.title = title;
            this.subtitle = subtitle;
            this.pkg = pkg;
            this.cls = cls;
            this.action = null;
        }

        static Entry forAction(String title, String subtitle, String action) {
            return new Entry(title, subtitle, null, null, action);
        }

        private Entry(String title, String subtitle, String pkg, String cls, String action) {
            this.title = title;
            this.subtitle = subtitle;
            this.pkg = pkg;
            this.cls = cls;
            this.action = action;
        }
    }

    private TextView rootBadge;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(buildUi());
        probeRootAsync();
    }

    private void probeRootAsync() {
        EngUtils.runAsync(() -> {
            final boolean ok = EngUtils.hasRoot();
            EngUtils.runUi(() -> {
                if (ok) {
                    rootBadge.setText("Root 就绪 · 支持全部隐藏工程菜单");
                    rootBadge.setBackground(EngUtils.roundBg(this, EngUtils.COL_OK, 0, 12));
                } else {
                    rootBadge.setText("无 Root · 仅可打开公开入口");
                    rootBadge.setBackground(EngUtils.roundBg(this, EngUtils.COL_WARN, 0, 12));
                }
            });
        });
    }

    private void addSection(LinearLayout root, String sectionTitle, Entry[] entries) {
        LinearLayout card = EngUtils.makeCard(this);
        card.addView(EngUtils.makeLabel(this, sectionTitle, 12.5f, EngUtils.COL_ACCENT, true));
        for (final Entry e : entries) {
            boolean installed = (e.pkg == null) || EngUtils.isPackageInstalled(this, e.pkg);
            String sub = installed ? e.subtitle : (e.subtitle + " (未安装)");
            int bg = installed ? EngUtils.COL_BTN : 0xFF141820;
            card.addView(EngUtils.makeMenuButton(this, e.title, sub, bg, EngUtils.COL_CARD_STROKE, v -> {
                if (e.action != null) {
                    EngUtils.launchAction(this, e.title, e.action);
                } else {
                    EngUtils.launchComponent(this, e.title, e.pkg, e.cls);
                }
            }));
        }
        root.addView(card);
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

        TextView title = EngUtils.makeLabel(this, "工程菜单总控", 16f, EngUtils.COL_TEXT, true);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        rootBadge = EngUtils.makeLabel(this, "检测 Root 权限中...", 10.5f, EngUtils.COL_TEXT, true);
        rootBadge.setGravity(Gravity.CENTER);
        rootBadge.setPadding(EngUtils.dp(this, 10), EngUtils.dp(this, 3),
                EngUtils.dp(this, 10), EngUtils.dp(this, 3));
        rootBadge.setBackground(EngUtils.roundBg(this, EngUtils.COL_ACCENT_DARK, EngUtils.COL_ACCENT, 12));
        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        blp.topMargin = EngUtils.dp(this, 5);
        blp.bottomMargin = EngUtils.dp(this, 9);
        root.addView(rootBadge, blp);

        // 1. Built-in Live Hardware Diagnostics & Dynamic Activity Scanner
        LinearLayout builtInCard = EngUtils.makeCard(this);
        builtInCard.addView(EngUtils.makeLabel(this, "实时诊断 & 动态扫描", 12.5f, EngUtils.COL_OK, true));
        builtInCard.addView(EngUtils.makeMenuButton(
                this, "硬件 / 耗电 / 深睡 / 震动自检",
                "电池电流温度 · 唤醒源 · TSP · CS40L26 测震",
                EngUtils.COL_ACCENT_DARK, EngUtils.COL_ACCENT,
                v -> startActivity(new Intent(this, HwDiagActivity.class))));
        builtInCard.addView(EngUtils.makeMenuButton(
                this, "扫描本机全部工程 Activity",
                "动态枚举所有工程/工厂/射频/LogKit/隐藏页面",
                EngUtils.COL_ACCENT_DARK, EngUtils.COL_ACCENT,
                v -> startActivity(new Intent(this, ActivityScannerActivity.class))));
        root.addView(builtInCard);

        // 2. OPPO Engineering & Factory MMI (verified against HeyEngineerModeHuaQin.apk)
        addSection(root, "OPPO 工程与工厂测试", new Entry[]{
                new Entry("OPPO 工程模式主菜单", "HeyEngineerModeHuaQin MainActivity",
                        "com.oppo.engineermode", "com.oppo.engineermode.MainActivity"),
                new Entry("MMI 工厂整机测试", "自动/手动全硬件工厂检测",
                        "com.oppo.engineermode", "com.oppo.engineermode.MMIActivity"),
                new Entry("售后手动测试", "AfterSaleManualTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.aftersale.AfterSaleManualTest"),
                new Entry("设备综合自检", "DevicesSelfTestActivity",
                        "com.oppo.engineermode", "com.oppo.engineermode.autoaging.selftest.manualtest.DevicesSelfTestActivity"),
                new Entry("触控屏手动测试", "TouchScreen 划线/多点检测",
                        "com.oppo.engineermode", "com.oppo.engineermode.touchscreen.manualtest.TouchScreen"),
                new Entry("线性马达/震动测试", "OneshotTest (CS40L26 桥接)",
                        "com.oppo.engineermode", "com.oppo.engineermode.vibrator.manualtest.OneshotTest"),
                new Entry("震动自动测试", "ModelVibratorTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.diagnostic.autotest.ModelVibratorTest"),
                new Entry("NFC 硬件测试", "ModelNfcTestNew",
                        "com.oppo.engineermode", "com.oppo.engineermode.diagnostic.autotest.ModelNfcTestNew"),
                new Entry("电池与充电状态", "BatteryInfoShow",
                        "com.oppo.engineermode", "com.oppo.engineermode.charge.modeltest.BatteryInfoShow"),
                new Entry("屏幕色彩/坏点测试", "LCDColorTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.lcd.modeltest.LCDColorTest"),
                new Entry("屏幕背光测试", "ModelLcdBacklightTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.lights.modeltest.ModelLcdBacklightTest"),
                new Entry("PPG 心率光学反射测试", "PPGReflectiveTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.diagnostic.autotest.PPGReflectiveTest"),
                new Entry("重力/光线传感器测试", "GSensorTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.diagnostic.autotest.GSensorTest"),
                new Entry("光线传感器测试", "LightSensorTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.diagnostic.autotest.LightSensorTest"),
                new Entry("GPS 定位与搜星工具", "GpsToolsActivity",
                        "com.oppo.engineermode", "com.oppo.engineermode.gps.tools.GpsToolsActivity"),
                new Entry("音频/扬声器/麦克风测试", "Audio manualtest",
                        "com.oppo.engineermode", "com.oppo.engineermode.audio.manualtest.Audio"),
                new Entry("实体按键测试", "KeypadTest",
                        "com.oppo.engineermode", "com.oppo.engineermode.keyboad.modeltest.KeypadTest"),
                new Entry("软件与固件版本信息", "CheckSoftwareInfo",
                        "com.oppo.engineermode", "com.oppo.engineermode.CheckSoftwareInfo"),
        });

        // 3. RF / Network / BT / Wi-Fi / LogKit (verified against donor APKs)
        addSection(root, "射频 / 网络 / 日志工程", new Entry[]{
                new Entry("OPPO LogKit 日志工具", "系统/传感器/电池/蓝牙/NFC 日志",
                        "com.heytap.wearable.logkit", "com.heytap.wearable.logkit.main.OppoLogkitMainActivity"),
                new Entry("LogKit 系统状态监控", "RegularSystemStateActivity",
                        "com.heytap.wearable.logkit", "com.heytap.wearable.logkit.regular.RegularSystemStateActivity"),
                new Entry("网络工程信息", "HeyEngineerNetwork NetWorkInfo",
                        "com.oppo.engineermode.network", "com.oppo.engineermode.network.NetWorkInfo"),
                new Entry("网络制式与频段设置", "NetWorkSet / BandMode2",
                        "com.oppo.engineermode.network", "com.oppo.engineermode.network.networkset.NetWorkSet"),
                new Entry("蓝牙工程测试", "BTtestmode (BT / BLE)",
                        "com.oppo.bttestmode", "com.oppo.bttestmode.Main"),
                new Entry("Wi-Fi 射频测试", "WifiRfTest RfTest",
                        "com.oplus.wifitest", "com.oplus.wifitest.wifirf.RfTest"),
        });

        // 4. Android Hidden & System Engineering Menus
        addSection(root, "Android 隐藏系统菜单", new Entry[]{
                new Entry("测试信息 (*#*#4636#*#*)", "手机信息 / 电池 / 使用统计",
                        "com.android.settings", "com.android.settings.TestingSettings"),
                new Entry("无线电/基带信息 (RadioInfo)", "网络信号与 IMS 状态",
                        "com.android.settings", "com.android.settings.RadioInfo"),
                Entry.forAction("开发者选项", "ADB / 指针位置 / 渲染分析",
                        Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS),
                new Entry("DSU 加载器", "Dynamic System Updates",
                        "com.android.settings", "com.android.settings.development.DSULoader"),
                Entry.forAction("全部应用管理", "查看/强停/权限管理",
                        Settings.ACTION_APPLICATION_SETTINGS),
                new Entry("电池使用详情", "PowerUsageSummaryActivity",
                        "com.android.settings", "com.android.settings.Settings$PowerUsageSummaryActivity"),
                new Entry("系统设置主界面", "HeyTap SettingsMainActivity",
                        "com.android.settings", "com.android.settings.heytap.SettingsMainActivity"),
        });

        // 5. GW-Advanced Porting Tools
        addSection(root, "GW-Advanced 移植工具", new Entry[]{
                new Entry("表圈调节 (三星调教)", "灵敏度 / 弧段 / CS40L26 震动",
                        "com.gwadvanced.bezeltune", "com.gwadvanced.bezeltune.MainActivity"),
                new Entry("日志录制工具", "一键录制操作日志与截图",
                        "com.gwadvanced.logrecorder", "com.gwadvanced.logrecorder.MainActivity"),
                new Entry("BakaSU 权限管理", "内核 Root 授权管理",
                        "com.resukisu.resukisu", ""),
                new Entry("MT 管理器", "系统文件浏览与编辑",
                        "bin.mt.plus", ""),
                new Entry("返回键辅助", "WatchBackKey",
                        "com.gwadvanced.watchback", "com.gwadvanced.watchback.MainActivity"),
        });

        return sv;
    }
}
