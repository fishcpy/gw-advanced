package com.gwadvanced.logrecorder;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FilenameFilter;
import java.util.Arrays;
import java.util.Comparator;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Circular Wear UI for WatchLogRecorder ("日志录制").
 * One-tap Start/Stop full operation + screenshot + system logcat/dmesg/dumpsys recording
 * saved directly into this app's data directory (/data/data/com.gwadvanced.logrecorder/files/sessions/).
 */
public final class MainActivity extends Activity {
    private final Handler mUi = new Handler(Looper.getMainLooper());
    private final ExecutorService mBg = Executors.newSingleThreadExecutor();

    private volatile boolean mHasRoot = false;
    private volatile boolean mCheckingRoot = false;
    private boolean mCaptureShots = true;

    private TextView mTvRootBadge;
    private TextView mBtnMainRecord;
    private TextView mTvLiveStats;
    private TextView mTvStatus;
    private TextView mBtnManualMark;
    private TextView mBtnToggleShots;
    private TextView mTvSessions;
    private TextView mBtnExportSdcard;
    private TextView mBtnCleanOld;

    private final Runnable mTicker = new Runnable() {
        @Override
        public void run() {
            refreshUiState();
            mUi.postDelayed(this, 800L);
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mCaptureShots = RecorderService.sCaptureScreenshots;
        buildWatchUi();
        checkRootAsync(false);
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshUiState();
        refreshSessionsList();
        mUi.removeCallbacks(mTicker);
        mUi.post(mTicker);
    }

    @Override
    protected void onPause() {
        super.onPause();
        mUi.removeCallbacks(mTicker);
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        mBg.shutdownNow();
    }

    private int dp(int v) {
        return Math.round(TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable pillBg(int fillColor, int strokeColor, int radiusDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setShape(GradientDrawable.RECTANGLE);
        gd.setCornerRadius(dp(radiusDp));
        gd.setColor(fillColor);
        if (strokeColor != 0) {
            gd.setStroke(dp(1), strokeColor);
        }
        return gd;
    }

    private TextView makeButton(String text, int bgColor, int strokeColor, int textSp) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextColor(Color.WHITE);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, textSp);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setGravity(Gravity.CENTER);
        tv.setBackground(pillBg(bgColor, strokeColor, 22));
        tv.setPadding(dp(12), dp(9), dp(12), dp(9));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(7);
        tv.setLayoutParams(lp);
        return tv;
    }

    private void buildWatchUi() {
        ScrollView sv = new ScrollView(this);
        sv.setBackgroundColor(Color.BLACK);
        sv.setFillViewport(true);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setGravity(Gravity.CENTER_HORIZONTAL);
        root.setPadding(dp(24), dp(22), dp(24), dp(42));
        sv.addView(root);

        TextView title = new TextView(this);
        title.setText("操作日志录制");
        title.setTextColor(Color.WHITE);
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        title.setGravity(Gravity.CENTER);
        root.addView(title);

        mTvRootBadge = makeButton("Root: 检测中...", 0xFF1F2937, 0xFF475569, 12);
        mTvRootBadge.setPadding(dp(10), dp(5), dp(10), dp(5));
        mTvRootBadge.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                checkRootAsync(true);
            }
        });
        root.addView(mTvRootBadge);

        mBtnMainRecord = makeButton("● 开始记录", 0xFF059669, 0xFF34D399, 15);
        mBtnMainRecord.setPadding(dp(14), dp(12), dp(14), dp(12));
        mBtnMainRecord.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                onMainRecordClicked();
            }
        });
        root.addView(mBtnMainRecord);

        mTvLiveStats = new TextView(this);
        mTvLiveStats.setTextColor(0xFF93C5FD);
        mTvLiveStats.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        mTvLiveStats.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams statsLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        statsLp.topMargin = dp(6);
        mTvLiveStats.setLayoutParams(statsLp);
        root.addView(mTvLiveStats);

        mTvStatus = new TextView(this);
        mTvStatus.setTextColor(0xFFCBD5E1);
        mTvStatus.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        mTvStatus.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams stLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        stLp.topMargin = dp(3);
        mTvStatus.setLayoutParams(stLp);
        root.addView(mTvStatus);

        mBtnManualMark = makeButton("＋ 手动打标并截图", 0xFF1D4ED8, 0xFF60A5FA, 13);
        mBtnManualMark.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (!RecorderService.sRecording) return;
                Intent it = new Intent(MainActivity.this, RecorderService.class);
                it.setAction(RecorderService.ACTION_MARK);
                startService(it);
                Toast.makeText(MainActivity.this, "已触发打标截图", Toast.LENGTH_SHORT).show();
            }
        });
        root.addView(mBtnManualMark);

        mBtnToggleShots = makeButton("附加操作截图: 开", 0xFF1E293B, 0xFF38BDF8, 12);
        mBtnToggleShots.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                mCaptureShots = !mCaptureShots;
                RecorderService.sCaptureScreenshots = mCaptureShots;
                refreshUiState();
            }
        });
        root.addView(mBtnToggleShots);

        TextView pathNote = new TextView(this);
        pathNote.setText("存储: " + RecorderService.getSessionsRoot(this).getAbsolutePath());
        pathNote.setTextColor(0xFF94A3B8);
        pathNote.setTextSize(TypedValue.COMPLEX_UNIT_SP, 10);
        pathNote.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams pLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        pLp.topMargin = dp(10);
        pathNote.setLayoutParams(pLp);
        root.addView(pathNote);

        mTvSessions = new TextView(this);
        mTvSessions.setTextColor(0xFFE2E8F0);
        mTvSessions.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11);
        mTvSessions.setBackground(pillBg(0xFF111827, 0xFF334155, 14));
        mTvSessions.setPadding(dp(10), dp(8), dp(10), dp(8));
        LinearLayout.LayoutParams sLp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        sLp.topMargin = dp(6);
        mTvSessions.setLayoutParams(sLp);
        root.addView(mTvSessions);

        mBtnExportSdcard = makeButton("导出最新包到 /sdcard", 0xFF0F766E, 0xFF2DD4BF, 12);
        mBtnExportSdcard.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                exportLatestToSdcard();
            }
        });
        root.addView(mBtnExportSdcard);

        mBtnCleanOld = makeButton("清理旧记录 (保留最新)", 0xFF374151, 0xFF6B7280, 12);
        mBtnCleanOld.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                cleanOlderSessions();
            }
        });
        root.addView(mBtnCleanOld);

        setContentView(sv);
    }

    private void checkRootAsync(final boolean userInitiated) {
        if (mCheckingRoot) return;
        mCheckingRoot = true;
        mTvRootBadge.setText("Root: 申请/检测中...");
        mBg.execute(new Runnable() {
            @Override
            public void run() {
                final boolean ok = RootShell.checkOrRequestRoot();
                mHasRoot = ok;
                mCheckingRoot = false;
                mUi.post(new Runnable() {
                    @Override
                    public void run() {
                        refreshUiState();
                        if (userInitiated) {
                            Toast.makeText(MainActivity.this,
                                ok ? "Root 超级权限已授权" : "未获得 Root 权限，请在 BakaSU 中允许",
                                Toast.LENGTH_SHORT).show();
                        }
                    }
                });
            }
        });
    }

    private void onMainRecordClicked() {
        if (RecorderService.sPacking) return;
        if (RecorderService.sRecording) {
            Intent stop = new Intent(this, RecorderService.class);
            stop.setAction(RecorderService.ACTION_STOP);
            startService(stop);
            refreshUiState();
            return;
        }
        if (!mHasRoot) {
            mTvStatus.setText("正在申请 Root 权限...");
            mBg.execute(new Runnable() {
                @Override
                public void run() {
                    final boolean ok = RootShell.checkOrRequestRoot();
                    mHasRoot = ok;
                    mUi.post(new Runnable() {
                        @Override
                        public void run() {
                            if (!ok) {
                                Toast.makeText(MainActivity.this,
                                    "需要 Root 权限才能抓取操作/截图/系统日志",
                                    Toast.LENGTH_LONG).show();
                                refreshUiState();
                                return;
                            }
                            launchRecorderService();
                        }
                    });
                }
            });
        } else {
            launchRecorderService();
        }
    }

    private void launchRecorderService() {
        Intent start = new Intent(this, RecorderService.class);
        start.setAction(RecorderService.ACTION_START);
        start.putExtra(RecorderService.EXTRA_CAPTURE_SCREENSHOTS, mCaptureShots);
        if (Build.VERSION.SDK_INT >= 26) {
            startForegroundService(start);
        } else {
            startService(start);
        }
        Toast.makeText(this, "已开始后台录制，可直接切去操作其他应用", Toast.LENGTH_SHORT).show();
        refreshUiState();
    }

    private void refreshUiState() {
        if (mCheckingRoot) {
            mTvRootBadge.setText("Root: 申请/检测中...");
            mTvRootBadge.setBackground(pillBg(0xFF1F2937, 0xFF64748B, 20));
        } else if (mHasRoot) {
            mTvRootBadge.setText("Root: 已授权 (su)");
            mTvRootBadge.setBackground(pillBg(0xFF064E3B, 0xFF10B981, 20));
        } else {
            mTvRootBadge.setText("Root: 未授权 (点击申请)");
            mTvRootBadge.setBackground(pillBg(0xFF78350F, 0xFFF59E0B, 20));
        }

        if (RecorderService.sPacking) {
            mBtnMainRecord.setText("正在打包保存...");
            mBtnMainRecord.setBackground(pillBg(0xFF475569, 0xFF94A3B8, 22));
            mBtnManualMark.setVisibility(View.GONE);
        } else if (RecorderService.sRecording) {
            mBtnMainRecord.setText("■ 停止并打包");
            mBtnMainRecord.setBackground(pillBg(0xFFDC2626, 0xFFF87171, 22));
            mBtnManualMark.setVisibility(View.VISIBLE);
            long sec = Math.max(0L, (SystemClock.elapsedRealtime() - RecorderService.sStartElapsedMs) / 1000L);
            mTvLiveStats.setText(String.format(Locale.US,
                "时长 %02d:%02d | 事件 %d | 截图 %d",
                sec / 60L, sec % 60L,
                RecorderService.sInputEventCount.get(),
                RecorderService.sScreenshotCount.get()));
        } else {
            mBtnMainRecord.setText("● 开始记录");
            mBtnMainRecord.setBackground(pillBg(0xFF059669, 0xFF34D399, 22));
            mBtnManualMark.setVisibility(View.GONE);
            mTvLiveStats.setText("点击开始后可按上键/切应用自由复现问题");
        }

        mTvStatus.setText(RecorderService.sStatusMessage);
        mBtnToggleShots.setText(mCaptureShots ? "附加操作截图: 开" : "附加操作截图: 关");
        mBtnToggleShots.setBackground(pillBg(
            mCaptureShots ? 0xFF0C4A6E : 0xFF1F2937,
            mCaptureShots ? 0xFF38BDF8 : 0xFF475569, 22));

        if (!RecorderService.sRecording && !RecorderService.sPacking) {
            refreshSessionsList();
        }
    }

    private File[] listArchives() {
        File dir = RecorderService.getSessionsRoot(this);
        File[] files = dir.listFiles(new FilenameFilter() {
            @Override
            public boolean accept(File d, String name) {
                return name.endsWith(".tar.gz");
            }
        });
        if (files == null) return new File[0];
        Arrays.sort(files, new Comparator<File>() {
            @Override
            public int compare(File a, File b) {
                return Long.compare(b.lastModified(), a.lastModified());
            }
        });
        return files;
    }

    private void refreshSessionsList() {
        File[] archives = listArchives();
        if (archives.length == 0) {
            mTvSessions.setText("暂无已录制日志包");
            return;
        }
        StringBuilder sb = new StringBuilder();
        sb.append("最近录制 (共 ").append(archives.length).append(" 个):\n");
        int show = Math.min(4, archives.length);
        for (int i = 0; i < show; i++) {
            File f = archives[i];
            long kb = Math.max(1L, f.length() / 1024L);
            sb.append("• ").append(f.getName()).append(" (").append(kb).append(" KB)");
            if (i + 1 < show) sb.append('\n');
        }
        mTvSessions.setText(sb.toString());
    }

    private void exportLatestToSdcard() {
        File[] archives = listArchives();
        if (archives.length == 0) {
            Toast.makeText(this, "暂无可导出的日志包", Toast.LENGTH_SHORT).show();
            return;
        }
        final File latest = archives[0];
        mBg.execute(new Runnable() {
            @Override
            public void run() {
                final String dstDir = "/sdcard/WatchLogRecorder";
                final String dstFile = dstDir + "/" + latest.getName();
                String cmd = "mkdir -p " + dstDir + " && cp -f "
                    + RootShell.shellQuote(latest.getAbsolutePath()) + " "
                    + RootShell.shellQuote(dstFile) + " && chmod 0644 "
                    + RootShell.shellQuote(dstFile);
                final RootShell.ExecResult r = RootShell.execRoot(cmd, 10000L);
                mUi.post(new Runnable() {
                    @Override
                    public void run() {
                        if (r.exitCode == 0) {
                            RecorderService.sStatusMessage = "已导出: " + dstFile;
                            Toast.makeText(MainActivity.this, "已导出到 " + dstFile, Toast.LENGTH_LONG).show();
                        } else {
                            Toast.makeText(MainActivity.this, "导出失败: " + r.stderr, Toast.LENGTH_SHORT).show();
                        }
                        refreshUiState();
                    }
                });
            }
        });
    }

    private void cleanOlderSessions() {
        if (RecorderService.sRecording || RecorderService.sPacking) {
            Toast.makeText(this, "录制中无法清理", Toast.LENGTH_SHORT).show();
            return;
        }
        mBg.execute(new Runnable() {
            @Override
            public void run() {
                File root = RecorderService.getSessionsRoot(MainActivity.this);
                File[] archives = listArchives();
                String keepArchive = (archives.length > 0) ? archives[0].getName() : "";
                String keepDir = keepArchive.endsWith(".tar.gz")
                    ? keepArchive.substring(0, keepArchive.length() - 7) : "";
                int removed = 0;
                File[] all = root.listFiles();
                if (all != null) {
                    for (File f : all) {
                        String n = f.getName();
                        if (n.equals(keepArchive) || n.equals(keepDir)) continue;
                        deleteRecursive(f);
                        removed++;
                    }
                }
                final int count = removed;
                mUi.post(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(MainActivity.this,
                            count > 0 ? ("已清理 " + count + " 项旧日志") : "没有可清理的旧日志",
                            Toast.LENGTH_SHORT).show();
                        refreshSessionsList();
                    }
                });
            }
        });
    }

    private static void deleteRecursive(File f) {
        if (f.isDirectory()) {
            File[] children = f.listFiles();
            if (children != null) {
                for (File c : children) deleteRecursive(c);
            }
        }
        f.delete();
    }
}
