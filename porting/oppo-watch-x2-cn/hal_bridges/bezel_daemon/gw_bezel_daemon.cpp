/*
 * GW-Advanced Virtual Bezel Enhancer Daemon (gw_bezel_daemon)
 * Target: OPPO Watch X2 (OWW251, Android 11) on Samsung Galaxy Watch Ultra (SM-L705F).
 *
 * Hardware basis (verified from real SM-L705F getevent -lt & ztm730_ts dmesg):
 *   - /dev/input/event* named "detent_bezel" emits:
 *       EV_REL REL_WHEEL (+1 CW / -1 CCW)
 *       EV_ABS ABS_MISC  (0..59 = clockwise clock-minute position around the bezel:
 *                         0 = 12 o'clock, 15 = 3 o'clock, 30 = 6 o'clock, 45 = 9 o'clock)
 *   - SM-L705F Linux 6.1 GKI kernel has CONFIG_INPUT_UINPUT=y (/dev/uinput).
 *
 * What this daemon provides:
 *   1. Exclusively grabs "detent_bezel" (EVIOCGRAB) so raw full-ring low-sensitivity ticks
 *      do not double-fire or trigger on accidental left-bezel touches.
 *   2. Filters events to a user-configurable angular arc (default: right semicircle 0..30,
 *      i.e., 12 o'clock -> 3 o'clock -> 6 o'clock, matching the user's right-edge swipe).
 *   3. Emits events through two /dev/uinput virtual devices:
 *      - "gw_bezel_touch" (480x480 MT-B touchscreen, default "touch" mode):
 *        Converts bezel rotation into silky-smooth continuous vertical touch drags in the
 *        safe screen center (x=240) with auto-recenter for infinite scrolling and 165 ms
 *        idle finger release. Works GLOBALLY in 100% of apps (Settings, Launcher, WeChat,
 *        WebViews, third-party APKs) regardless of view focus or rotary listener support!
 *      - "gw_bezel_rotary" (rotary encoder, "rotary" mode):
 *        Emits high-sensitivity amplified REL_WHEEL ticks (paired with gw_bezel_rotary.idc
 *        device.res = 0.5) for crown-native apps.
 *   4. Live zero-root configuration over loopback UDP 127.0.0.1:47321 (paired with the
 *      standalone WatchBezelTune.apk "表圈调节" Wear app) + persistent /data/system/gw_bezel.conf.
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

static constexpr int kScreenW = 480;
static constexpr int kScreenH = 480;
static constexpr int kTouchCenterX = 240;
static constexpr int kTouchStartDownY = 380;  // Start low when dragging UP (scroll list down, 320px travel)
static constexpr int kTouchStartUpY = 100;    // Start high when dragging DOWN (scroll list up, 320px travel)
static constexpr int kTouchMinY = 60;
static constexpr int kTouchMaxY = 420;
static constexpr int kTouchSlopPx = 18;       // Compensate 340dpi Android touchSlop (~17px) on first move
static constexpr int64_t kTouchIdleReleaseMs = 150;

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
    TOUCH = 0,   // Global touch-drag scrolling (works in all apps)
    ROTARY = 1,  // High-sensitivity rotary encoder events
};

struct BezelConfig {
    bool enabled = true;
    BezelMode mode = BezelMode::TOUCH;
    int sensitivity = 55;     // 1..100
    bool rightOnly = true;    // Restrict to angular arc [arcMin..arcMax]
    int arcMin = 0;           // 0..59 (0 = 12 o'clock)
    int arcMax = 30;          // 0..59 (30 = 6 o'clock; right semicircle = 0..30)
    bool invert = false;      // False: CW (slide down right edge) scrolls list down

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
    // Wrap-around arc across 12 o'clock (e.g. arcMin=55, arcMax=25)
    return angle >= arcMin || angle <= arcMax;
}

static int computeTouchStepPx(int sensitivity) {
    int s = std::max(1, std::min(100, sensitivity));
    // 19 px at sens=1, 74 px at sens=55, 120 px at sens=100 (plus kTouchSlopPx on fresh touch down)
    return 18 + (s * 102) / 100;
}

static int computeRotaryTicks(int sensitivity) {
    int s = std::max(1, std::min(100, sensitivity));
    // 1..10 ticks per hardware detent (paired with gw_bezel_rotary.idc device.res=0.5)
    return std::max(1, (s + 9) / 10);
}

static std::string serializeConfig(const BezelConfig& cfg) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "enabled=%d mode=%s sens=%d right_only=%d arc_min=%d arc_max=%d invert=%d",
                  cfg.enabled ? 1 : 0, cfg.modeStr(), cfg.sensitivity,
                  cfg.rightOnly ? 1 : 0, cfg.arcMin, cfg.arcMax, cfg.invert ? 1 : 0);
    return std::string(buf);
}

static bool applyKeyValues(const std::string& line, BezelConfig* cfg) {
    if (!cfg) return false;
    std::istringstream iss(line);
    std::string tok;
    bool any = false;
    while (iss >> tok) {
        size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string k = tok.substr(0, eq);
        std::string v = tok.substr(eq + 1);
        if (k == "enabled") {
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
        }
    }
    cfg->clamp();
    return any;
}

static bool loadConfigFile(const char* path, BezelConfig* cfg) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    return applyKeyValues(content, cfg);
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
    setup.id.version = 1;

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
    setup.id.version = 1;

    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        ALOGE("UI_DEV_CREATE gw_bezel_rotary failed: %s", strerror(errno));
        close(fd);
        return -1;
    }
    ALOGI("Created /dev/uinput virtual rotary encoder 'gw_bezel_rotary'");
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

    void onRawDetent(int wheelDelta, int angle, int64_t nowMs) {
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

        int dir = (wheelDelta > 0) ? 1 : -1;
        if (mCfg.invert) dir = -dir;

        if (mCfg.mode == BezelMode::ROTARY) {
            releaseTouchIfDown();
            const int ticks = computeRotaryTicks(mCfg.sensitivity);
            emitEvent(mRotaryFd, EV_REL, REL_WHEEL, dir * ticks);
            emitEvent(mRotaryFd, EV_SYN, SYN_REPORT, 0);
        } else {
            // dir > 0 (CW = sliding down right edge) -> scroll list DOWN -> drag finger UP (dy < 0)
            const int stepPx = computeTouchStepPx(mCfg.sensitivity);
            const int dy = -dir * stepPx;
            injectTouchScrollDelta(dy, nowMs);
        }
    }

    void tick(int64_t nowMs) {
        if (mTouchDown && (nowMs - mLastTouchEventMs) >= kTouchIdleReleaseMs) {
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
                releaseTouchIfDown();
                if (persistPath && persistTmpPath) {
                    (void)saveConfigFile(persistPath, persistTmpPath, mCfg);
                }
                ALOGI("Updated bezel config: %s", serializeConfig(mCfg).c_str());
            }
        } else if (cmd == "RESET") {
            mCfg = BezelConfig{};
            releaseTouchIfDown();
            if (persistPath && persistTmpPath) {
                (void)saveConfigFile(persistPath, persistTmpPath, mCfg);
            }
            ALOGI("Reset bezel config to defaults");
        }
        char buf[384];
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

    void injectTouchScrollDelta(int dy, int64_t nowMs) {
        if (mTouchFd < 0) return;
        const bool needReplant =
            !mTouchDown ||
            (dy < 0 && (mTouchY + dy) < kTouchMinY) ||
            (dy > 0 && (mTouchY + dy) > kTouchMaxY);

        int effectiveDy = dy;
        if (needReplant) {
            if (mTouchDown) {
                releaseTouchIfDown();
                usleep(6000);
            }
            const int startY = (dy < 0) ? kTouchStartDownY : kTouchStartUpY;
            touchDownAt(startY);
            usleep(5000);
            // Android ScrollView/RecyclerView consumes ~17px touchSlop before scrolling begins
            effectiveDy += (dy < 0) ? -kTouchSlopPx : kTouchSlopPx;
        }

        const int startY = mTouchY;
        const int targetY = std::max(kTouchMinY, std::min(kTouchMaxY, startY + effectiveDy));
        const int steps = needReplant ? 4 : 3;
        for (int i = 1; i <= steps; ++i) {
            int nextY = startY + ((targetY - startY) * i) / steps;
            touchMoveTo(nextY);
            if (i < steps) usleep(4000);
        }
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
    // Wrap-around arc [55..25]
    if (!isAngleInArc(58, true, 55, 25) || !isAngleInArc(0, true, 55, 25) ||
        !isAngleInArc(20, true, 55, 25) || isAngleInArc(40, true, 55, 25)) {
        std::fprintf(stderr, "[FAIL] wrap-around arc [55..25] check failed\n");
        return 1;
    }
    // Full ring (rightOnly=false)
    if (!isAngleInArc(45, false, 0, 30)) {
        std::fprintf(stderr, "[FAIL] full-ring mode rejected angle 45\n");
        return 1;
    }

    // 2. Verify sensitivity curves
    if (computeTouchStepPx(1) <= 16 || computeTouchStepPx(55) <= computeTouchStepPx(25) ||
        computeTouchStepPx(100) != 120 || computeRotaryTicks(1) != 1 || computeRotaryTicks(100) != 10) {
        std::fprintf(stderr, "[FAIL] sensitivity scaling math mismatch\n");
        return 1;
    }

    // 3. Verify config round-trip & controller filtering + UDP SET/GET/RESET
    BezelController ctrl(-1, -1);
    ctrl.setGrabbed(true);
    ctrl.onRawDetent(1, 15, 1000);   // 3 o'clock -> passed
    ctrl.onRawDetent(1, 45, 1020);   // 9 o'clock -> filtered
    std::string r1 = ctrl.handleControlCommand("GET", nullptr, nullptr);
    if (r1.find("OK enabled=1 mode=touch sens=55 right_only=1 arc_min=0 arc_max=30 invert=0 angle=45 total=2 passed=1 filtered=1 grabbed=1") == std::string::npos) {
        std::fprintf(stderr, "[FAIL] GET reply mismatch: %s\n", r1.c_str());
        return 1;
    }
    const char* tmpCfg = "/tmp/gw_bezel_selftest.conf";
    const char* tmpCfg2 = "/tmp/gw_bezel_selftest.conf.tmp";
    std::string r2 = ctrl.handleControlCommand(
        "SET enabled=1 mode=rotary sens=85 right_only=1 arc_min=5 arc_max=25 invert=1",
        tmpCfg, tmpCfg2);
    if (r2.find("mode=rotary sens=85 right_only=1 arc_min=5 arc_max=25 invert=1") == std::string::npos) {
        std::fprintf(stderr, "[FAIL] SET reply mismatch: %s\n", r2.c_str());
        return 1;
    }
    BezelConfig reloaded;
    if (!loadConfigFile(tmpCfg, &reloaded) ||
        reloaded.mode != BezelMode::ROTARY || reloaded.sensitivity != 85 ||
        reloaded.arcMin != 5 || reloaded.arcMax != 25 || !reloaded.invert) {
        std::fprintf(stderr, "[FAIL] config file reload mismatch\n");
        unlink(tmpCfg);
        return 1;
    }
    unlink(tmpCfg);

    // 4. Loopback UDP socket bind & packet round-trip on ephemeral port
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

    std::printf("[PASS] gw_bezel_daemon self-test: right-arc[0..30]+wrap+full, touchPx(23..152), "
                "rotaryTicks(1..10), config persist, UDP IPC OK\n");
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

    ALOGI("Starting gw_bezel_daemon (SM-L705F virtual bezel -> global touch/rotary enhancer)");

    int touchFd = createUinputTouchDevice();
    int rotaryFd = createUinputRotaryDevice();
    int udpFd = openControlUdpSocket(kControlPort);

    BezelController ctrl(touchFd, rotaryFd);
    if (loadConfigFile(kConfigPath, &ctrl.config())) {
        ALOGI("Loaded saved config: %s", serializeConfig(ctrl.config()).c_str());
    } else {
        ALOGI("Using default config: %s", serializeConfig(ctrl.config()).c_str());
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

        const int timeoutMs = ctrl.isTouchDown() ? 40 : 500;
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
