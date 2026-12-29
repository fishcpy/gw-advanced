/*
 * GW-Advanced Virtual Bezel Enhancer Daemon (gw_bezel_daemon) v2
 * Target: OPPO Watch X2 (OWW251, Android 11) on Samsung Galaxy Watch Ultra (SM-L705F).
 *
 * Root-cause architecture (verified against SM-L705F stock detent_bezel.idc + framework-res.apk
 * vs OPPO Watch X2 A.319 framework-res.apk + framework.jar + HeyLauncher):
 *   1. SM-L705F stock "detent_bezel" emits EV_REL REL_WHEEL (+1 CW / -1 CCW) + EV_ABS ABS_MISC
 *      (0..59, ~30 detents/rev = 12 deg/detent). On Samsung stock, config_verticalScrollFactor is
 *      64.0 dp (~136 px/detent at 340 dpi).
 *   2. OPPO Watch X2 A.319 sets config_verticalScrollFactor = 0.125 dp (0.265625 px per AXIS_SCROLL
 *      unit — 512x smaller!) because OPPO's physical optical crown emits hundreds of micro-counts
 *      per scroll notch, and ScrollView / RecyclerView / HeyLauncher natively consume
 *      SOURCE_ROTARY_ENCODER + HapticScrollFeedbackProvider.
 *   3. Fast swipes on Zinitix ZTM730 jump ABS_MISC by 3..6 units while REL_WHEEL reports only +-1.
 *
 * What v2 provides:
 *   - Exclusively grabs "detent_bezel" (EVIOCGRAB) and filters to right semicircle [0..30] by default.
 *   - Default native ROTARY mode ("gw_bezel_rotary") with 512x OPPO scale compensation
 *     (100..560 micro-counts/detent -> ~28..149 px/detent), ABS_MISC dropped-detent recovery,
 *     Samsung-style velocity acceleration (1.0x slow precision -> up to 2.1x fast flick fling),
 *     instant direction-reversal cancellation, and smooth non-blocking 120Hz micro-step pacing.
 *   - Zero idle power drain: blocks on poll(pfds, nfds, -1) with zero CPU wakeups when idle.
 *   - Improved non-blocking TOUCH fallback mode ("gw_bezel_touch", touchSlop=9px matching OPPO 4dp)
 *     for rare third-party apps that ignore SOURCE_ROTARY_ENCODER.
 *   - Live zero-root UDP 127.0.0.1:47321 control + persistent /data/system/gw_bezel.conf (ver=2).
 */

#define LOG_TAG "gw-bezel-daemon"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <log/log.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

static constexpr uint16_t kControlPort = 47321;
static constexpr const char* kConfigPath = "/data/system/gw_bezel.conf";
static constexpr const char* kConfigTmpPath = "/data/system/gw_bezel.conf.tmp";
static constexpr const char* kBezelDevName = "detent_bezel";
static constexpr int kConfigVersion = 2;

static constexpr int kScreenW = 480;
static constexpr int kScreenH = 480;
static constexpr int kTouchCenterX = 240;
static constexpr int kTouchStartDownY = 390;
static constexpr int kTouchStartUpY = 90;
static constexpr int kTouchMinY = 56;
static constexpr int kTouchMaxY = 424;
static constexpr int kTouchSlopPx = 9;         // Matches OPPO A.319 4dp (~8.5px @ 340dpi)
static constexpr int64_t kTouchIdleReleaseMs = 150;
static constexpr int64_t kPacerIntervalMs = 8; // 125 Hz smooth optical-crown frame pacing
static constexpr int64_t kAngleTrackMaxGapMs = 180;
static constexpr int64_t kStreakMaxGapMs = 190;
static constexpr int64_t kBezelHapticMinGapMs = 34; // Samsung Watch Ultra detent tick min gap

static std::atomic<bool> gRunning{true};

static void handleSignal(int) {
    gRunning.store(false, std::memory_order_release);
}

static int64_t monotonicMs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

enum class BezelMode : int {
    TOUCH = 0,   // Global virtual touchscreen drag fallback
    ROTARY = 1,  // Native SOURCE_ROTARY_ENCODER optical-crown scaled (default, Samsung feel)
};

struct BezelConfig {
    int version = kConfigVersion;
    bool enabled = true;
    BezelMode mode = BezelMode::ROTARY;
    int sensitivity = 55;     // 1..100 (55 => ~353 counts => ~94px/detent; 85 => ~130px Samsung stock)
    bool rightOnly = true;    // Restrict to angular arc [arcMin..arcMax]
    int arcMin = 0;           // 0..59 (0 = 12 o'clock)
    int arcMax = 30;          // 0..59 (30 = 6 o'clock; right semicircle = 0..30)
    bool invert = false;      // False: CW (slide down right edge) scrolls list down
    bool accel = true;        // Samsung-style speed acceleration on rapid flicks
    bool haptic = true;       // Samsung One UI Watch CS40L26 detent haptic feedback
    int hapticStrength = 55;  // 1..100 (55 => crisp Watch Ultra detent tick)

    void clamp() {
        sensitivity = std::max(1, std::min(100, sensitivity));
        arcMin = ((arcMin % 60) + 60) % 60;
        arcMax = ((arcMax % 60) + 60) % 60;
        hapticStrength = std::max(1, std::min(100, hapticStrength));
    }

    const char* modeStr() const {
        return (mode == BezelMode::ROTARY) ? "rotary" : "touch";
    }
};

// Pure helper functions (also verified in --self-test)
static bool isAngleInArc(int angle, bool rightOnly, int arcMin, int arcMax) {
    if (!rightOnly) return true;
    if (angle < 0 || angle > 59) return false;
    if (arcMin <= arcMax) {
        return angle >= arcMin && angle <= arcMax;
    }
    return angle >= arcMin || angle <= arcMax;
}

// Signed shortest delta on the 0..59 clock ring -> [-30, +29]
static int wrapAngleDelta60(int prevAngle, int curAngle) {
    if (prevAngle < 0 || prevAngle > 59 || curAngle < 0 || curAngle > 59) {
        return 0;
    }
    int d = curAngle - prevAngle;
    if (d > 29) d -= 60;
    if (d < -30) d += 60;
    return d;
}

// Uniform 1:1 hardware detent mapping (v0.4.2):
// Do NOT amplify a single REL_WHEEL detent using noisy ZTM730 ABS_MISC jumps (previously 1..6x),
// which stacked with velocity scaling and tripped OPPO CrownAnim -12000px fling jumps.
static int computeEffectiveDetents(int wheelDelta, int /*prevAngle*/, int /*curAngle*/,
                                   int64_t /*dtMs*/, bool /*sameDir*/) {
    return static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(2, std::abs(static_cast<int64_t>(wheelDelta)))));
}

// Gentle, continuous speed curve (returns percentage 100..135).
// Slow precision clicks stay 1.00x; brisk continuous spins ramp linearly without cliff jumps.
static int computeVelocityScaleX100(bool accelEnabled, int64_t dtMs, int streak, int /*detents*/) {
    if (!accelEnabled || streak <= 1 || dtMs < 0 || dtMs > kStreakMaxGapMs) {
        return 100;
    }
    const int64_t clampedDt = std::max<int64_t>(30, std::min<int64_t>(160, dtMs));
    int scale = 100 + static_cast<int>(((160 - clampedDt) * 30) / 130);  // 100..130 linear
    if (streak >= 4) scale += 5;
    return std::min(135, scale);
}

// Samsung Watch Ultra CS40L26 speed-aware bezel detent intensity (ISehVibrator 1..10000).
// Slow precision clicks get full crisp tactile click; fast spins tighten slightly so ticks stay distinct.
static int computeBezelHapticIntensity(int hapticStrength, int64_t dtMs) {
    const int s = std::max(1, std::min(100, hapticStrength));
    const int base = 2200 + (s * 6800) / 100;  // 2268..9000 (default 55 => 5940)
    int pct = 100;
    if (dtMs >= 0 && dtMs < 60) {
        pct = 74;
    } else if (dtMs >= 60 && dtMs < 95) {
        pct = 88;
    }
    return std::max(1500, std::min(10000, (base * pct) / 100));
}

// OPPO Watch X2 A.319 config_verticalScrollFactor = 0.125 dp = 0.265625 px/count.
// Map sens 1..100 -> 104..560 micro-counts/detent (~28px..149px/detent; sens=55 => ~94px,
// sens=85 => ~130px matching Samsung SM-L705F stock 64dp = 136px).
static int computeRotaryCounts(int sensitivity) {
    int s = std::max(1, std::min(100, sensitivity));
    return 100 + (s * 460) / 100;
}

static int computeTouchStepPx(int sensitivity) {
    int s = std::max(1, std::min(100, sensitivity));
    // 22 px at sens=1, 82 px at sens=55, 132 px at sens=100
    return 21 + (s * 111) / 100;
}

static std::string serializeConfig(const BezelConfig& cfg) {
    char buf[352];
    std::snprintf(buf, sizeof(buf),
                  "ver=%d enabled=%d mode=%s sens=%d right_only=%d arc_min=%d arc_max=%d invert=%d accel=%d haptic=%d haptic_strength=%d",
                  kConfigVersion,
                  cfg.enabled ? 1 : 0, cfg.modeStr(), cfg.sensitivity,
                  cfg.rightOnly ? 1 : 0, cfg.arcMin, cfg.arcMax,
                  cfg.invert ? 1 : 0, cfg.accel ? 1 : 0,
                  cfg.haptic ? 1 : 0, cfg.hapticStrength);
    return std::string(buf);
}

static bool applyKeyValues(const std::string& line, BezelConfig* cfg, int* parsedVersionOut = nullptr) {
    if (!cfg) return false;
    std::istringstream iss(line);
    std::string tok;
    bool any = false;
    int parsedVer = 1;
    while (iss >> tok) {
        size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string k = tok.substr(0, eq);
        std::string v = tok.substr(eq + 1);
        if (k == "ver") {
            parsedVer = std::atoi(v.c_str());
            cfg->version = parsedVer;
            any = true;
        } else if (k == "enabled") {
            cfg->enabled = (std::atoi(v.c_str()) != 0);
            any = true;
        } else if (k == "mode") {
            if (v == "rotary") {
                cfg->mode = BezelMode::ROTARY;
                any = true;
            } else if (v == "touch") {
                cfg->mode = BezelMode::TOUCH;
                any = true;
            }
        } else if (k == "sens" || k == "sensitivity") {
            cfg->sensitivity = std::atoi(v.c_str());
            any = true;
        } else if (k == "right_only") {
            cfg->rightOnly = (std::atoi(v.c_str()) != 0);
            any = true;
        } else if (k == "arc_min") {
            cfg->arcMin = std::atoi(v.c_str());
            any = true;
        } else if (k == "arc_max") {
            cfg->arcMax = std::atoi(v.c_str());
            any = true;
        } else if (k == "invert") {
            cfg->invert = (std::atoi(v.c_str()) != 0);
            any = true;
        } else if (k == "accel") {
            cfg->accel = (std::atoi(v.c_str()) != 0);
            any = true;
        } else if (k == "haptic") {
            cfg->haptic = (std::atoi(v.c_str()) != 0);
            any = true;
        } else if (k == "haptic_strength") {
            cfg->hapticStrength = std::atoi(v.c_str());
            any = true;
        }
    }
    if (parsedVersionOut) *parsedVersionOut = parsedVer;
    cfg->clamp();
    return any;
}

// Live UI commands must not turn a malformed value into a default. Keep the
// separate legacy-file parser/migration unchanged.
static bool parseControlSet(const std::string& line, const BezelConfig& base,
                            BezelConfig* out) {
    if (!out) return false;
    BezelConfig next = base;
    std::istringstream iss(line);
    std::set<std::string> seen;
    std::string tok;
    bool any = false;
    while (iss >> tok) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 >= tok.size()) return false;
        std::string k = tok.substr(0, eq);
        const std::string v = tok.substr(eq + 1);
        if (k == "sensitivity") k = "sens";
        if (!seen.insert(k).second) return false;
        if (k == "mode") {
            if (v == "rotary") next.mode = BezelMode::ROTARY;
            else if (v == "touch") next.mode = BezelMode::TOUCH;
            else return false;
        } else {
            int n = 0;
            for (const char c : v) {
                if (c < '0' || c > '9' || n > 100) return false;
                n = n * 10 + (c - '0');
            }
            if (k == "ver") {
                if (n != kConfigVersion) return false;
            } else if (k == "sens") {
                if (n < 1 || n > 100) return false;
                next.sensitivity = n;
            } else if (k == "haptic_strength") {
                if (n < 1 || n > 100) return false;
                next.hapticStrength = n;
            } else if (k == "arc_min" || k == "arc_max") {
                if (n > 59) return false;
                if (k == "arc_min") next.arcMin = n;
                else next.arcMax = n;
            } else {
                if (n > 1) return false;
                if (k == "enabled") next.enabled = (n == 1);
                else if (k == "right_only") next.rightOnly = (n == 1);
                else if (k == "invert") next.invert = (n == 1);
                else if (k == "accel") next.accel = (n == 1);
                else if (k == "haptic") next.haptic = (n == 1);
                else return false;
            }
        }
        any = true;
    }
    if (!any) return false;
    next.version = kConfigVersion;
    *out = next;
    return true;
}

static bool saveConfigFile(const char* path, const char* tmpPath, const BezelConfig& cfg) {
    std::ofstream ofs(tmpPath, std::ios::trunc);
    if (!ofs) return false;
    ofs << serializeConfig(cfg) << "\n";
    ofs.flush();
    if (!ofs.good()) return false;
    ofs.close();
    if (ofs.fail()) return false;
    chmod(tmpPath, 0644);
    return (rename(tmpPath, path) == 0);
}

static bool loadConfigFile(const char* path, const char* tmpPath, BezelConfig* cfg) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    int parsedVer = 1;
    if (!applyKeyValues(content, cfg, &parsedVer)) {
        return false;
    }
    // Seamless v0.3.6 -> v0.3.7 migration: upgrade legacy v1 (default touch) config to v2 native rotary
    // while preserving the user's right_only/arc/invert preferences.
    if (parsedVer < kConfigVersion) {
        cfg->version = kConfigVersion;
        cfg->mode = BezelMode::ROTARY;
        cfg->accel = true;
        if (tmpPath) {
            (void)saveConfigFile(path, tmpPath, *cfg);
        }
    }
    return true;
}

/*
 * Non-blocking Samsung CS40L26 bezel detent haptic client.
 * Lazily dlopens libbinder_ndk.so on a background worker thread so haptic Binder IPC
 * never blocks the 125 Hz input loop and never adds a hard DT_NEEDED link dependency.
 * Verified against SM-L705F vendor.samsung.hardware.vibrator-service:
 *   - android.hardware.vibrator.IVibrator/default: tx 3=on(ms, cb), tx 4=perform(effect, tier, cb)
 *   - vendor.samsung.hardware.vibrator.ISehVibrator (extension):
 *       tx 8=setAmplitude(int32 0..10000), tx 16=perform(Effect, int32 intensity, cb)
 */
class BezelHapticClient {
public:
    BezelHapticClient() = default;
    ~BezelHapticClient() { stop(); }

    void start() {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mWorker.joinable()) return;
        mStopping = false;
        mWorker = std::thread([this]() { workerLoop(); });
    }

    void stop() {
        std::thread w;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStopping = true;
            w = std::move(mWorker);
            mCv.notify_all();
        }
        if (w.joinable()) w.join();
    }

    void triggerDetent(int intensity) {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mStopping || !mWorker.joinable()) return;
        mPendingIntensity = intensity;
        mHasPending = true;
        mCv.notify_one();
    }

private:
    struct BinderApi {
        void* dl = nullptr;
        void* (*checkService)(const char*) = nullptr;
        void* (*defineClass)(const char*, void* (*)(void*), void (*)(void*),
                             int32_t (*)(void*, uint32_t, const void*, void*)) = nullptr;
        bool (*associateClass)(void*, const void*) = nullptr;
        int32_t (*getExtension)(void*, void**) = nullptr;
        bool (*isAlive)(const void*) = nullptr;
        void (*decStrong)(void*) = nullptr;
        int32_t (*prepareTx)(void*, void**) = nullptr;
        int32_t (*transact)(void*, uint32_t, void**, void**, uint32_t) = nullptr;
        int32_t (*writeI32)(void*, int32_t) = nullptr;
        int32_t (*writeByte)(void*, int8_t) = nullptr;
        int32_t (*writeBinder)(void*, void*) = nullptr;
        int32_t (*readStatus)(const void*, void**) = nullptr;
        void (*delParcel)(void*) = nullptr;
        bool (*statusIsOk)(const void*) = nullptr;
        void (*delStatus)(void*) = nullptr;
        bool loaded = false;
        bool ok = false;

        bool ensureLoaded() {
            if (loaded) return ok;
            loaded = true;
            dl = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_LOCAL);
            if (!dl) return false;
            auto sym = [this](const char* name) { return dlsym(dl, name); };
            checkService = reinterpret_cast<decltype(checkService)>(sym("AServiceManager_checkService"));
            defineClass = reinterpret_cast<decltype(defineClass)>(sym("AIBinder_Class_define"));
            associateClass = reinterpret_cast<decltype(associateClass)>(sym("AIBinder_associateClass"));
            getExtension = reinterpret_cast<decltype(getExtension)>(sym("AIBinder_getExtension"));
            isAlive = reinterpret_cast<decltype(isAlive)>(sym("AIBinder_isAlive"));
            decStrong = reinterpret_cast<decltype(decStrong)>(sym("AIBinder_decStrong"));
            prepareTx = reinterpret_cast<decltype(prepareTx)>(sym("AIBinder_prepareTransaction"));
            transact = reinterpret_cast<decltype(transact)>(sym("AIBinder_transact"));
            writeI32 = reinterpret_cast<decltype(writeI32)>(sym("AParcel_writeInt32"));
            writeByte = reinterpret_cast<decltype(writeByte)>(sym("AParcel_writeByte"));
            writeBinder = reinterpret_cast<decltype(writeBinder)>(sym("AParcel_writeStrongBinder"));
            readStatus = reinterpret_cast<decltype(readStatus)>(sym("AParcel_readStatusHeader"));
            delParcel = reinterpret_cast<decltype(delParcel)>(sym("AParcel_delete"));
            statusIsOk = reinterpret_cast<decltype(statusIsOk)>(sym("AStatus_isOk"));
            delStatus = reinterpret_cast<decltype(delStatus)>(sym("AStatus_delete"));
            ok = (checkService && defineClass && associateClass && isAlive && decStrong &&
                  prepareTx && transact && writeI32 && writeByte && writeBinder &&
                  readStatus && delParcel && statusIsOk && delStatus);
            return ok;
        }
    };

    static void* nopCreate(void* a) { return a; }
    static void nopDestroy(void*) {}
    static int32_t nopTransact(void*, uint32_t, const void*, void*) { return -19; }

    void releaseBinders() {
        if (mSehBinder && mApi.decStrong) mApi.decStrong(mSehBinder);
        if (mVibBinder && mApi.decStrong) mApi.decStrong(mVibBinder);
        mSehBinder = nullptr;
        mVibBinder = nullptr;
    }

    bool ensureBinders() {
        if (!mApi.ensureLoaded()) return false;
        if (mVibBinder && mApi.isAlive(mVibBinder)) return true;
        releaseBinders();
        void* b = mApi.checkService("android.hardware.vibrator.IVibrator/default");
        if (!b) return false;
        if (!mVibCls) {
            mVibCls = mApi.defineClass("android.hardware.vibrator.IVibrator",
                                       &nopCreate, &nopDestroy, &nopTransact);
        }
        if (mVibCls) mApi.associateClass(b, mVibCls);
        mVibBinder = b;
        if (mApi.getExtension) {
            void* ext = nullptr;
            if (mApi.getExtension(b, &ext) == 0 && ext) {
                if (!mSehCls) {
                    mSehCls = mApi.defineClass("vendor.samsung.hardware.vibrator.ISehVibrator",
                                               &nopCreate, &nopDestroy, &nopTransact);
                }
                if (mSehCls) mApi.associateClass(ext, mSehCls);
                mSehBinder = ext;
            }
        }
        return true;
    }

    bool setSehAmplitude(int intensity) {
        if (!mSehBinder) return false;
        void* in = nullptr;
        void* out = nullptr;
        bool ok = false;
        if (mApi.prepareTx(mSehBinder, &in) == 0 && in) {
            if (mApi.writeI32(in, intensity) == 0 &&
                mApi.transact(mSehBinder, 8 /*setAmplitude*/, &in, &out, 0) == 0 && out) {
                void* st = nullptr;
                ok = (mApi.readStatus(out, &st) == 0 && st && mApi.statusIsOk(st));
                if (st) mApi.delStatus(st);
            }
            if (out) mApi.delParcel(out);
        }
        return ok;
    }

    void fireTick(int intensity) {
        if (!ensureBinders()) return;
        bool ok = false;
        // 1. Preferred: Samsung ISehVibrator::perform(Effect::TICK=2, intensity, cb=null) [tx 16]
        if (mSehBinder) {
            void* in = nullptr;
            void* out = nullptr;
            if (mApi.prepareTx(mSehBinder, &in) == 0 && in) {
                if (mApi.writeI32(in, 2 /*TICK*/) == 0 &&
                    mApi.writeI32(in, intensity) == 0 &&
                    mApi.writeBinder(in, nullptr) == 0 &&
                    mApi.transact(mSehBinder, 16 /*perform*/, &in, &out, 0) == 0 && out) {
                    void* st = nullptr;
                    ok = (mApi.readStatus(out, &st) == 0 && st && mApi.statusIsOk(st));
                    if (st) mApi.delStatus(st);
                }
                if (out) mApi.delParcel(out);
            }
        }
        // 2. Fallback: AIDL IVibrator::perform(Effect::TICK=2, tier, cb=null) [tx 4]
        if (!ok && mVibBinder) {
            if (mSehBinder) (void)setSehAmplitude(intensity);
            void* in = nullptr;
            void* out = nullptr;
            const int8_t tier = (intensity < 4500) ? 0 : ((intensity < 7500) ? 1 : 2);
            if (mApi.prepareTx(mVibBinder, &in) == 0 && in) {
                if (mApi.writeI32(in, 2 /*TICK*/) == 0 &&
                    mApi.writeByte(in, tier) == 0 &&
                    mApi.writeBinder(in, nullptr) == 0 &&
                    mApi.transact(mVibBinder, 4 /*perform*/, &in, &out, 0) == 0 && out) {
                    void* st = nullptr;
                    ok = (mApi.readStatus(out, &st) == 0 && st && mApi.statusIsOk(st));
                    if (st) mApi.delStatus(st);
                }
                if (out) mApi.delParcel(out);
            }
        }
        // 3. Final fallback: ISehVibrator::setAmplitude + IVibrator::on(8ms, null) [tx 3]
        if (!ok && mVibBinder) {
            if (mSehBinder) (void)setSehAmplitude(intensity);
            void* in = nullptr;
            void* out = nullptr;
            if (mApi.prepareTx(mVibBinder, &in) == 0 && in) {
                if (mApi.writeI32(in, 8 /*ms*/) == 0 &&
                    mApi.writeBinder(in, nullptr) == 0 &&
                    mApi.transact(mVibBinder, 3 /*on*/, &in, &out, 0) == 0 && out) {
                    void* st = nullptr;
                    (void)(mApi.readStatus(out, &st) == 0 && st);
                    if (st) mApi.delStatus(st);
                }
                if (out) mApi.delParcel(out);
            }
        }
    }

    void workerLoop() {
        std::unique_lock<std::mutex> lock(mMutex);
        while (!mStopping) {
            mCv.wait(lock, [this]() { return mStopping || mHasPending; });
            if (mStopping) break;
            const int intensity = mPendingIntensity;
            mHasPending = false;
            lock.unlock();
            fireTick(intensity);
            lock.lock();
        }
        lock.unlock();
        releaseBinders();
    }

    std::mutex mMutex;
    std::condition_variable mCv;
    std::thread mWorker;
    bool mStopping = false;
    bool mHasPending = false;
    int mPendingIntensity = 5940;
    BinderApi mApi;
    void* mVibCls = nullptr;
    void* mSehCls = nullptr;
    void* mVibBinder = nullptr;
    void* mSehBinder = nullptr;
};

static void emitEvent(int fd, uint16_t type, uint16_t code, int32_t value) {
    if (fd < 0) return;
    struct input_event ev {};
    ev.type = type;
    ev.code = code;
    ev.value = value;
    (void)write(fd, &ev, sizeof(ev));
}

static int createUinputTouchDevice() {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        ALOGE("open(/dev/uinput) for gw_bezel_touch failed: %s", strerror(errno));
        return -1;
    }

    auto setAbs = [fd](uint16_t code, int32_t minv, int32_t maxv) {
        ioctl(fd, UI_SET_ABSBIT, code);
        struct uinput_abs_setup abs {};
        abs.code = code;
        abs.absinfo.minimum = minv;
        abs.absinfo.maximum = maxv;
        abs.absinfo.resolution = 13;  // ~340 dpi (~13.4 px/mm)
        if (ioctl(fd, UI_ABS_SETUP, &abs) < 0) {
            ALOGW("UI_ABS_SETUP code=%u failed: %s", code, strerror(errno));
        }
    };

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    setAbs(ABS_MT_SLOT, 0, 1);
    setAbs(ABS_MT_TRACKING_ID, 0, 65535);
    setAbs(ABS_MT_POSITION_X, 0, kScreenW - 1);
    setAbs(ABS_MT_POSITION_Y, 0, kScreenH - 1);
    setAbs(ABS_MT_TOUCH_MAJOR, 0, 64);
    setAbs(ABS_X, 0, kScreenW - 1);
    setAbs(ABS_Y, 0, kScreenH - 1);

    struct uinput_setup setup {};
    std::snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "gw_bezel_touch");
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x18d1;
    setup.id.product = 0x4757;
    setup.id.version = 2;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        ALOGE("UI_DEV_CREATE gw_bezel_touch failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    ALOGI("Created /dev/uinput virtual touchscreen 'gw_bezel_touch' (%dx%d)", kScreenW, kScreenH);
    return fd;
}

static void destroyUinputDevice(int* fd, const char* name) {
    (void)name;
    if (!fd || *fd < 0) return;
    ioctl(*fd, UI_DEV_DESTROY);
    close(*fd);
    *fd = -1;
    ALOGI("Destroyed /dev/uinput virtual device '%s'", name);
}

static int createUinputRotaryDevice() {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        ALOGE("open(/dev/uinput) for gw_bezel_rotary failed: %s", strerror(errno));
        return -1;
    }

    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_RELBIT, REL_WHEEL);

    struct uinput_setup setup {};
    std::snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "gw_bezel_rotary");
    setup.id.bustype = BUS_VIRTUAL;
    setup.id.vendor = 0x18d1;
    setup.id.product = 0x4758;
    setup.id.version = 2;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        ALOGE("UI_DEV_CREATE gw_bezel_rotary failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    ALOGI("Created /dev/uinput virtual rotary encoder 'gw_bezel_rotary' (v2 Samsung-tuned)");
    return fd;
}

static bool shouldGrabBezel(bool enabled, BezelMode mode, int touchFd, int rotaryFd) {
    // Only require the output virtual device needed for the active mode: in default
    // ROTARY mode gw_bezel_touch is intentionally NOT created so sec_touchscreen stays
    // the sole INPUT_PROP_DIRECT touchscreen (prevents multi-touchscreen interference).
    if (!enabled) return false;
    return (mode == BezelMode::ROTARY) ? (rotaryFd >= 0) : (touchFd >= 0);
}

static int accumulateWheel(int oldDelta, int32_t delta) {
    const int64_t sum = static_cast<int64_t>(oldDelta) + delta;
    return static_cast<int>(std::max<int64_t>(INT_MIN, std::min<int64_t>(INT_MAX, sum)));
}

static int findAndOpenBezelDevice(int* initialAngleOut, bool* grabbedOut, bool allowGrab) {
    char path[64];
    char name[128];
    for (int i = 0; i < 32; ++i) {
        std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        std::memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
            std::strcmp(name, kBezelDevName) == 0) {
            bool grabbed = false;
            if (allowGrab) {
                if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                    grabbed = true;
                } else {
                    ALOGW("EVIOCGRAB on %s failed (%s); original input only, no synthetic duplicate", path, strerror(errno));
                }
            } else {
                ALOGI("Bezel enhancement disabled/output unavailable; original input only");
            }
            int initAngle = -1;
            struct input_absinfo ai {};
            if (ioctl(fd, EVIOCGABS(ABS_MISC), &ai) == 0 && ai.value >= 0 && ai.value <= 59) {
                initAngle = ai.value;
            }
            if (initialAngleOut) *initialAngleOut = initAngle;
            if (grabbedOut) *grabbedOut = grabbed;
            ALOGI("Opened bezel input %s ('%s', grabbed=%d, initAngle=%d)",
                  path, name, grabbed ? 1 : 0, initAngle);
            return fd;
        }
        close(fd);
    }
    return -1;
}

// ============================================================================
// ZTM730 Touch Tap-Jitter Stabilizer (v0.4.2)
// Root cause (verified from HeyLauncher ToolsView.onInterceptTouchEvent + 1229 input logs):
//   HeyLauncher's Sleep-mode ToolsView returns true from onInterceptTouchEvent on ANY
//   ACTION_MOVE (even 1px or ABS_MT_WIDTH_MAJOR-only frames!), canceling clicks on Flashlight
//   and Relax. SM-L705F's Zinitix ZTM730 emits 2..6 micro-jitter frames (1..5px / width-only)
//   during every stationary tap.
// Fix:
//   Mirrors real sec_touchscreen through a BUS_VIRTUAL uinput "sec_touchscreen" (inheriting
//   sec_touchscreen.idc + exact EVIOCGABS/EVIOCGBIT capabilities), holding EVIOCGRAB ONLY
//   while the mirror exists. Single-finger DOWN/UP forward with 0ms latency; micro-jitter
//   frames within <= 8px (~0.6mm, strictly below touchSlop) are suppressed until movement
//   exceeds 8px, a 2nd finger touches, or palm width >= 80 arrives (palm-to-sleep intact).
// ============================================================================
class TouchTapStabilizer {
public:
    static constexpr int kTapJitterDeadzonePx = 8;
    static constexpr int kPalmMajorThreshold = 80;
    static constexpr int kMaxSlots = 10;

    void reset() {
        mFrameBuf.clear();
        mCurrentSlot = 0;
        for (int i = 0; i < kMaxSlots; ++i) {
            mSlotActive[i] = false;
            mSlotX[i] = 0;
            mSlotY[i] = 0;
        }
        mWasSingleDown = false;
        mTapLatched = false;
        mAnchorX = 0;
        mAnchorY = 0;
        mLastEmittedX = 0;
        mLastEmittedY = 0;
        clearFrameFlags();
    }

    bool tapLatched() const { return mTapLatched; }
    uint64_t suppressedFrames() const { return mSuppressedFrames; }

    // Feeds one raw evdev event from sec_touchscreen. Returns true and appends events to
    // outEmit whenever a SYN_REPORT (or SYN_DROPPED) frame should be forwarded to uinput.
    bool processEvent(const struct input_event& ev, std::vector<struct input_event>* outEmit) {
        if (!outEmit) return false;

        if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            mFrameBuf.clear();
            mTapLatched = false;
            clearFrameFlags();
            outEmit->push_back(ev);
            return true;
        }

        mFrameBuf.push_back(ev);

        if (ev.type == EV_ABS) {
            if (ev.code == ABS_MT_SLOT) {
                mCurrentSlot = std::max(0, std::min(kMaxSlots - 1, static_cast<int>(ev.value)));
                if (mCurrentSlot != 0) mFrameSawNonZeroSlot = true;
            } else if (ev.code == ABS_MT_TRACKING_ID) {
                mFrameHasTrackingChange = true;
                mSlotActive[mCurrentSlot] = (ev.value >= 0);
                if (mCurrentSlot != 0) mFrameSawNonZeroSlot = true;
            } else if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                mSlotX[mCurrentSlot] = ev.value;
                if (mCurrentSlot == 0) mFrameSawX = true;
            } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                mSlotY[mCurrentSlot] = ev.value;
                if (mCurrentSlot == 0) mFrameSawY = true;
            } else if (ev.code == ABS_MT_WIDTH_MAJOR || ev.code == ABS_MT_TOUCH_MAJOR) {
                if (ev.value >= kPalmMajorThreshold) mFrameHasPalm = true;
            } else if (ev.code == ABS_MT_TOOL_TYPE) {
                if (ev.value == MT_TOOL_PALM) mFrameHasPalm = true;
            }
        } else if (ev.type == EV_KEY) {
            mFrameHasKeyChange = true;
            if (ev.code != BTN_TOUCH) {
                mFrameHasNonTouchKey = true;
            } else {
                mSlotActive[0] = (ev.value != 0);
            }
        }

        if (!(ev.type == EV_SYN && ev.code == SYN_REPORT)) {
            return false;
        }

        int activeSlots = 0;
        for (int i = 0; i < kMaxSlots; ++i) {
            if (mSlotActive[i]) ++activeSlots;
        }
        const bool isSingleSlot0 = (activeSlots == 1 && mSlotActive[0]);
        bool emitFrame = true;

        if (mFrameHasKeyChange || mFrameHasTrackingChange || mFrameHasPalm ||
            mFrameSawNonZeroSlot || activeSlots > 1) {
            if (isSingleSlot0 && !mWasSingleDown && !mFrameHasPalm && !mFrameHasNonTouchKey) {
                mTapLatched = true;
                mAnchorX = mSlotX[0];
                mAnchorY = mSlotY[0];
            } else if (activeSlots == 0 || activeSlots > 1 || mFrameHasPalm || mFrameHasNonTouchKey) {
                mTapLatched = false;
            }
            emitFrame = true;
        } else if (mTapLatched && isSingleSlot0) {
            const int dx = std::abs(mSlotX[0] - mAnchorX);
            const int dy = std::abs(mSlotY[0] - mAnchorY);
            if (dx <= kTapJitterDeadzonePx && dy <= kTapJitterDeadzonePx) {
                emitFrame = false;
                ++mSuppressedFrames;
            } else {
                // Movement exceeded 8px deadzone: break latch and inject synced X/Y before SYN_REPORT
                mTapLatched = false;
                emitFrame = true;
                if (!mFrameBuf.empty()) {
                    struct input_event synEv = mFrameBuf.back();
                    mFrameBuf.pop_back();
                    if (!mFrameSawX && mSlotX[0] != mLastEmittedX) {
                        struct input_event xev = synEv;
                        xev.type = EV_ABS;
                        xev.code = ABS_MT_POSITION_X;
                        xev.value = mSlotX[0];
                        mFrameBuf.push_back(xev);
                    }
                    if (!mFrameSawY && mSlotY[0] != mLastEmittedY) {
                        struct input_event yev = synEv;
                        yev.type = EV_ABS;
                        yev.code = ABS_MT_POSITION_Y;
                        yev.value = mSlotY[0];
                        mFrameBuf.push_back(yev);
                    }
                    mFrameBuf.push_back(synEv);
                }
            }
        }

        if (emitFrame) {
            outEmit->insert(outEmit->end(), mFrameBuf.begin(), mFrameBuf.end());
            mLastEmittedX = mSlotX[0];
            mLastEmittedY = mSlotY[0];
        }

        mWasSingleDown = isSingleSlot0;
        mFrameBuf.clear();
        clearFrameFlags();
        return emitFrame;
    }

private:
    void clearFrameFlags() {
        mFrameHasKeyChange = false;
        mFrameHasNonTouchKey = false;
        mFrameHasTrackingChange = false;
        mFrameHasPalm = false;
        mFrameSawNonZeroSlot = false;
        mFrameSawX = false;
        mFrameSawY = false;
    }

    std::vector<struct input_event> mFrameBuf;
    int mCurrentSlot = 0;
    bool mSlotActive[kMaxSlots] = {};
    int mSlotX[kMaxSlots] = {};
    int mSlotY[kMaxSlots] = {};
    bool mWasSingleDown = false;
    bool mTapLatched = false;
    int mAnchorX = 0;
    int mAnchorY = 0;
    int mLastEmittedX = 0;
    int mLastEmittedY = 0;
    bool mFrameHasKeyChange = false;
    bool mFrameHasNonTouchKey = false;
    bool mFrameHasTrackingChange = false;
    bool mFrameHasPalm = false;
    bool mFrameSawNonZeroSlot = false;
    bool mFrameSawX = false;
    bool mFrameSawY = false;
    uint64_t mSuppressedFrames = 0;
};

static inline bool testBit(const uint8_t* bits, size_t bit) {
    return (bits[bit / 8u] & (1u << (bit % 8u))) != 0u;
}

static int createUinputTouchMirror(int srcFd) {
    if (srcFd < 0) return -1;
    int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (ufd < 0) {
        ALOGW("open(/dev/uinput) for sec_touchscreen mirror failed: %s", strerror(errno));
        return -1;
    }

    uint8_t evBits[(EV_MAX + 7) / 8] = {};
    if (ioctl(srcFd, EVIOCGBIT(0, sizeof(evBits)), evBits) < 0) {
        close(ufd);
        return -1;
    }

    // Mirror supported EV_KEY bits (BTN_TOUCH, KEY_WAKEUP, 0x02be bezel cancel, palm keys, etc.)
    if (testBit(evBits, EV_KEY)) {
        ioctl(ufd, UI_SET_EVBIT, EV_KEY);
        uint8_t keyBits[(KEY_MAX + 7) / 8] = {};
        if (ioctl(srcFd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits) >= 0) {
            for (int k = 0; k <= KEY_MAX; ++k) {
                if (testBit(keyBits, static_cast<size_t>(k))) {
                    ioctl(ufd, UI_SET_KEYBIT, k);
                }
            }
        }
    }

    // Mirror supported EV_ABS axes with exact ZTM730 input_absinfo ranges/resolutions
    if (testBit(evBits, EV_ABS)) {
        ioctl(ufd, UI_SET_EVBIT, EV_ABS);
        uint8_t absBits[(ABS_MAX + 7) / 8] = {};
        if (ioctl(srcFd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
            for (int a = 0; a <= ABS_MAX; ++a) {
                if (!testBit(absBits, static_cast<size_t>(a))) continue;
                ioctl(ufd, UI_SET_ABSBIT, a);
                struct input_absinfo ai {};
                if (ioctl(srcFd, EVIOCGABS(a), &ai) == 0) {
                    struct uinput_abs_setup absSetup {};
                    absSetup.code = static_cast<uint16_t>(a);
                    absSetup.absinfo = ai;
                    if (ioctl(ufd, UI_ABS_SETUP, &absSetup) < 0) {
                        ALOGW("TouchMirror UI_ABS_SETUP axis=%d failed: %s", a, strerror(errno));
                    }
                }
            }
        }
    }

    // Mirror input properties (INPUT_PROP_DIRECT)
    uint8_t propBits[(INPUT_PROP_MAX + 7) / 8] = {};
    if (ioctl(srcFd, EVIOCGPROP(sizeof(propBits)), propBits) >= 0) {
        for (int p = 0; p <= INPUT_PROP_MAX; ++p) {
            if (testBit(propBits, static_cast<size_t>(p))) {
                ioctl(ufd, UI_SET_PROPBIT, p);
            }
        }
    } else {
        ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    }

    struct input_id realId {};
    (void)ioctl(srcFd, EVIOCGID, &realId);

    struct uinput_setup setup {};
    // Preserve exact "sec_touchscreen" name so /system/usr/idc/sec_touchscreen.idc applies automatically.
    std::snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "sec_touchscreen");
    setup.id.bustype = BUS_VIRTUAL;  // Distinguishes our virtual mirror from physical I2C ZTM730
    setup.id.vendor = realId.vendor;
    setup.id.product = realId.product;
    setup.id.version = realId.version;
    (void)ioctl(ufd, UI_SET_PHYS, "gw_sec_touch_mirror");

    if (ioctl(ufd, UI_DEV_SETUP, &setup) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0) {
        ALOGW("UI_DEV_CREATE sec_touchscreen mirror failed: %s", strerror(errno));
        close(ufd);
        return -1;
    }
    ALOGI("Created uinput touch tap-jitter mirror 'sec_touchscreen' (BUS_VIRTUAL, deadzone=%dpx)",
          TouchTapStabilizer::kTapJitterDeadzonePx);
    return ufd;
}

static int findAndOpenTouchscreenDevice(int* mirrorFdOut, bool* grabbedOut) {
    if (mirrorFdOut) *mirrorFdOut = -1;
    if (grabbedOut) *grabbedOut = false;
    char path[64];
    char name[128];
    for (int i = 0; i < 32; ++i) {
        std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        std::memset(name, 0, sizeof(name));
        struct input_id id {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
            std::strcmp(name, "sec_touchscreen") == 0 &&
            ioctl(fd, EVIOCGID, &id) == 0 &&
            id.bustype != BUS_VIRTUAL) {
            int mirrorFd = -1;
            bool grabbed = false;
            if (mirrorFdOut) {
                mirrorFd = createUinputTouchMirror(fd);
                if (mirrorFd >= 0) {
                    if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                        grabbed = true;
                        *mirrorFdOut = mirrorFd;
                    } else {
                        ALOGW("EVIOCGRAB on %s failed (%s); falling back to read-only observer",
                              path, strerror(errno));
                        destroyUinputDevice(&mirrorFd, "sec_touchscreen_mirror");
                    }
                }
            }
            if (grabbedOut) *grabbedOut = grabbed;
            ALOGI("Opened physical touchscreen %s ('%s', bustype=%u, tapMirror=%d)",
                  path, name, static_cast<unsigned>(id.bustype), grabbed ? 1 : 0);
            return fd;
        }
        close(fd);
    }
    return -1;
}

class BezelController {
public:
    BezelController(int touchFd, int rotaryFd, BezelHapticClient* haptic = nullptr)
        : mTouchFd(touchFd), mRotaryFd(rotaryFd), mHaptic(haptic) {}

    ~BezelController() {
        releaseTouchIfDown();
    }

    BezelConfig& config() { return mCfg; }
    const BezelConfig& config() const { return mCfg; }

    void setTouchFd(int fd) {
        if (fd < 0 && mTouchFd >= 0) {
            releaseTouchIfDown();
        }
        mTouchFd = fd;
    }

    void resetInputState() {
        mPendingRotaryCounts = 0;
        mPendingTouchDy = 0;
        releaseTouchIfDown();
        mLastAngle = -1;
        mLastAngleMs = 0;
        mLastDetentMs = 0;
        mLastRawDir = 0;
        mStreak = 0;
        mLastPacerEmitMs = 0;
        mSuppressedTapDir = 0;
        mSuppressedTapMs = 0;
    }

    void onPhysicalTouchFrame(bool down, int x, int y, bool cancelPulse, int64_t nowMs) {
        mTouchObserved = true;
        if (cancelPulse) {
            /* Zinitix 0x02be cancel pulse confirms firmware transitioned touch -> bezel */
            mCancelPulseMs = nowMs;
        }
        if (down) {
            if (!mPhysFingerDown) {
                mPhysFingerDown = true;
                mPhysDownMs = nowMs;
                mPhysX0 = x;
                mPhysY0 = y;
                mPhysCurX = x;
                mPhysCurY = y;
                mPhysMaxDispPx = 0;
                mPhysLeftSwipe = (x >= 0 && x <= 96);
                mPhysInwardSwipe = false;
                const int dx0 = x - (kScreenW / 2);
                const int dy0 = y - (kScreenH / 2);
                mPhysR0 = static_cast<int>(std::sqrt(static_cast<double>(dx0 * dx0 + dy0 * dy0)));
            } else {
                if (x >= 0) mPhysCurX = x;
                if (y >= 0) mPhysCurY = y;
                const int dx = mPhysCurX - mPhysX0;
                const int dy = mPhysCurY - mPhysY0;
                const int disp = static_cast<int>(std::sqrt(static_cast<double>(dx * dx + dy * dy)));
                if (disp > mPhysMaxDispPx) mPhysMaxDispPx = disp;
                if (dx >= 24 && std::abs(dx) * 10 >= std::abs(dy) * 13) {
                    mPhysLeftSwipe = true;
                }
                const int rdx = mPhysCurX - (kScreenW / 2);
                const int rdy = mPhysCurY - (kScreenH / 2);
                const int rCur = static_cast<int>(std::sqrt(static_cast<double>(rdx * rdx + rdy * rdy)));
                if (mPhysR0 >= 165 && (mPhysR0 - rCur) >= 28) {
                    mPhysInwardSwipe = true;
                }
            }
        } else if (mPhysFingerDown) {
            mPhysFingerDown = false;
            mPhysUpMs = nowMs;
            mPhysLastDurMs = nowMs - mPhysDownMs;
            mPhysLastWasTap = (mPhysMaxDispPx <= 22 && mPhysLastDurMs <= 220);
            if (mPhysLeftSwipe) mLeftSwipeBlockUntilMs = nowMs + 180;
            if (mPhysInwardSwipe) mInwardBlockUntilMs = nowMs + 160;
        }
    }

    void setGrabbed(bool g) {
        if (mGrabbed != g) resetInputState();
        mGrabbed = g;
    }
    void setLastAngle(int a) { mLastAngle = a; }

    bool grabbed() const { return mGrabbed; }

    bool needsFastTick() const {
        return mPendingRotaryCounts != 0 || mPendingTouchDy != 0 || mTouchDown;
    }

    int64_t pendingRotaryCounts() const { return mPendingRotaryCounts; }
    int pendingTouchDy() const { return mPendingTouchDy; }
    int64_t totalRotaryCountsEmitted() const { return mTotalRotaryEmitted; }

    void onRawDetent(int wheelDelta, int angle, int64_t nowMs) {
        const int prevAngle = mLastAngle;
        const int64_t prevAngleMs = mLastAngleMs;
        if (angle >= 0 && angle <= 59) {
            mLastAngle = angle;
            mLastAngleMs = nowMs;
        }
        if (wheelDelta == 0) return;

        mTotalEvents++;
        // If the original stream is still delivered to Android, synthesis
        // would duplicate input. Leave the stock stream untouched.
        if (!mCfg.enabled || !mGrabbed) return;

        if (!isAngleInArc(mLastAngle, mCfg.rightOnly, mCfg.arcMin, mCfg.arcMax)) {
            mFilteredEvents++;
            return;
        }

        const int rawDir = (wheelDelta > 0) ? 1 : -1;
        if (mTouchObserved) {
            // 1. Left-edge swipe-back guard & inward-swipe guard
            if ((mPhysFingerDown && (mPhysLeftSwipe || mPhysInwardSwipe)) ||
                nowMs < mLeftSwipeBlockUntilMs || nowMs < mInwardBlockUntilMs) {
                mFilteredEvents++;
                return;
            }
            // 2. Tap first-detent deadzone (suppress accidental single detent during/after icon tap
            //    unless firmware emitted 0x02be cancel pulse or a 2nd same-direction detent arrives <=140ms)
            const bool recentCancel = (mCancelPulseMs > 0 && (nowMs - mCancelPulseMs) <= 250);
            const bool inTapWindow =
                !recentCancel &&
                ((mPhysFingerDown && mPhysMaxDispPx <= 22 && (nowMs - mPhysDownMs) <= 220) ||
                 (!mPhysFingerDown && mPhysLastWasTap && (nowMs - mPhysUpMs) <= 160));
            if (inTapWindow) {
                if (mSuppressedTapDir == rawDir && (nowMs - mSuppressedTapMs) <= 140) {
                    mSuppressedTapDir = 0; // confirmed intentional rotation
                } else {
                    mSuppressedTapDir = rawDir;
                    mSuppressedTapMs = nowMs;
                    mFilteredEvents++;
                    return;
                }
            }
        }
        mPassedEvents++;

        const int64_t dtMs = (mLastDetentMs > 0) ? (nowMs - mLastDetentMs) : -1;
        const bool sameRawDir = (rawDir == mLastRawDir) && (dtMs >= 0) && (dtMs <= kStreakMaxGapMs);
        if (sameRawDir) {
            mStreak = std::min(12, mStreak + 1);
        } else {
            mStreak = 1;
        }
        mLastRawDir = rawDir;
        mLastDetentMs = nowMs;

        // Samsung One UI Watch CS40L26 tactile detent feedback (speed-aware, rate-limited >=34ms)
        if (mCfg.haptic && mHaptic &&
            (mLastHapticMs == 0 || (nowMs - mLastHapticMs) >= kBezelHapticMinGapMs)) {
            mLastHapticMs = nowMs;
            mHaptic->triggerDetent(computeBezelHapticIntensity(mCfg.hapticStrength, dtMs));
        }

        const int64_t angleDtMs = (prevAngleMs > 0) ? (nowMs - prevAngleMs) : -1;
        const int detents = computeEffectiveDetents(wheelDelta, prevAngle, mLastAngle,
                                                    angleDtMs, sameRawDir);
        const int velScaleX100 = computeVelocityScaleX100(mCfg.accel, dtMs, mStreak, detents);

        int dir = rawDir;
        if (mCfg.invert) dir = -dir;

        if (mCfg.mode == BezelMode::ROTARY) {
            releaseTouchIfDown();
            mPendingTouchDy = 0;

            const int baseCounts = computeRotaryCounts(mCfg.sensitivity);
            const int64_t addCounts =
                (static_cast<int64_t>(baseCounts) * detents * velScaleX100) / 100LL;
            const int64_t signedAdd = dir * addCounts;

            // Cancel leftover opposite-direction tail immediately on direction reversal
            if ((mPendingRotaryCounts > 0 && signedAdd < 0) ||
                (mPendingRotaryCounts < 0 && signedAdd > 0)) {
                mPendingRotaryCounts = 0;
            }
            mPendingRotaryCounts = std::max<int64_t>(-800, std::min<int64_t>(800,
                                                                              mPendingRotaryCounts + signedAdd));
            // Emit first uniform slice immediately for zero perceived latency
            emitRotarySlice(nowMs, true);
        } else {
            mPendingRotaryCounts = 0;
            // dir > 0 (CW = sliding down right edge) -> scroll list DOWN -> drag finger UP (dy < 0)
            const int basePx = computeTouchStepPx(mCfg.sensitivity);
            const int addPx = (basePx * detents * velScaleX100) / 100;
            const int dy = -dir * addPx;
            if ((mPendingTouchDy > 0 && dy < 0) || (mPendingTouchDy < 0 && dy > 0)) {
                mPendingTouchDy = 0;
            }
            mPendingTouchDy = std::max(-600, std::min(600, mPendingTouchDy + dy));
            emitTouchSlice(nowMs, true);
        }
    }

    void tick(int64_t nowMs) {
        if (mPendingRotaryCounts != 0 && (nowMs - mLastPacerEmitMs) >= kPacerIntervalMs) {
            emitRotarySlice(nowMs, false);
        }
        if (mPendingTouchDy != 0 && (nowMs - mLastPacerEmitMs) >= kPacerIntervalMs) {
            emitTouchSlice(nowMs, false);
        } else if (mTouchDown && mPendingTouchDy == 0 &&
                   (nowMs - mLastTouchEventMs) >= kTouchIdleReleaseMs) {
            releaseTouchIfDown();
        }
    }

    bool isTouchDown() const { return mTouchDown; }
    int64_t maxRotarySliceEmitted() const { return mMaxRotarySliceEmitted; }

    std::string handleControlCommand(const std::string& rawCmd, const char* persistPath,
                                     const char* persistTmpPath) {
        std::string cmd = rawCmd;
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) {
            cmd.pop_back();
        }
        if (cmd.rfind("SET ", 0) == 0 || cmd.rfind("SET\t", 0) == 0 || cmd == "RESET") {
            BezelConfig next = mCfg;
            if (cmd == "RESET") next = BezelConfig{};
            else if (!parseControlSet(cmd.substr(4), mCfg, &next)) return "ERR invalid-config\n";
            // Publish only after persistence succeeds. A failed write/rename
            // must not quietly change runtime preferences or claim success.
            if ((persistPath != nullptr) != (persistTmpPath != nullptr) ||
                (persistPath && !saveConfigFile(persistPath, persistTmpPath, next))) {
                ALOGW("Bezel config persistence failed; previous preferences retained");
                return "ERR persist-failed\n";
            }
            mCfg = next;
            resetInputState();
            ALOGI("Updated bezel config: %s", serializeConfig(mCfg).c_str());
        } else if (cmd != "GET") {
            return "ERR invalid-command\n";
        }
        char buf[480];
        std::snprintf(buf, sizeof(buf),
                      "OK %s angle=%d total=%llu passed=%llu filtered=%llu grabbed=%d\n",
                      serializeConfig(mCfg).c_str(),
                      mLastAngle,
                      static_cast<unsigned long long>(mTotalEvents),
                      static_cast<unsigned long long>(mPassedEvents),
                      static_cast<unsigned long long>(mFilteredEvents),
                      mGrabbed ? 1 : 0);
        return std::string(buf);
    }

private:
    static constexpr int64_t kMaxRotarySliceCounts = 64;

    void emitRotarySlice(int64_t nowMs, bool forceNow) {
        if (mPendingRotaryCounts == 0) return;
        if (!forceNow && (nowMs - mLastPacerEmitMs) < kPacerIntervalMs) return;

        const int64_t rem = mPendingRotaryCounts;
        const int64_t mag = std::llabs(rem);
        // Uniform constant-size pacing slices (<= 64 counts / 8ms tick = ~17px/frame) prevent
        // large burst spikes from triggering OPPO CrownAnim -12000px erratic fling jumps.
        const int64_t step = std::min<int64_t>(mag, kMaxRotarySliceCounts);
        const int32_t signedStep = static_cast<int32_t>((rem > 0) ? step : -step);

        emitEvent(mRotaryFd, EV_REL, REL_WHEEL, signedStep);
        emitEvent(mRotaryFd, EV_SYN, SYN_REPORT, 0);

        mPendingRotaryCounts -= signedStep;
        mTotalRotaryEmitted += signedStep;
        if (step > mMaxRotarySliceEmitted) mMaxRotarySliceEmitted = step;
        mLastPacerEmitMs = nowMs;
    }

    void touchDownAt(int y) {
        if (mTouchFd < 0) return;
        mTouchY = std::max(kTouchMinY, std::min(kTouchMaxY, y));
        mTrackingId = (mTrackingId + 1) & 0x7fff;
        if (mTrackingId == 0) mTrackingId = 1;

        emitEvent(mTouchFd, EV_ABS, ABS_MT_SLOT, 0);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_TRACKING_ID, mTrackingId);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_POSITION_X, kTouchCenterX);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_POSITION_Y, mTouchY);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_TOUCH_MAJOR, 16);
        emitEvent(mTouchFd, EV_ABS, ABS_X, kTouchCenterX);
        emitEvent(mTouchFd, EV_ABS, ABS_Y, mTouchY);
        emitEvent(mTouchFd, EV_KEY, BTN_TOUCH, 1);
        emitEvent(mTouchFd, EV_SYN, SYN_REPORT, 0);
        mTouchDown = true;
    }

    void touchMoveTo(int y) {
        if (mTouchFd < 0 || !mTouchDown) return;
        mTouchY = std::max(kTouchMinY, std::min(kTouchMaxY, y));
        emitEvent(mTouchFd, EV_ABS, ABS_MT_SLOT, 0);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_POSITION_X, kTouchCenterX);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_POSITION_Y, mTouchY);
        emitEvent(mTouchFd, EV_ABS, ABS_X, kTouchCenterX);
        emitEvent(mTouchFd, EV_ABS, ABS_Y, mTouchY);
        emitEvent(mTouchFd, EV_SYN, SYN_REPORT, 0);
    }

    void releaseTouchIfDown() {
        if (!mTouchDown || mTouchFd < 0) {
            mTouchDown = false;
            return;
        }
        emitEvent(mTouchFd, EV_ABS, ABS_MT_SLOT, 0);
        emitEvent(mTouchFd, EV_ABS, ABS_MT_TRACKING_ID, -1);
        emitEvent(mTouchFd, EV_KEY, BTN_TOUCH, 0);
        emitEvent(mTouchFd, EV_SYN, SYN_REPORT, 0);
        mTouchDown = false;
    }

    void emitTouchSlice(int64_t nowMs, bool forceNow) {
        if (mPendingTouchDy == 0) return;
        if (!forceNow && (nowMs - mLastPacerEmitMs) < kPacerIntervalMs) return;

        const int rem = mPendingTouchDy;
        const int mag = std::abs(rem);
        int step = (mag <= 12) ? mag : std::max(10, (mag + 2) / 3);
        if (step > mag) step = mag;
        const int signedStep = (rem > 0) ? step : -step;

        if (!mTouchDown) {
            const int startY = (signedStep < 0) ? kTouchStartDownY : kTouchStartUpY;
            touchDownAt(startY);
            // Cross Android's 4dp (~9px) touchSlop cleanly on first move frame
            const int slopStep = signedStep + ((signedStep < 0) ? -kTouchSlopPx : kTouchSlopPx);
            touchMoveTo(mTouchY + slopStep);
        } else if ((signedStep < 0 && (mTouchY + signedStep) < kTouchMinY) ||
                   (signedStep > 0 && (mTouchY + signedStep) > kTouchMaxY)) {
            // Replant smoothly on the next 8ms frame instead of blocking usleep
            releaseTouchIfDown();
            mLastPacerEmitMs = nowMs;
            mLastTouchEventMs = nowMs;
            return;
        } else {
            touchMoveTo(mTouchY + signedStep);
        }

        mPendingTouchDy -= signedStep;
        mLastPacerEmitMs = nowMs;
        mLastTouchEventMs = nowMs;
    }

    int mTouchFd = -1;
    int mRotaryFd = -1;
    BezelHapticClient* mHaptic = nullptr;
    BezelConfig mCfg;
    bool mGrabbed = false;
    bool mTouchDown = false;
    int mTouchY = kTouchStartDownY;
    int mTrackingId = 1;
    int64_t mLastTouchEventMs = 0;

    int mLastAngle = -1;
    int64_t mLastAngleMs = 0;
    int mLastRawDir = 0;
    int64_t mLastDetentMs = 0;
    int64_t mLastHapticMs = 0;
    int mStreak = 0;

    int64_t mPendingRotaryCounts = 0;
    int64_t mTotalRotaryEmitted = 0;
    int64_t mMaxRotarySliceEmitted = 0;
    int mPendingTouchDy = 0;
    int64_t mLastPacerEmitMs = 0;

    uint64_t mTotalEvents = 0;
    uint64_t mPassedEvents = 0;
    uint64_t mFilteredEvents = 0;

    // Non-grabbing sec_touchscreen arbiter state
    bool mTouchObserved = false;
    bool mPhysFingerDown = false;
    int64_t mPhysDownMs = 0;
    int64_t mPhysUpMs = 0;
    int64_t mPhysLastDurMs = 0;
    bool mPhysLastWasTap = false;
    int mPhysX0 = 0;
    int mPhysY0 = 0;
    int mPhysCurX = 0;
    int mPhysCurY = 0;
    int mPhysR0 = 0;
    int mPhysMaxDispPx = 0;
    bool mPhysLeftSwipe = false;
    bool mPhysInwardSwipe = false;
    int64_t mLeftSwipeBlockUntilMs = 0;
    int64_t mInwardBlockUntilMs = 0;
    int64_t mCancelPulseMs = 0;
    int mSuppressedTapDir = 0;
    int64_t mSuppressedTapMs = 0;
};

static int openControlUdpSocket(uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ALOGE("socket(AF_INET, SOCK_DGRAM) failed: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ALOGE("bind(127.0.0.1:%u) failed: %s", static_cast<unsigned>(port), strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void syncLazyTouchDevice(BezelMode mode, int* touchFd, BezelController* ctrl) {
    if (!touchFd || !ctrl) return;
    if (mode == BezelMode::TOUCH) {
        if (*touchFd < 0) {
            *touchFd = createUinputTouchDevice();
            ctrl->setTouchFd(*touchFd);
        }
    } else if (*touchFd >= 0) {
        ctrl->setTouchFd(-1);
        destroyUinputDevice(touchFd, "gw_bezel_touch");
    }
}

static int runSelfTest() {
    // 1. Verify right-side semicircle arc filtering (0..30 = 12..6 o'clock, 31..59 = left half)
    for (int a = 0; a <= 30; ++a) {
        if (!isAngleInArc(a, true, 0, 30)) {
            std::fprintf(stderr, "[FAIL] angle %d should be inside right semicircle [0..30]\n", a);
            return 1;
        }
    }
    for (int a = 31; a <= 59; ++a) {
        if (isAngleInArc(a, true, 0, 30)) {
            std::fprintf(stderr, "[FAIL] angle %d should be filtered out of right semicircle [0..30]\n", a);
            return 1;
        }
    }
    if (!isAngleInArc(58, true, 55, 25) || !isAngleInArc(0, true, 55, 25) ||
        !isAngleInArc(20, true, 55, 25) || isAngleInArc(40, true, 55, 25) ||
        !isAngleInArc(45, false, 0, 30)) {
        std::fprintf(stderr, "[FAIL] wrap-around/full-ring arc check failed\n");
        return 1;
    }

    // 2. Verify 512x OPPO rotary count scale, uniform 1:1 detent cap, gentle 1.00x..1.35x velocity & CS40L26 haptic curve
    if (computeRotaryCounts(1) != 104 || computeRotaryCounts(55) != 353 ||
        computeRotaryCounts(85) != 491 || computeRotaryCounts(100) != 560) {
        std::fprintf(stderr, "[FAIL] OPPO 0.125dp rotary scaling mismatch\n");
        return 1;
    }
    if (wrapAngleDelta60(58, 2) != 4 || wrapAngleDelta60(2, 58) != -4 ||
        computeEffectiveDetents(1, 10, 16, 35, true) != 1 ||
        computeEffectiveDetents(-1, 20, 14, 35, true) != 1 ||
        computeEffectiveDetents(2, 10, 16, 35, true) != 2 ||
        computeEffectiveDetents(5, 10, 16, 35, true) != 2) {
        std::fprintf(stderr, "[FAIL] uniform 1:1 detent cap failed\n");
        return 1;
    }
    if (computeVelocityScaleX100(true, 200, 1, 1) != 100 ||
        computeVelocityScaleX100(true, 35, 4, 1) < 130 ||
        computeVelocityScaleX100(true, 35, 4, 1) > 135 ||
        computeVelocityScaleX100(false, 35, 4, 1) != 100) {
        std::fprintf(stderr, "[FAIL] gentle velocity curve failed\n");
        return 1;
    }
    const int slowH = computeBezelHapticIntensity(55, 140);
    const int fastH = computeBezelHapticIntensity(55, 40);
    if (slowH != 5940 || fastH >= slowH || fastH < 3000) {
        std::fprintf(stderr, "[FAIL] Samsung bezel haptic intensity curve failed (slow=%d fast=%d)\n", slowH, fastH);
        return 1;
    }
    if (!shouldGrabBezel(true, BezelMode::ROTARY, -1, 5) ||
        shouldGrabBezel(true, BezelMode::TOUCH, -1, 5) ||
        !shouldGrabBezel(true, BezelMode::TOUCH, 4, -1)) {
        std::fprintf(stderr, "[FAIL] mode-aware lazy shouldGrabBezel check failed\n");
        return 1;
    }

    // 3. Verify default ROTARY mode, uniform <=64-count 120Hz drip (zero CrownAnim -12000px bursts), & reversal cancel
    BezelController ctrl(-1, -1);
    ctrl.setGrabbed(true);
    ctrl.onRawDetent(1, 15, 1000);   // 3 o'clock -> passed, starts uniform 120Hz drip
    ctrl.onRawDetent(1, 45, 1004);   // 9 o'clock -> filtered
    if (!ctrl.needsFastTick() || ctrl.pendingRotaryCounts() <= 0) {
        std::fprintf(stderr, "[FAIL] expected smooth 120Hz pending rotary counts after first detent\n");
        return 1;
    }
    for (int t = 1008; t <= 1120; t += 8) {
        ctrl.tick(t);
    }
    if (ctrl.pendingRotaryCounts() != 0 || ctrl.totalRotaryCountsEmitted() != 353 ||
        ctrl.maxRotarySliceEmitted() > 64) {
        std::fprintf(stderr, "[FAIL] uniform 120Hz rotary drip mismatch: rem=%lld emitted=%lld maxSlice=%lld\n",
                     static_cast<long long>(ctrl.pendingRotaryCounts()),
                     static_cast<long long>(ctrl.totalRotaryCountsEmitted()),
                     static_cast<long long>(ctrl.maxRotarySliceEmitted()));
        return 1;
    }
    // Direction reversal cancels residual opposite momentum immediately
    ctrl.onRawDetent(1, 16, 2000);
    ctrl.onRawDetent(-1, 14, 2004);
    if (ctrl.pendingRotaryCounts() >= 0) {
        std::fprintf(stderr, "[FAIL] direction reversal did not cancel positive tail\n");
        return 1;
    }

    // 4. Verify UDP GET/SET/RESET + v1->v2 config migration + haptic fields
    BezelController ctrl2(-1, -1);
    ctrl2.setGrabbed(true);
    ctrl2.onRawDetent(1, 15, 1000);
    ctrl2.onRawDetent(1, 45, 1020);
    std::string r1 = ctrl2.handleControlCommand("GET", nullptr, nullptr);
    if (r1.find("OK ver=2 enabled=1 mode=rotary sens=55 right_only=1 arc_min=0 arc_max=30 invert=0 accel=1 haptic=1 haptic_strength=55 angle=45 total=2 passed=1 filtered=1 grabbed=1") == std::string::npos) {
        std::fprintf(stderr, "[FAIL] GET reply mismatch: %s\n", r1.c_str());
        return 1;
    }
    const char* tmpCfg = "/tmp/gw_bezel_selftest.conf";
    const char* tmpCfg2 = "/tmp/gw_bezel_selftest.conf.tmp";
    // Test legacy v0.3.6 config migration -> auto-switches to v2 rotary while preserving arc
    {
        std::ofstream legacy(tmpCfg, std::ios::trunc);
        legacy << "enabled=1 mode=touch sens=55 right_only=1 arc_min=5 arc_max=25 invert=1\n";
    }
    BezelConfig migrated;
    if (!loadConfigFile(tmpCfg, tmpCfg2, &migrated) ||
        migrated.version != kConfigVersion || migrated.mode != BezelMode::ROTARY ||
        migrated.arcMin != 5 || migrated.arcMax != 25 || !migrated.invert ||
        !migrated.haptic || migrated.hapticStrength != 55) {
        std::fprintf(stderr, "[FAIL] legacy v1->v2 config migration failed\n");
        unlink(tmpCfg);
        return 1;
    }
    // Test explicit v2 touch + haptic choice is preserved on reload
    std::string r2 = ctrl2.handleControlCommand(
        "SET enabled=1 mode=touch sens=85 right_only=1 arc_min=5 arc_max=25 invert=1 accel=0 haptic=1 haptic_strength=80",
        tmpCfg, tmpCfg2);
    if (r2.find("ver=2 enabled=1 mode=touch sens=85 right_only=1 arc_min=5 arc_max=25 invert=1 accel=0 haptic=1 haptic_strength=80") == std::string::npos) {
        std::fprintf(stderr, "[FAIL] SET reply mismatch: %s\n", r2.c_str());
        unlink(tmpCfg);
        return 1;
    }
    BezelConfig reloaded;
    if (!loadConfigFile(tmpCfg, tmpCfg2, &reloaded) ||
        reloaded.mode != BezelMode::TOUCH || reloaded.sensitivity != 85 ||
        reloaded.accel || !reloaded.haptic || reloaded.hapticStrength != 80) {
        std::fprintf(stderr, "[FAIL] v2 config file reload mismatch\n");
        unlink(tmpCfg);
        return 1;
    }
    unlink(tmpCfg);

    // 5. Loopback UDP socket bind & packet round-trip on ephemeral port
    int srv = openControlUdpSocket(0);
    if (srv < 0) {
        std::fprintf(stderr, "[FAIL] loopback UDP bind failed\n");
        return 1;
    }
    struct sockaddr_in bound {};
    socklen_t blen = sizeof(bound);
    if (getsockname(srv, reinterpret_cast<struct sockaddr*>(&bound), &blen) != 0) {
        close(srv);
        return 1;
    }
    int cli = socket(AF_INET, SOCK_DGRAM, 0);
    const char* msg = "GET\n";
    sendto(cli, msg, std::strlen(msg), 0, reinterpret_cast<struct sockaddr*>(&bound), sizeof(bound));
    char rx[128] = {};
    struct sockaddr_in from {};
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(srv, rx, sizeof(rx) - 1, 0, reinterpret_cast<struct sockaddr*>(&from), &flen);
    close(cli);
    close(srv);
    if (n <= 0 || std::strncmp(rx, "GET", 3) != 0) {
        std::fprintf(stderr, "[FAIL] loopback UDP round-trip failed (n=%zd)\n", n);
        return 1;
    }

    // 6. Verify ZTM730 TouchTapStabilizer: suppresses <=8px / width-only tap jitter (Sleep mode
    //    ToolsView Flashlight/Relax tap fix), passes >8px drags immediately with synced X/Y, and
    //    bypasses palm-cover (>=80) & multi-touch immediately.
    {
        auto mkEv = [](uint16_t type, uint16_t code, int32_t val) {
            struct input_event e {};
            e.type = type;
            e.code = code;
            e.value = val;
            return e;
        };
        TouchTapStabilizer stab;
        std::vector<struct input_event> out;
        // 6a. Stationary tap at (240, 240) with 3 micro-jitter frames (1..5px & width-only) -> ONLY DOWN + UP emitted!
        stab.processEvent(mkEv(EV_ABS, ABS_MT_SLOT, 0), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_TRACKING_ID, 10), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_X, 240), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_Y, 240), &out);
        stab.processEvent(mkEv(EV_KEY, BTN_TOUCH, 1), &out);
        if (!stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || !stab.tapLatched()) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer did not emit/latch DOWN\n");
            return 1;
        }
        const size_t afterDown = out.size();
        // Jitter #1: width-only change (dd:0,0)
        stab.processEvent(mkEv(EV_ABS, ABS_MT_WIDTH_MAJOR, 18), &out);
        if (stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || out.size() != afterDown) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer failed to suppress width-only jitter\n");
            return 1;
        }
        // Jitter #2: (-3, +5) px within 8px deadzone
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_X, 237), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_Y, 245), &out);
        if (stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || out.size() != afterDown) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer failed to suppress 5px tap jitter\n");
            return 1;
        }
        // Finger UP -> emitted immediately & unlatches
        stab.processEvent(mkEv(EV_ABS, ABS_MT_TRACKING_ID, -1), &out);
        stab.processEvent(mkEv(EV_KEY, BTN_TOUCH, 0), &out);
        if (!stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || stab.tapLatched() ||
            stab.suppressedFrames() != 2u) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer UP handling mismatch (suppressed=%llu)\n",
                         static_cast<unsigned long long>(stab.suppressedFrames()));
            return 1;
        }

        // 6b. Drag >8px breaks latch immediately and passes subsequent frames verbatim
        out.clear();
        stab.processEvent(mkEv(EV_ABS, ABS_MT_TRACKING_ID, 11), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_X, 100), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_Y, 200), &out);
        stab.processEvent(mkEv(EV_KEY, BTN_TOUCH, 1), &out);
        stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out);
        // Move Y by +4 (suppressed), then X by +12 (exceeds 8px -> breaks latch & injects synced Y=204!)
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_Y, 204), &out);
        stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out);
        const size_t beforeDrag = out.size();
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_X, 112), &out);
        if (!stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || stab.tapLatched()) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer failed to break latch on 12px drag\n");
            return 1;
        }
        bool sawSyncedY = false;
        for (size_t i = beforeDrag; i < out.size(); ++i) {
            if (out[i].type == EV_ABS && out[i].code == ABS_MT_POSITION_Y && out[i].value == 204) {
                sawSyncedY = true;
            }
        }
        if (!sawSyncedY) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer did not sync Y=204 on latch-break frame\n");
            return 1;
        }

        // 6c. Palm-cover (>=80 WIDTH_MAJOR) bypasses latch immediately (palm-to-sleep intact)
        stab.reset();
        out.clear();
        stab.processEvent(mkEv(EV_ABS, ABS_MT_TRACKING_ID, 12), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_X, 240), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_POSITION_Y, 240), &out);
        stab.processEvent(mkEv(EV_KEY, BTN_TOUCH, 1), &out);
        stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out);
        stab.processEvent(mkEv(EV_ABS, ABS_MT_WIDTH_MAJOR, 120), &out);
        if (!stab.processEvent(mkEv(EV_SYN, SYN_REPORT, 0), &out) || stab.tapLatched()) {
            std::fprintf(stderr, "[FAIL] TouchTapStabilizer blocked palm-cover frame\n");
            return 1;
        }
    }

    std::printf("[PASS] gw_bezel_daemon v2.1 self-test: OPPO-512x rotary(104..560), uniform 1:1 detent & <=64 slice pacing, "
                "gentle velocity(1.0x..1.35x), CS40L26 haptics, TouchTapStabilizer(8px deadzone/drag/palm), UDP IPC OK\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--self-test") == 0) {
        return runSelfTest();
    }

    signal(SIGINT, handleSignal);
    signal(SIGTERM, handleSignal);
    signal(SIGPIPE, SIG_IGN);

    ALOGI("Starting gw_bezel_daemon v2 (SM-L705F Samsung-tuned rotary/haptic bezel enhancer)");

    int touchFd = -1; // Created lazily ONLY in TOUCH mode so sec_touchscreen stays sole touchscreen!
    int rotaryFd = createUinputRotaryDevice();
    int udpFd = openControlUdpSocket(kControlPort);

    BezelHapticClient hapticClient;
    hapticClient.start();

    BezelController ctrl(touchFd, rotaryFd, &hapticClient);
    if (loadConfigFile(kConfigPath, kConfigTmpPath, &ctrl.config())) {
        ALOGI("Loaded saved config: %s", serializeConfig(ctrl.config()).c_str());
    } else {
        ALOGI("Using v2 Samsung-tuned default config: %s", serializeConfig(ctrl.config()).c_str());
    }
    syncLazyTouchDevice(ctrl.config().mode, &touchFd, &ctrl);

    int bezelFd = -1;
    int touchScrFd = -1;
    int touchMirrorFd = -1;
    bool touchGrabbed = false;
    TouchTapStabilizer tapStabilizer;
    std::vector<struct input_event> mirrorOut;
    mirrorOut.reserve(32);
    int pendingWheel = 0;
    int pendingAngle = -1;
    bool droppedFrame = false;
    bool physDown = false;
    int physX = -1;
    int physY = -1;
    bool physCancel = false;
    int64_t lastProbeMs = 0;

    auto closeTouchscreen = [&]() {
        if (touchScrFd >= 0) {
            if (touchGrabbed) (void)ioctl(touchScrFd, EVIOCGRAB, 0);
            close(touchScrFd);
            touchScrFd = -1;
        }
        touchGrabbed = false;
        destroyUinputDevice(&touchMirrorFd, "sec_touchscreen_mirror");
        tapStabilizer.reset();
        physDown = false;
    };

    while (gRunning.load(std::memory_order_acquire)) {
        const int64_t nowMs = monotonicMs();
        if ((bezelFd < 0 || touchScrFd < 0) && (nowMs - lastProbeMs) >= 1000) {
            lastProbeMs = nowMs;
            if (bezelFd < 0) {
                int initAngle = -1;
                bool grabbed = false;
                bezelFd = findAndOpenBezelDevice(&initAngle, &grabbed,
                                                  shouldGrabBezel(ctrl.config().enabled,
                                                                  ctrl.config().mode,
                                                                  touchFd, rotaryFd));
                if (bezelFd >= 0) {
                    pendingWheel = 0;
                    pendingAngle = -1;
                    droppedFrame = false;
                    ctrl.resetInputState();
                    ctrl.setGrabbed(grabbed);
                    if (initAngle >= 0) ctrl.setLastAngle(initAngle);
                }
            }
            if (touchScrFd < 0) {
                touchScrFd = findAndOpenTouchscreenDevice(&touchMirrorFd, &touchGrabbed);
                tapStabilizer.reset();
            }
        }

        struct pollfd pfds[3];
        int nfds = 0;
        int bezelIdx = -1;
        int touchScrIdx = -1;
        int udpIdx = -1;
        if (bezelFd >= 0) {
            bezelIdx = nfds++;
            pfds[bezelIdx].fd = bezelFd;
            pfds[bezelIdx].events = POLLIN;
            pfds[bezelIdx].revents = 0;
        }
        if (touchScrFd >= 0) {
            touchScrIdx = nfds++;
            pfds[touchScrIdx].fd = touchScrFd;
            pfds[touchScrIdx].events = POLLIN;
            pfds[touchScrIdx].revents = 0;
        }
        if (udpFd >= 0) {
            udpIdx = nfds++;
            pfds[udpIdx].fd = udpFd;
            pfds[udpIdx].events = POLLIN;
            pfds[udpIdx].revents = 0;
        }

        // Zero idle CPU wakeups: block indefinitely (-1) whenever bezel is open and idle!
        // Only wake every 8ms (125Hz) while draining smooth scroll slices or waiting for touch release.
        int timeoutMs = -1;
        if (bezelFd < 0 || touchScrFd < 0) {
            timeoutMs = 1000;
        } else if (ctrl.needsFastTick()) {
            timeoutMs = static_cast<int>(kPacerIntervalMs);
        }

        int prc = (nfds > 0) ? poll(pfds, static_cast<nfds_t>(nfds), timeoutMs) : 0;
        if (nfds == 0) {
            usleep(200000);
            continue;
        }
        if (prc < 0 && errno != EINTR) {
            usleep(50000);
            continue;
        }

        const int64_t evNowMs = monotonicMs();

        if (touchScrIdx >= 0) {
            if (pfds[touchScrIdx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                closeTouchscreen();
            } else if (pfds[touchScrIdx].revents & POLLIN) {
                struct input_event tevs[64];
                for (;;) {
                    ssize_t r = read(touchScrFd, tevs, sizeof(tevs));
                    if (r < 0 && errno == EINTR) continue;
                    if (r <= 0) {
                        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                            closeTouchscreen();
                        }
                        break;
                    }
                    const size_t cnt = static_cast<size_t>(r) / sizeof(struct input_event);
                    for (size_t i = 0; i < cnt; ++i) {
                        const auto& ev = tevs[i];
                        if (touchGrabbed && touchMirrorFd >= 0) {
                            mirrorOut.clear();
                            if (tapStabilizer.processEvent(ev, &mirrorOut) && !mirrorOut.empty()) {
                                for (auto& me : mirrorOut) {
                                    me.time.tv_sec = 0;
                                    me.time.tv_usec = 0;
                                }
                                (void)write(touchMirrorFd, mirrorOut.data(),
                                            mirrorOut.size() * sizeof(struct input_event));
                            }
                        }
                        if (ev.type == EV_ABS) {
                            if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) physX = ev.value;
                            else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) physY = ev.value;
                            else if (ev.code == ABS_MT_TRACKING_ID) physDown = (ev.value >= 0);
                        } else if (ev.type == EV_KEY) {
                            if (ev.code == BTN_TOUCH) physDown = (ev.value != 0);
                            else if (ev.code == 0x02be && ev.value != 0) physCancel = true;
                        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                            ctrl.onPhysicalTouchFrame(physDown, physX, physY, physCancel, monotonicMs());
                            physCancel = false;
                        }
                    }
                }
            }
        }

        if (bezelIdx >= 0) {
            if (pfds[bezelIdx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("Bezel input device closed/error; will reopen");
                close(bezelFd);
                bezelFd = -1;
                pendingWheel = 0;
                pendingAngle = -1;
                droppedFrame = false;
                ctrl.resetInputState();
                ctrl.setGrabbed(false);
            } else if (pfds[bezelIdx].revents & POLLIN) {
                struct input_event evs[32];
                for (;;) {
                    ssize_t r = read(bezelFd, evs, sizeof(evs));
                    if (r < 0 && errno == EINTR) continue;
                    if (r <= 0) {
                        if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                            ALOGW("Bezel device read ended; releasing original device");
                            close(bezelFd);
                            bezelFd = -1;
                            pendingWheel = 0;
                            pendingAngle = -1;
                            droppedFrame = false;
                            ctrl.resetInputState();
                            ctrl.setGrabbed(false);
                        }
                        break;
                    }
                    if (static_cast<size_t>(r) % sizeof(struct input_event) != 0) {
                        pendingWheel = 0;
                        pendingAngle = -1;
                        droppedFrame = true;
                        ctrl.resetInputState();
                        continue;
                    }
                    size_t count = static_cast<size_t>(r) / sizeof(struct input_event);
                    for (size_t i = 0; i < count; ++i) {
                        const auto& ev = evs[i];
                        if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                            pendingWheel = 0;
                            pendingAngle = -1;
                            droppedFrame = true;
                            ctrl.resetInputState();
                            continue;
                        }
                        if (droppedFrame) {
                            // Drop the partial frame through its next SYN_REPORT;
                            // relative deltas cannot be recovered. Resync angle only.
                            if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                                struct input_absinfo ai {};
                                if (ioctl(bezelFd, EVIOCGABS(ABS_MISC), &ai) == 0 &&
                                    ai.value >= 0 && ai.value <= 59) ctrl.setLastAngle(ai.value);
                                droppedFrame = false;
                            }
                            continue;
                        }
                        if (ev.type == EV_ABS && ev.code == ABS_MISC) {
                            pendingAngle = ev.value;
                        } else if (ev.type == EV_REL && ev.code == REL_WHEEL) {
                            pendingWheel = accumulateWheel(pendingWheel, ev.value);
                        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                            if (pendingWheel != 0 || pendingAngle >= 0) {
                                ctrl.onRawDetent(pendingWheel, pendingAngle, monotonicMs());
                            }
                            pendingWheel = 0;
                            pendingAngle = -1;
                        }
                    }
                }
            }
        }

        if (udpIdx >= 0 && (pfds[udpIdx].revents & POLLIN)) {
            char rx[512];
            struct sockaddr_in peer {};
            socklen_t peerLen = sizeof(peer);
            for (;;) {
                ssize_t n = recvfrom(udpFd, rx, sizeof(rx) - 1, 0,
                                     reinterpret_cast<struct sockaddr*>(&peer), &peerLen);
                if (n <= 0) break;
                rx[n] = '\0';
                const std::string command(rx, static_cast<size_t>(n));
                std::string reply = ctrl.handleControlCommand(command, kConfigPath, kConfigTmpPath);
                if (reply.rfind("OK ", 0) == 0 && command.rfind("GET", 0) != 0) {
                    syncLazyTouchDevice(ctrl.config().mode, &touchFd, &ctrl);
                }
                const bool desiredGrab = shouldGrabBezel(ctrl.config().enabled,
                                                         ctrl.config().mode,
                                                         touchFd, rotaryFd);
                // A successful settings mutation may release/reacquire the existing
                // detent node only; touch tap-jitter mirror stays independent.
                if (reply.rfind("OK ", 0) == 0 && command.rfind("GET", 0) != 0 &&
                    bezelFd >= 0 && desiredGrab != ctrl.grabbed()) {
                    pendingWheel = 0;
                    pendingAngle = -1;
                    droppedFrame = true; // discard partial/buffered relative frame
                    if (desiredGrab) {
                        if (ioctl(bezelFd, EVIOCGRAB, 1) == 0) ctrl.setGrabbed(true);
                        else ALOGW("Bezel reacquire failed; original input only");
                    } else {
                        if (ioctl(bezelFd, EVIOCGRAB, 0) != 0) {
                            // Closing the existing fd releases a kernel grab.
                            close(bezelFd);
                            bezelFd = -1;
                        }
                        ctrl.setGrabbed(false);
                    }
                    // Refresh status after the ownership transition; no duplicate SET.
                    reply = ctrl.handleControlCommand("GET", nullptr, nullptr);
                }
                (void)sendto(udpFd, reply.data(), reply.size(), 0,
                             reinterpret_cast<struct sockaddr*>(&peer), peerLen);
            }
        }

        ctrl.tick(evNowMs);
    }

    hapticClient.stop();
    closeTouchscreen();
    if (bezelFd >= 0) {
        ioctl(bezelFd, EVIOCGRAB, 0);
        close(bezelFd);
    }
    if (udpFd >= 0) close(udpFd);
    destroyUinputDevice(&touchFd, "gw_bezel_touch");
    destroyUinputDevice(&rotaryFd, "gw_bezel_rotary");
    return 0;
}
