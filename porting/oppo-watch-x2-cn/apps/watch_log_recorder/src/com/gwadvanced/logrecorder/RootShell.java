package com.gwadvanced.logrecorder;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;

/**
 * Lightweight Root (su / BakaSU / KernelSU) helper for WatchLogRecorder.
 */
public final class RootShell {
    private static final String[] SU_CANDIDATES = new String[] {
        "/system/bin/su",
        "/system/xbin/su",
        "/data/adb/ksu/bin/su",
        "/data/adb/ap/bin/su",
        "/vendor/bin/su",
        "/sbin/su",
        "su"
    };

    private RootShell() {}

    public static String findSuBinary() {
        for (String cand : SU_CANDIDATES) {
            if ("su".equals(cand)) return cand;
            File f = new File(cand);
            if (f.exists() && f.canExecute()) {
                return cand;
            }
        }
        return "su";
    }

    public static final class ExecResult {
        public final int exitCode;
        public final String stdout;
        public final String stderr;

        public ExecResult(int exitCode, String stdout, String stderr) {
            this.exitCode = exitCode;
            this.stdout = stdout;
            this.stderr = stderr;
        }
    }

    /**
     * Runs a single command via su -c (triggers BakaSU/KernelSU authorization dialog if needed).
     */
    public static ExecResult execRoot(String command, long timeoutMs) {
        String su = findSuBinary();
        Process proc = null;
        try {
            ProcessBuilder pb = new ProcessBuilder(su, "-c", command);
            proc = pb.start();
            StringBuilder out = new StringBuilder();
            StringBuilder err = new StringBuilder();
            final Process pRef = proc;
            final StringBuilder outRef = out;
            final StringBuilder errRef = err;
            Thread tOut = new Thread(new Runnable() {
                @Override
                public void run() {
                    readStream(pRef.getInputStream(), outRef);
                }
            }, "su-out");
            Thread tErr = new Thread(new Runnable() {
                @Override
                public void run() {
                    readStream(pRef.getErrorStream(), errRef);
                }
            }, "su-err");
            tOut.start();
            tErr.start();
            boolean finished = proc.waitFor(timeoutMs, TimeUnit.MILLISECONDS);
            if (!finished) {
                proc.destroyForcibly();
                tOut.join(300);
                tErr.join(300);
                return new ExecResult(-1, out.toString(), "timeout: " + err.toString());
            }
            tOut.join(500);
            tErr.join(500);
            return new ExecResult(proc.exitValue(), out.toString(), err.toString());
        } catch (Exception e) {
            if (proc != null) {
                try { proc.destroyForcibly(); } catch (Throwable ignored) {}
            }
            return new ExecResult(-1, "", e.getClass().getSimpleName() + ": " + e.getMessage());
        }
    }

    /**
     * Verifies or prompts superuser permission via `su -c id`.
     */
    public static boolean checkOrRequestRoot() {
        ExecResult r = execRoot("id", 15000L);
        return r.exitCode == 0 && r.stdout != null && r.stdout.contains("uid=0");
    }

    /**
     * Starts an interactive root shell process (`su`). Caller owns stdin/stdout/stderr lifecycle.
     */
    public static Process openRootShell() throws IOException {
        ProcessBuilder pb = new ProcessBuilder(findSuBinary());
        pb.redirectErrorStream(true);
        return pb.start();
    }

    public static void writeCommand(Process proc, String cmd) throws IOException {
        OutputStream os = proc.getOutputStream();
        os.write((cmd + "\n").getBytes(StandardCharsets.UTF_8));
        os.flush();
    }

    public static String shellQuote(String s) {
        if (s == null) return "''";
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }

    private static void readStream(java.io.InputStream is, StringBuilder sb) {
        try (BufferedReader br = new BufferedReader(new InputStreamReader(is, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                if (sb.length() < 262144) {
                    sb.append(line).append('\n');
                }
            }
        } catch (IOException ignored) {
        }
    }
}
