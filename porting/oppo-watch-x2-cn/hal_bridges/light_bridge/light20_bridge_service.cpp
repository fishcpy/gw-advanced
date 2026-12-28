/*
 * HIDL android.hardware.light@2.0::ILight/default -> SM-L705F AIDL ILights (V2) Bridge
 * Target: China OPPO Watch X2 (OWW251, Android 11) on Galaxy Watch Ultra (SM-L705F, Android 16).
 *
 * Wire format verified directly from SM-L705F /vendor/lib/android.hardware.light-V2-ndk.so:
 *   Descriptor: "android.hardware.light.ILights"
 *   Instance:   "android.hardware.light.ILights/default"
 *   tx 1 = setLightState(int32 id, int32 non_null(1), HwLightState{size, int32 color,
 *                        int8 flashMode, int32 flashOnMs, int32 flashOffMs, int8 brightnessMode})
 *   tx 2 = getLights() -> int32 count, [int32 non_null, HwLight{size, int32 id,
 *                        int32 ordinal, int8 type}]...
 *
 * Also includes direct /sys/class/backlight/panel/brightness fallback for Type::BACKLIGHT
 * so display brightness & AOD dimming always work even if vendor lights service restarts.
 */

#define LOG_TAG "oww251-light-bridge"

#include <android/binder_ibinder.h>
#include <android/binder_manager.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/hardware/light/2.0/ILight.h>
#include <hidl/HidlTransportSupport.h>
#include <log/log.h>
#include <vendor/oppo/hardware/lmvibrator/1.0/ILinearMotorVibrator.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <mutex>
#include <unistd.h>
#include <vector>

using android::sp;
using android::hardware::hidl_vec;
using android::hardware::Return;
using android::hardware::Void;
using android::hardware::light::V2_0::Brightness;
using android::hardware::light::V2_0::Flash;
using android::hardware::light::V2_0::ILight;
using android::hardware::light::V2_0::LightState;
using android::hardware::light::V2_0::Status;
using android::hardware::light::V2_0::Type;
using vendor::oppo::hardware::lmvibrator::V1_0::ILinearMotorVibrator;

namespace {

static constexpr const char* kAidlLightsInstance = "android.hardware.light.ILights/default";
static constexpr const char* kAidlLightsDesc = "android.hardware.light.ILights";
static constexpr transaction_code_t kTxSetLightState = FIRST_CALL_TRANSACTION + 0; /* 1 */
static constexpr transaction_code_t kTxGetLights = FIRST_CALL_TRANSACTION + 1;     /* 2 */

/* Verified against SM-L705F /vendor/lib/android.hardware.vibrator-V3-ndk.so and
 * /vendor/lib/vendor.samsung.hardware.vibrator-V5-ndk.so (Cirrus Logic CS40L26). */
static constexpr const char* kAidlVibInstance = "android.hardware.vibrator.IVibrator/default";
static constexpr const char* kAidlVibDesc = "android.hardware.vibrator.IVibrator";
static constexpr const char* kAidlSehVibDesc = "vendor.samsung.hardware.vibrator.ISehVibrator";
static constexpr transaction_code_t kTxVibOff = 2;          /* off() */
static constexpr transaction_code_t kTxVibOn = 3;           /* on(int32 timeoutMs, IVibratorCallback) */
static constexpr transaction_code_t kTxVibPerform = 4;      /* perform(Effect, EffectStrength, cb) */
static constexpr transaction_code_t kTxSehSetAmplitude = 8; /* setAmplitude(int32 0..10000) */
static constexpr transaction_code_t kTxSehPerform = 16;     /* perform(Effect, int32 intensity, cb) */

/* android.hardware.vibrator.Effect enum values */
static constexpr int32_t kVibEffectClick = 0;
static constexpr int32_t kVibEffectDoubleClick = 1;
static constexpr int32_t kVibEffectTick = 2;
static constexpr int32_t kVibEffectHeavyClick = 5;

struct AidlHwLight {
    int32_t id = 0;
    int32_t ordinal = 0;
    int8_t type = 0;
};

struct AidlHwLightState {
    int32_t color = 0;
    int8_t flashMode = 0;
    int32_t flashOnMs = 0;
    int32_t flashOffMs = 0;
    int8_t brightnessMode = 0;
};

static binder_status_t writeHwLightState(AParcel* p, const AidlHwLightState& st) {
    binder_status_t rc = AParcel_writeInt32(p, 1); /* non_null */
    if (rc != STATUS_OK) return rc;
    int32_t start = AParcel_getDataPosition(p);
    rc = AParcel_writeInt32(p, 0);
    if (rc != STATUS_OK) return rc;
    if ((rc = AParcel_writeInt32(p, st.color)) != STATUS_OK) return rc;
    if ((rc = AParcel_writeByte(p, st.flashMode)) != STATUS_OK) return rc;
    if ((rc = AParcel_writeInt32(p, st.flashOnMs)) != STATUS_OK) return rc;
    if ((rc = AParcel_writeInt32(p, st.flashOffMs)) != STATUS_OK) return rc;
    if ((rc = AParcel_writeByte(p, st.brightnessMode)) != STATUS_OK) return rc;
    int32_t end = AParcel_getDataPosition(p);
    AParcel_setDataPosition(p, start);
    AParcel_writeInt32(p, end - start);
    AParcel_setDataPosition(p, end);
    return STATUS_OK;
}

static binder_status_t readHwLight(const AParcel* p, AidlHwLight* out) {
    int32_t start = AParcel_getDataPosition(p);
    int32_t sz = 0;
    binder_status_t rc = AParcel_readInt32(p, &sz);
    if (rc != STATUS_OK || sz < 4) return STATUS_BAD_VALUE;
    if (AParcel_getDataPosition(p) - start < sz) {
        if ((rc = AParcel_readInt32(p, &out->id)) != STATUS_OK) return rc;
    }
    if (AParcel_getDataPosition(p) - start < sz) {
        if ((rc = AParcel_readInt32(p, &out->ordinal)) != STATUS_OK) return rc;
    }
    if (AParcel_getDataPosition(p) - start < sz) {
        if ((rc = AParcel_readByte(p, &out->type)) != STATUS_OK) return rc;
    }
    AParcel_setDataPosition(p, start + sz);
    return STATUS_OK;
}

static binder_status_t readHwLightArray(const AParcel* p, std::vector<AidlHwLight>* out) {
    int32_t count = 0;
    binder_status_t rc = AParcel_readInt32(p, &count);
    if (rc != STATUS_OK) return rc;
    if (count < 0 || count > 256) return STATUS_BAD_VALUE;
    out->clear();
    out->reserve(static_cast<size_t>(count));
    for (int32_t i = 0; i < count; i++) {
        int32_t non_null = 0;
        rc = AParcel_readInt32(p, &non_null);
        if (rc != STATUS_OK) return rc;
        if (non_null != 0) {
            AidlHwLight item{};
            rc = readHwLight(p, &item);
            if (rc != STATUS_OK) return rc;
            out->push_back(item);
        }
    }
    return STATUS_OK;
}

static uint32_t rgbToLuminance(uint32_t color) {
    uint32_t r = (color >> 16) & 0xffu;
    uint32_t g = (color >> 8) & 0xffu;
    uint32_t b = color & 0xffu;
    return (77u * r + 150u * g + 29u * b) >> 8;
}

static bool writeBacklightSysfs(uint32_t color) {
    static const char* kCurPaths[] = {
        "/sys/class/backlight/panel/brightness",
        "/sys/class/backlight/panel0-backlight/brightness",
    };
    static const char* kMaxPaths[] = {
        "/sys/class/backlight/panel/max_brightness",
        "/sys/class/backlight/panel0-backlight/max_brightness",
    };
    uint32_t lum = rgbToLuminance(color);
    for (size_t i = 0; i < 2; i++) {
        uint32_t max_b = 255;
        {
            std::ifstream mf(kMaxPaths[i]);
            if (mf) {
                uint32_t v = 0;
                if (mf >> v && v > 0) max_b = v;
            }
        }
        std::ofstream bf(kCurPaths[i]);
        if (bf) {
            uint32_t scaled = (lum * max_b + 127u) / 255u;
            bf << scaled;
            return true;
        }
    }
    return false;
}

/* Map OPPO WaveformEffect strength (0..2400) + gain (0..128) to Samsung ISehVibrator
 * amplitude range (1500..10000) so tactile cues stay crisp on CS40L26. */
static int32_t mapOppoStrengthToSamsungIntensity(int16_t strength, int32_t gain) {
    int32_t base = 7500;
    if (strength > 0) {
        if (strength <= 3) {
            /* Discrete strength tier (0=LIGHT, 1=MEDIUM, 2=STRONG) */
            base = (strength == 1) ? 5500 : (strength == 2 ? 7800 : 9500);
        } else {
            /* Millivolt-like strength (typical 800..2400) */
            base = 2500 + (static_cast<int32_t>(strength) * 7500) / 2400;
        }
    }
    if (gain > 0 && gain < 128) {
        base = (base * std::max<int32_t>(32, gain)) / 128;
    }
    return std::max<int32_t>(2000, std::min<int32_t>(10000, base));
}

/* Map OPPO linear motor waveform IDs to Samsung CS40L26 AIDL Effect + fallback duration. */
struct MappedHaptic {
    int32_t effect = kVibEffectClick;
    int32_t fallbackMs = 18;
    bool preferTimedOn = false;
};

static MappedHaptic mapOppoWaveformToCs40l26(int32_t waveformId, int32_t durationMs) {
    if (durationMs >= 60) {
        return {kVibEffectHeavyClick, std::min<int32_t>(durationMs, 1000), true};
    }
    /* OPPO ColorOS Watch WaveformEffect IDs:
     *   0, 1, 2, 10..15, 68..75: short UI / crown / slider ticks
     *   3, 4, 5, 51..59: medium button / confirm clicks
     *   6..9, 49, 60..67: double / notification / alert pulses
     *   100+: alarm / ring / long reminder patterns */
    if (waveformId == 0 || waveformId == 1 || waveformId == 2 ||
        (waveformId >= 10 && waveformId <= 15) ||
        (waveformId >= 68 && waveformId <= 75)) {
        return {kVibEffectTick, 10, false};
    }
    if (waveformId == 6 || waveformId == 7 || waveformId == 49 ||
        (waveformId >= 60 && waveformId <= 67)) {
        return {kVibEffectDoubleClick, 35, false};
    }
    if (waveformId >= 100) {
        return {kVibEffectHeavyClick, std::max<int32_t>(40, std::min<int32_t>(durationMs > 0 ? durationMs : 55, 600)), true};
    }
    if (waveformId == 3 || waveformId == 4 || waveformId == 5) {
        return {kVibEffectClick, 18, false};
    }
    return {kVibEffectHeavyClick, 25, false};
}

/*
 * HIDL vendor.oppo.hardware.lmvibrator@1.0::ILinearMotorVibrator/default bridge ->
 * SM-L705F Cirrus Logic CS40L26 AIDL IVibrator/default + ISehVibrator extension.
 * Restores native ColorOS Watch haptics (launcher, settings, clock, sports, crown,
 * notifications) AND initializes Samsung ISehVibrator amplitude at boot so AOSP
 * VibratorService vibrations also fire crisply on SM-L705F.
 */
class LinearMotorVibratorBridge : public ILinearMotorVibrator {
public:
    LinearMotorVibratorBridge() = default;
    ~LinearMotorVibratorBridge() override {
        std::lock_guard<std::mutex> lock(mLock);
        releaseBindersLocked();
    }

    /* Call once at startup so SM-L705F vendor.samsung.hardware.vibrator-service
     * never sits at an uninitialized amplitude before AOSP VibratorService runs. */
    void initDefaultAmplitude() {
        (void)setSamsungAmplitude(8000);
    }

    Return<void> linearmotorVibratorOn(int32_t waveformId, int16_t effectStrength,
                                       bool isLoop, int32_t loopDuration) override {
        const int32_t gain = mGain;
        const int32_t intensity = mapOppoStrengthToSamsungIntensity(effectStrength, gain);
        const int32_t reqMs = isLoop ? std::max<int32_t>(80, std::min<int32_t>(loopDuration, 2000)) : 0;
        const MappedHaptic mapped = mapOppoWaveformToCs40l26(waveformId, reqMs);
        triggerMappedHaptic(mapped, intensity);
        return Void();
    }

    Return<void> voltageLinearmotorVibratorOn(int32_t index, int32_t duration,
                                              int32_t loopNum, int32_t /*waveformType*/,
                                              int16_t effectStrength, bool isLoop,
                                              bool /*voltageMode*/) override {
        const int32_t gain = mGain;
        const int32_t intensity = mapOppoStrengthToSamsungIntensity(effectStrength, gain);
        int32_t reqMs = duration;
        if (isLoop && loopNum > 1 && duration > 0) {
            reqMs = std::min<int32_t>(duration * loopNum, 2000);
        }
        const MappedHaptic mapped = mapOppoWaveformToCs40l26(index, reqMs);
        triggerMappedHaptic(mapped, intensity);
        return Void();
    }

    Return<void> linearmotorVibratorOff() override {
        AIBinder* vib = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            vib = getVibBinderLocked();
        }
        if (!vib) return Void();
        AParcel* in = nullptr;
        AParcel* out = nullptr;
        if (AIBinder_prepareTransaction(vib, &in) == STATUS_OK && in) {
            (void)AIBinder_transact(vib, kTxVibOff, &in, &out, 0);
            if (out) AParcel_delete(out);
        }
        AIBinder_decStrong(vib);
        return Void();
    }

    Return<void> setGain(int32_t gain) override {
        mGain = std::max<int32_t>(0, std::min<int32_t>(255, gain));
        const int32_t intensity = mapOppoStrengthToSamsungIntensity(1600, mGain);
        (void)setSamsungAmplitude(intensity);
        return Void();
    }

private:
    void releaseBindersLocked() {
        if (mSehBinder) {
            AIBinder_decStrong(mSehBinder);
            mSehBinder = nullptr;
        }
        if (mVibBinder) {
            AIBinder_decStrong(mVibBinder);
            mVibBinder = nullptr;
        }
    }

    AIBinder* getVibBinderLocked() {
        if (mVibBinder && AIBinder_isAlive(mVibBinder)) {
            AIBinder_incStrong(mVibBinder);
            return mVibBinder;
        }
        releaseBindersLocked();
        AIBinder* b = AServiceManager_checkService(kAidlVibInstance);
        if (!b) return nullptr;
        static AIBinder_Class* vibCls = AIBinder_Class_define(
            kAidlVibDesc,
            [](void* a) -> void* { return a; },
            [](void*) {},
            [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t {
                return STATUS_UNKNOWN_TRANSACTION;
            });
        if (vibCls) AIBinder_associateClass(b, vibCls);
        mVibBinder = b;

        using fn_get_ext = binder_status_t (*)(AIBinder*, AIBinder**);
        static auto get_ext_fn = reinterpret_cast<fn_get_ext>(dlsym(RTLD_DEFAULT, "AIBinder_getExtension"));
        AIBinder* ext = nullptr;
        if (get_ext_fn && get_ext_fn(b, &ext) == STATUS_OK && ext) {
            static AIBinder_Class* sehCls = AIBinder_Class_define(
                kAidlSehVibDesc,
                [](void* a) -> void* { return a; },
                [](void*) {},
                [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t {
                    return STATUS_UNKNOWN_TRANSACTION;
                });
            if (sehCls) AIBinder_associateClass(ext, sehCls);
            mSehBinder = ext;
        }
        AIBinder_incStrong(mVibBinder);
        return mVibBinder;
    }

    AIBinder* getSehBinderLocked() {
        if (!mVibBinder || !AIBinder_isAlive(mVibBinder)) {
            AIBinder* tmp = getVibBinderLocked();
            if (tmp) AIBinder_decStrong(tmp);
        }
        if (mSehBinder && AIBinder_isAlive(mSehBinder)) {
            AIBinder_incStrong(mSehBinder);
            return mSehBinder;
        }
        return nullptr;
    }

    bool setSamsungAmplitude(int32_t intensity) {
        AIBinder* seh = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            seh = getSehBinderLocked();
        }
        if (!seh) return false;
        AParcel* in = nullptr;
        AParcel* out = nullptr;
        bool ok = false;
        if (AIBinder_prepareTransaction(seh, &in) == STATUS_OK && in) {
            if (AParcel_writeInt32(in, intensity) == STATUS_OK &&
                AIBinder_transact(seh, kTxSehSetAmplitude, &in, &out, 0) == STATUS_OK && out) {
                AStatus* status = nullptr;
                ok = (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status));
                if (status) AStatus_delete(status);
            }
            if (out) AParcel_delete(out);
        }
        AIBinder_decStrong(seh);
        return ok;
    }

    void triggerMappedHaptic(const MappedHaptic& mapped, int32_t intensity) {
        AIBinder* vib = nullptr;
        AIBinder* seh = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            vib = getVibBinderLocked();
            seh = getSehBinderLocked();
        }
        bool ok = false;
        if (!mapped.preferTimedOn && seh) {
            /* Preferred path: Samsung ISehVibrator::perform(Effect, int32 intensity, cb=null) */
            AParcel* in = nullptr;
            AParcel* out = nullptr;
            if (AIBinder_prepareTransaction(seh, &in) == STATUS_OK && in) {
                binder_status_t st = AParcel_writeInt32(in, mapped.effect);
                if (st == STATUS_OK) st = AParcel_writeInt32(in, intensity);
                if (st == STATUS_OK) st = AParcel_writeStrongBinder(in, nullptr);
                if (st == STATUS_OK &&
                    AIBinder_transact(seh, kTxSehPerform, &in, &out, 0) == STATUS_OK && out) {
                    AStatus* status = nullptr;
                    ok = (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status));
                    if (status) AStatus_delete(status);
                }
                if (out) AParcel_delete(out);
            }
        }
        if (!ok && !mapped.preferTimedOn && vib) {
            /* Fallback 1: AOSP AIDL IVibrator::perform(Effect, EffectStrength, cb=null) */
            if (seh) (void)setSamsungAmplitude(intensity);
            AParcel* in = nullptr;
            AParcel* out = nullptr;
            const int8_t tier = (intensity < 4500) ? 0 : ((intensity < 7800) ? 1 : 2);
            if (AIBinder_prepareTransaction(vib, &in) == STATUS_OK && in) {
                binder_status_t st = AParcel_writeInt32(in, mapped.effect);
                if (st == STATUS_OK) st = AParcel_writeByte(in, tier);
                if (st == STATUS_OK) st = AParcel_writeStrongBinder(in, nullptr);
                if (st == STATUS_OK &&
                    AIBinder_transact(vib, kTxVibPerform, &in, &out, 0) == STATUS_OK && out) {
                    AStatus* status = nullptr;
                    ok = (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status));
                    if (status) AStatus_delete(status);
                }
                if (out) AParcel_delete(out);
            }
        }
        if (!ok && vib) {
            /* Fallback 2: ISehVibrator::setAmplitude(intensity) + IVibrator::on(timeoutMs, null) */
            if (seh) (void)setSamsungAmplitude(intensity);
            AParcel* in = nullptr;
            AParcel* out = nullptr;
            if (AIBinder_prepareTransaction(vib, &in) == STATUS_OK && in) {
                binder_status_t st = AParcel_writeInt32(in, mapped.fallbackMs);
                if (st == STATUS_OK) st = AParcel_writeStrongBinder(in, nullptr);
                if (st == STATUS_OK &&
                    AIBinder_transact(vib, kTxVibOn, &in, &out, 0) == STATUS_OK && out) {
                    AStatus* status = nullptr;
                    (void)(AParcel_readStatusHeader(out, &status) == STATUS_OK && status);
                    if (status) AStatus_delete(status);
                }
                if (out) AParcel_delete(out);
            }
        }
        if (seh) AIBinder_decStrong(seh);
        if (vib) AIBinder_decStrong(vib);
    }

    std::mutex mLock;
    AIBinder* mVibBinder = nullptr;
    AIBinder* mSehBinder = nullptr;
    int32_t mGain = 128;
};

class Light20Bridge : public ILight {
public:
    Light20Bridge() = default;
    ~Light20Bridge() override {
        std::lock_guard<std::mutex> lock(mLock);
        if (mAidlBinder) {
            AIBinder_decStrong(mAidlBinder);
            mAidlBinder = nullptr;
        }
    }

    static bool isDisplayOffGuardActive() {
        std::ifstream f("/dev/.oww251_display_off");
        char c = '0';
        return (f && (f >> c) && c == '1');
    }

    Return<Status> setLight(Type type, const LightState& state) override {
        /* Suppress ALL backlight writes (including brightness=0!) while composer_drm_bridge
         * has powered the AMOLED panel OFF: writing 0 after DRM ACTIVE=0 re-invokes
         * panel_bl_set_brightness(0) and re-pins 138d0000.drmdsim awake, blocking deep sleep. */
        if (type == Type::BACKLIGHT && isDisplayOffGuardActive()) {
            return Status::SUCCESS;
        }
        AidlHwLightState aidl_state{};
        aidl_state.color = static_cast<int32_t>(state.color);
        aidl_state.flashMode = static_cast<int8_t>(state.flashMode);
        aidl_state.flashOnMs = state.flashOnMs;
        aidl_state.flashOffMs = state.flashOffMs;
        aidl_state.brightnessMode = static_cast<int8_t>(state.brightnessMode);

        int32_t target_id = -1;
        if (lookupLightId(static_cast<int8_t>(type), &target_id)) {
            if (callSetLightState(target_id, aidl_state)) {
                return Status::SUCCESS;
            }
        }
        /* Direct sysfs fallback for primary AMOLED backlight */
        if (type == Type::BACKLIGHT) {
            if (writeBacklightSysfs(state.color)) {
                return Status::SUCCESS;
            }
        }
        return Status::LIGHT_NOT_SUPPORTED;
    }

    Return<void> getSupportedTypes(getSupportedTypes_cb _hidl_cb) override {
        refreshLightMap();
        std::vector<Type> types;
        {
            std::lock_guard<std::mutex> lock(mLock);
            for (const auto& kv : mTypeToId) {
                if (kv.first >= 0 && kv.first < static_cast<int8_t>(Type::COUNT)) {
                    types.push_back(static_cast<Type>(kv.first));
                }
            }
        }
        if (types.empty()) {
            types.push_back(Type::BACKLIGHT);
        }
        hidl_vec<Type> out;
        out.setToExternal(types.data(), types.size());
        _hidl_cb(out);
        return Void();
    }

private:
    AIBinder* getAidlLightsLocked() {
        if (mAidlBinder && AIBinder_isAlive(mAidlBinder)) {
            AIBinder_incStrong(mAidlBinder);
            return mAidlBinder;
        }
        if (mAidlBinder) {
            AIBinder_decStrong(mAidlBinder);
            mAidlBinder = nullptr;
        }
        AIBinder* b = AServiceManager_checkService(kAidlLightsInstance);
        if (!b) return nullptr;
        static AIBinder_Class* cls = AIBinder_Class_define(
            kAidlLightsDesc,
            [](void* a) -> void* { return a; },
            [](void*) {},
            [](AIBinder*, transaction_code_t, const AParcel*, AParcel*) -> binder_status_t {
                return STATUS_UNKNOWN_TRANSACTION;
            });
        if (cls) AIBinder_associateClass(b, cls);
        mAidlBinder = b;
        AIBinder_incStrong(mAidlBinder);
        return mAidlBinder;
    }

    void refreshLightMap() {
        AIBinder* binder = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            binder = getAidlLightsLocked();
        }
        if (!binder) return;

        AParcel* in = nullptr;
        AParcel* out = nullptr;
        if (AIBinder_prepareTransaction(binder, &in) != STATUS_OK || !in) {
            AIBinder_decStrong(binder);
            return;
        }
        binder_status_t st = AIBinder_transact(binder, kTxGetLights, &in, &out, 0);
        AIBinder_decStrong(binder);
        if (st != STATUS_OK || !out) {
            if (out) AParcel_delete(out);
            return;
        }
        AStatus* status = nullptr;
        if (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status)) {
            std::vector<AidlHwLight> lights;
            if (readHwLightArray(out, &lights) == STATUS_OK) {
                std::lock_guard<std::mutex> lock(mLock);
                mTypeToId.clear();
                for (const auto& l : lights) {
                    if (mTypeToId.find(l.type) == mTypeToId.end()) {
                        mTypeToId[l.type] = l.id;
                    }
                }
                mMapLoaded = true;
            }
        }
        if (status) AStatus_delete(status);
        AParcel_delete(out);
    }

    bool lookupLightId(int8_t type, int32_t* out_id) {
        {
            std::lock_guard<std::mutex> lock(mLock);
            auto it = mTypeToId.find(type);
            if (it != mTypeToId.end()) {
                *out_id = it->second;
                return true;
            }
        }
        refreshLightMap();
        std::lock_guard<std::mutex> lock(mLock);
        auto it = mTypeToId.find(type);
        if (it != mTypeToId.end()) {
            *out_id = it->second;
            return true;
        }
        return false;
    }

    bool callSetLightState(int32_t id, const AidlHwLightState& state) {
        AIBinder* binder = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            binder = getAidlLightsLocked();
        }
        if (!binder) return false;

        AParcel* in = nullptr;
        AParcel* out = nullptr;
        if (AIBinder_prepareTransaction(binder, &in) != STATUS_OK || !in) {
            AIBinder_decStrong(binder);
            return false;
        }
        binder_status_t st = AParcel_writeInt32(in, id);
        if (st == STATUS_OK) st = writeHwLightState(in, state);
        if (st != STATUS_OK) {
            AParcel_delete(in);
            AIBinder_decStrong(binder);
            return false;
        }
        st = AIBinder_transact(binder, kTxSetLightState, &in, &out, 0);
        AIBinder_decStrong(binder);
        if (st != STATUS_OK || !out) {
            if (out) AParcel_delete(out);
            return false;
        }
        AStatus* status = nullptr;
        bool ok = (AParcel_readStatusHeader(out, &status) == STATUS_OK && status && AStatus_isOk(status));
        if (status) AStatus_delete(status);
        AParcel_delete(out);
        return ok;
    }

    std::mutex mLock;
    AIBinder* mAidlBinder = nullptr;
    std::map<int8_t, int32_t> mTypeToId;
    bool mMapLoaded = false;
};

static int runLightWireSelfTest() {
    using fn_create = AParcel* (*)(void);
    auto create_fn = reinterpret_cast<fn_create>(dlsym(RTLD_DEFAULT, "AParcel_create"));
    AParcel* p = create_fn ? create_fn() : nullptr;
    if (!p) {
        std::fprintf(stderr, "[FAIL] AParcel_create unavailable\n");
        return 1;
    }

    /* 1. Test HwLight[] read matching SM-L705F light-V2-ndk.so format */
    int32_t pos = AParcel_getDataPosition(p);
    AParcel_writeInt32(p, 2); /* count=2 */
    const AidlHwLight src[2] = {{0, 0, 0 /*BACKLIGHT*/}, {4, 0, 4 /*NOTIFICATIONS*/}};
    for (int i = 0; i < 2; i++) {
        AParcel_writeInt32(p, 1); /* non_null */
        int32_t s = AParcel_getDataPosition(p);
        AParcel_writeInt32(p, 0);
        AParcel_writeInt32(p, src[i].id);
        AParcel_writeInt32(p, src[i].ordinal);
        AParcel_writeByte(p, src[i].type);
        int32_t e = AParcel_getDataPosition(p);
        AParcel_setDataPosition(p, s);
        AParcel_writeInt32(p, e - s);
        AParcel_setDataPosition(p, e);
    }
    AParcel_setDataPosition(p, pos);
    std::vector<AidlHwLight> got;
    if (readHwLightArray(p, &got) != STATUS_OK || got.size() != 2 ||
        got[0].id != 0 || got[0].type != 0 || got[1].id != 4 || got[1].type != 4) {
        std::fprintf(stderr, "[FAIL] readHwLightArray mismatch\n");
        AParcel_delete(p);
        return 1;
    }

    /* 2. Test HwLightState write */
    AParcel_setDataPosition(p, pos);
    AidlHwLightState ws{static_cast<int32_t>(0xFFB4B4B4u), 0, 0, 0, 0};
    if (writeHwLightState(p, ws) != STATUS_OK) {
        std::fprintf(stderr, "[FAIL] writeHwLightState failed\n");
        AParcel_delete(p);
        return 1;
    }
    AParcel_setDataPosition(p, pos);
    int32_t nn = 0, sz = 0, col = 0, on_ms = -1, off_ms = -1;
    int8_t fm = -1, bm = -1;
    AParcel_readInt32(p, &nn);
    AParcel_readInt32(p, &sz);
    AParcel_readInt32(p, &col);
    AParcel_readByte(p, &fm);
    AParcel_readInt32(p, &on_ms);
    AParcel_readInt32(p, &off_ms);
    AParcel_readByte(p, &bm);
    AParcel_delete(p);

    if (nn != 1 || sz < 20 || col != ws.color || fm != 0 || on_ms != 0 || off_ms != 0 || bm != 0) {
        std::fprintf(stderr, "[FAIL] HwLightState decode mismatch (nn=%d sz=%d col=0x%x)\n", nn, sz, col);
        return 1;
    }

    /* 3. Test OPPO LinearmotorVibrator -> Samsung CS40L26 intensity/waveform mapping */
    if (mapOppoStrengthToSamsungIntensity(2400, 128) != 10000 ||
        mapOppoStrengthToSamsungIntensity(800, 128) < 4000 ||
        mapOppoWaveformToCs40l26(1, 0).effect != kVibEffectTick ||
        mapOppoWaveformToCs40l26(4, 0).effect != kVibEffectClick ||
        mapOppoWaveformToCs40l26(6, 0).effect != kVibEffectDoubleClick) {
        std::fprintf(stderr, "[FAIL] LinearMotorVibrator -> CS40L26 mapping mismatch\n");
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--self-test") == 0) {
        if (runLightWireSelfTest() != 0) return 1;
        sp<ILight> svc = new Light20Bridge();
        sp<ILinearMotorVibrator> lmSvc = new LinearMotorVibratorBridge();
        std::printf("[PASS] oww251 light@2.0 + lmvibrator@1.0 -> AIDL ILights/CS40L26 bridge instantiated (%p, %p) OK\n",
                    svc.get(), lmSvc.get());
        return 0;
    }

    ALOGI("Starting OWW251 HIDL light@2.0 + vendor.oppo.hardware.lmvibrator@1.0 bridge");
    android::hardware::configureRpcThreadpool(4, true);
    sp<ILight> service = new Light20Bridge();
    if (service->registerAsService("default") != android::OK) {
        ALOGE("Failed to register android.hardware.light@2.0::ILight/default");
        return 1;
    }
    ALOGI("Registered android.hardware.light@2.0::ILight/default");

    sp<LinearMotorVibratorBridge> lmService = new LinearMotorVibratorBridge();
    lmService->initDefaultAmplitude();
    if (lmService->registerAsService("default") != android::OK) {
        ALOGW("Failed to register vendor.oppo.hardware.lmvibrator@1.0::ILinearMotorVibrator/default (continuing with light@2.0)");
    } else {
        ALOGI("Registered vendor.oppo.hardware.lmvibrator@1.0::ILinearMotorVibrator/default -> CS40L26 IVibrator/ISehVibrator");
    }

    android::hardware::joinRpcThreadpool();
    return 0;
}
