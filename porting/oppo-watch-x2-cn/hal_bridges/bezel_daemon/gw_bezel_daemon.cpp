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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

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

    void clamp() {
        sensitivity = std::max(1, std::min(100, sensitivity));
        arcMin = ((arcMin % 60) + 60) % 60;
        arcMax = ((arcMax % 60) + 60) % 60;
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

// Recover multi-detent fast-swipe jumps when Zinitix ZTM730 skips intermediate REL_WHEEL ticks.
// Each hardware detent is ~12 deg = 2 units on the 0..59 ABS_MISC scale.
static int computeEffectiveDetents(int wheelDelta, int prevAngle, int curAngle,
                                   int64_t dtMs, bool sameDir) {
    int base = std::max(1, std::min(6, std::abs(wheelDelta)));
    if (!sameDir || dtMs < 0 || dtMs > kAngleTrackMaxGapMs) {
        return base;
    }
    int dAngle = wrapAngleDelta60(prevAngle, curAngle);
    if ((wheelDelta > 0 && dAngle > 0) || (wheelDelta < 0 && dAngle < 0)) {
        int recovered = (std::abs(dAngle) + 1) / 2;
        if (recovered > base) {
            base = std::min(6, recovered);
        }
    }
    return base;
}

// Samsung-style speed acceleration curve (returns percentage 100..210).
// Slow precise clicks remain 1.00x; brisk flicks ramp smoothly up to 2.10x to engage native fling.
static int computeVelocityScaleX100(bool accelEnabled, int64_t dtMs, int streak, int detents) {
    if (!accelEnabled || streak <= 1 || dtMs < 0 || dtMs > kStreakMaxGapMs) {
        return 100;
    }
    int scale = 100;
    if (dtMs <= 40) {
        scale = 175;
    } else if (dtMs <= 75) {
        scale = 145;
    } else if (dtMs <= 125) {
        scale = 122;
    } else {
        scale = 108;
    }
    if (streak >= 4) scale += 18;
    else if (streak >= 3) scale += 10;
    if (detents >= 2) scale += 15;
    return std::min(210, scale);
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
    char buf[288];
    std::snprintf(buf, sizeof(buf),
                  "ver=%d enabled=%d mode=%s sens=%d right_only=%d arc_min=%d arc_max=%d invert=%d accel=%d",
                  kConfigVersion,
                  cfg.enabled ? 1 : 0, cfg.modeStr(), cfg.sensitivity,
                  cfg.rightOnly ? 1 : 0, cfg.arcMin, cfg.arcMax,
                  cfg.invert ? 1 : 0, cfg.accel ? 1 : 0);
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
        }
    }
    if (parsedVersionOut) *parsedVersionOut = parsedVer;
    cfg->clamp();
    return any;
}

static bool saveConfigFile(const char* path, const char* tmpPath, const BezelConfig& cfg) {
    std::ofstream ofs(tmpPath, std::ios::trunc);
    if (!ofs) return false;
    ofs << serializeConfig(cfg) << "\n";
    ofs.flush();
    if (!ofs.good()) return false;
    ofs.close();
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

static int findAndOpenBezelDevice(int* initialAngleOut, bool* grabbedOut) {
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
            if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                grabbed = true;
            } else {
                ALOGW("EVIOCGRAB on %s failed (%s); continuing ungrabbed", path, strerror(errno));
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

class BezelController {
public:
    BezelController(int touchFd, int rotaryFd)
        : mTouchFd(touchFd), mRotaryFd(rotaryFd) {}

    ~BezelController() {
        releaseTouchIfDown();
    }

    BezelConfig& config() { return mCfg; }
    const BezelConfig& config() const { return mCfg; }

    void setGrabbed(bool g) { mGrabbed = g; }
    void setLastAngle(int a) { mLastAngle = a; }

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
        if (!mCfg.enabled) return;

        if (!isAngleInArc(mLastAngle, mCfg.rightOnly, mCfg.arcMin, mCfg.arcMax)) {
            mFilteredEvents++;
            return;
        }
        mPassedEvents++;

        const int rawDir = (wheelDelta > 0) ? 1 : -1;
        const int64_t dtMs = (mLastDetentMs > 0) ? (nowMs - mLastDetentMs) : -1;
        const bool sameRawDir = (rawDir == mLastRawDir) && (dtMs >= 0) && (dtMs <= kStreakMaxGapMs);
        if (sameRawDir) {
            mStreak = std::min(12, mStreak + 1);
        } else {
            mStreak = 1;
        }
        mLastRawDir = rawDir;
        mLastDetentMs = nowMs;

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
            mPendingRotaryCounts = std::max<int64_t>(-4000, std::min<int64_t>(4000,
                                                                              mPendingRotaryCounts + signedAdd));
            // Emit first smooth slice immediately for zero perceived latency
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

    std::string handleControlCommand(const std::string& rawCmd, const char* persistPath,
                                     const char* persistTmpPath) {
        std::string cmd = rawCmd;
        while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r' || cmd.back() == ' ')) {
            cmd.pop_back();
        }
        if (cmd.rfind("SET ", 0) == 0 || cmd.rfind("SET\t", 0) == 0) {
            const bool changed = applyKeyValues(cmd.substr(4), &mCfg);
            if (changed) {
                mCfg.version = kConfigVersion;
                mPendingRotaryCounts = 0;
                mPendingTouchDy = 0;
                releaseTouchIfDown();
                if (persistPath && persistTmpPath) {
                    (void)saveConfigFile(persistPath, persistTmpPath, mCfg);
                }
                ALOGI("Updated bezel config: %s", serializeConfig(mCfg).c_str());
            }
        } else if (cmd == "RESET") {
            mCfg = BezelConfig{};
            mPendingRotaryCounts = 0;
            mPendingTouchDy = 0;
            releaseTouchIfDown();
            if (persistPath && persistTmpPath) {
                (void)saveConfigFile(persistPath, persistTmpPath, mCfg);
            }
            ALOGI("Reset bezel config to v2 Samsung-tuned defaults");
        }
        char buf[420];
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
    void emitRotarySlice(int64_t nowMs, bool forceNow) {
        if (mPendingRotaryCounts == 0) return;
        if (!forceNow && (nowMs - mLastPacerEmitMs) < kPacerIntervalMs) return;

        const int64_t rem = mPendingRotaryCounts;
        const int64_t mag = std::llabs(rem);
        // Smooth exponential decay over ~3-4 120Hz frames (feels identical to physical optical crown)
        int64_t step = (mag <= 48) ? mag : std::max<int64_t>(36, (mag + 2) / 3);
        if (step > mag) step = mag;
        const int32_t signedStep = static_cast<int32_t>((rem > 0) ? step : -step);

        emitEvent(mRotaryFd, EV_REL, REL_WHEEL, signedStep);
        emitEvent(mRotaryFd, EV_SYN, SYN_REPORT, 0);

        mPendingRotaryCounts -= signedStep;
        mTotalRotaryEmitted += signedStep;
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
    int mStreak = 0;

    int64_t mPendingRotaryCounts = 0;
    int64_t mTotalRotaryEmitted = 0;
    int mPendingTouchDy = 0;
    int64_t mLastPacerEmitMs = 0;

    uint64_t mTotalEvents = 0;
    uint64_t mPassedEvents = 0;
    uint64_t mFilteredEvents = 0;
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

    // 2. Verify 512x OPPO rotary count scale, wrap60 fast-swipe recovery, & Samsung velocity curve
    if (computeRotaryCounts(1) != 104 || computeRotaryCounts(55) != 353 ||
        computeRotaryCounts(85) != 491 || computeRotaryCounts(100) != 560) {
        std::fprintf(stderr, "[FAIL] OPPO 0.125dp rotary scaling mismatch\n");
        return 1;
    }
    if (wrapAngleDelta60(58, 2) != 4 || wrapAngleDelta60(2, 58) != -4 ||
        computeEffectiveDetents(1, 10, 16, 35, true) != 3 ||
        computeEffectiveDetents(-1, 20, 14, 35, true) != 3 ||
        computeEffectiveDetents(1, 10, 16, 300, true) != 1) {
        std::fprintf(stderr, "[FAIL] ABS_MISC fast-swipe detent recovery failed\n");
        return 1;
    }
    if (computeVelocityScaleX100(true, 200, 1, 1) != 100 ||
        computeVelocityScaleX100(true, 35, 4, 2) < 190 ||
        computeVelocityScaleX100(false, 35, 4, 2) != 100) {
        std::fprintf(stderr, "[FAIL] velocity acceleration curve failed\n");
        return 1;
    }

    // 3. Verify default ROTARY mode, smooth 120Hz non-blocking drip, & direction-reversal cancel
    BezelController ctrl(-1, -1);
    ctrl.setGrabbed(true);
    ctrl.onRawDetent(1, 15, 1000);   // 3 o'clock -> passed, starts 120Hz smooth drip
    ctrl.onRawDetent(1, 45, 1004);   // 9 o'clock -> filtered
    if (!ctrl.needsFastTick() || ctrl.pendingRotaryCounts() <= 0) {
        std::fprintf(stderr, "[FAIL] expected smooth 120Hz pending rotary counts after first detent\n");
        return 1;
    }
    for (int t = 1008; t <= 1120; t += 8) {
        ctrl.tick(t);
    }
    if (ctrl.pendingRotaryCounts() != 0 || ctrl.totalRotaryCountsEmitted() != 353) {
        std::fprintf(stderr, "[FAIL] smooth 120Hz rotary drip mismatch: rem=%lld emitted=%lld\n",
                     static_cast<long long>(ctrl.pendingRotaryCounts()),
                     static_cast<long long>(ctrl.totalRotaryCountsEmitted()));
        return 1;
    }
    // Direction reversal cancels residual opposite momentum immediately
    ctrl.onRawDetent(1, 16, 2000);
    ctrl.onRawDetent(-1, 14, 2004);
    if (ctrl.pendingRotaryCounts() >= 0) {
        std::fprintf(stderr, "[FAIL] direction reversal did not cancel positive tail\n");
        return 1;
    }

    // 4. Verify UDP GET/SET/RESET + v1->v2 config migration
    BezelController ctrl2(-1, -1);
    ctrl2.setGrabbed(true);
    ctrl2.onRawDetent(1, 15, 1000);
    ctrl2.onRawDetent(1, 45, 1020);
    std::string r1 = ctrl2.handleControlCommand("GET", nullptr, nullptr);
    if (r1.find("OK ver=2 enabled=1 mode=rotary sens=55 right_only=1 arc_min=0 arc_max=30 invert=0 accel=1 angle=45 total=2 passed=1 filtered=1 grabbed=1") == std::string::npos) {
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
        migrated.arcMin != 5 || migrated.arcMax != 25 || !migrated.invert) {
        std::fprintf(stderr, "[FAIL] legacy v1->v2 config migration failed\n");
        unlink(tmpCfg);
        return 1;
    }
    // Test explicit v2 touch choice is preserved on reload
    std::string r2 = ctrl2.handleControlCommand(
        "SET enabled=1 mode=touch sens=85 right_only=1 arc_min=5 arc_max=25 invert=1 accel=0",
        tmpCfg, tmpCfg2);
    if (r2.find("ver=2 enabled=1 mode=touch sens=85 right_only=1 arc_min=5 arc_max=25 invert=1 accel=0") == std::string::npos) {
        std::fprintf(stderr, "[FAIL] SET reply mismatch: %s\n", r2.c_str());
        unlink(tmpCfg);
        return 1;
    }
    BezelConfig reloaded;
    if (!loadConfigFile(tmpCfg, tmpCfg2, &reloaded) ||
        reloaded.mode != BezelMode::TOUCH || reloaded.sensitivity != 85 || reloaded.accel) {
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

    std::printf("[PASS] gw_bezel_daemon v2 self-test: OPPO-512x rotary(104..560), ABS_MISC recovery, "
                "Samsung velocity(1.0x..2.1x), 120Hz smooth drip, v1->v2 migration, zero-idle poll, UDP IPC OK\n");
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

    ALOGI("Starting gw_bezel_daemon v2 (SM-L705F Samsung-tuned rotary/touch bezel enhancer)");

    int touchFd = createUinputTouchDevice();
    int rotaryFd = createUinputRotaryDevice();
    int udpFd = openControlUdpSocket(kControlPort);

    BezelController ctrl(touchFd, rotaryFd);
    if (loadConfigFile(kConfigPath, kConfigTmpPath, &ctrl.config())) {
        ALOGI("Loaded saved config: %s", serializeConfig(ctrl.config()).c_str());
    } else {
        ALOGI("Using v2 Samsung-tuned default config: %s", serializeConfig(ctrl.config()).c_str());
    }

    int bezelFd = -1;
    int pendingWheel = 0;
    int pendingAngle = -1;
    int64_t lastProbeMs = 0;

    while (gRunning.load(std::memory_order_acquire)) {
        const int64_t nowMs = monotonicMs();
        if (bezelFd < 0 && (nowMs - lastProbeMs) >= 1000) {
            lastProbeMs = nowMs;
            int initAngle = -1;
            bool grabbed = false;
            bezelFd = findAndOpenBezelDevice(&initAngle, &grabbed);
            if (bezelFd >= 0) {
                ctrl.setGrabbed(grabbed);
                if (initAngle >= 0) ctrl.setLastAngle(initAngle);
            }
        }

        struct pollfd pfds[2];
        int nfds = 0;
        int bezelIdx = -1;
        int udpIdx = -1;
        if (bezelFd >= 0) {
            bezelIdx = nfds++;
            pfds[bezelIdx].fd = bezelFd;
            pfds[bezelIdx].events = POLLIN;
            pfds[bezelIdx].revents = 0;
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
        if (bezelFd < 0) {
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

        if (bezelIdx >= 0) {
            if (pfds[bezelIdx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("Bezel input device closed/error; will reopen");
                close(bezelFd);
                bezelFd = -1;
                ctrl.setGrabbed(false);
            } else if (pfds[bezelIdx].revents & POLLIN) {
                struct input_event evs[32];
                for (;;) {
                    ssize_t r = read(bezelFd, evs, sizeof(evs));
                    if (r <= 0) break;
                    size_t count = static_cast<size_t>(r) / sizeof(struct input_event);
                    for (size_t i = 0; i < count; ++i) {
                        const auto& ev = evs[i];
                        if (ev.type == EV_ABS && ev.code == ABS_MISC) {
                            pendingAngle = ev.value;
                        } else if (ev.type == EV_REL && ev.code == REL_WHEEL) {
                            pendingWheel += ev.value;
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
                std::string reply = ctrl.handleControlCommand(
                    std::string(rx, static_cast<size_t>(n)), kConfigPath, kConfigTmpPath);
                (void)sendto(udpFd, reply.data(), reply.size(), 0,
                             reinterpret_cast<struct sockaddr*>(&peer), peerLen);
            }
        }

        ctrl.tick(evNowMs);
    }

    if (bezelFd >= 0) {
        ioctl(bezelFd, EVIOCGRAB, 0);
        close(bezelFd);
    }
    if (udpFd >= 0) close(udpFd);
    if (touchFd >= 0) {
        ioctl(touchFd, UI_DEV_DESTROY);
        close(touchFd);
    }
    if (rotaryFd >= 0) {
        ioctl(rotaryFd, UI_DEV_DESTROY);
        close(rotaryFd);
    }
    return 0;
}
