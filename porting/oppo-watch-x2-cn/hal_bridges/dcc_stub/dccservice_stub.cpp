/*
 * Open-source Binder Service & Hardware SensorHub Bridge for OPPO `deamonserver`
 * / `dccservice` (Dual-Chip BES MCU daemon).
 *
 * OWW251's stock /system/etc/init/dccservice.rc runs `/system/bin/dccservice`
 * (`service deamonserver /system/bin/dccservice`) with `onrestart restart zygote`
 * (opening nonexistent `/dev/dcc_data` and `/dev/dcc_datah`), while `services.jar`
 * (`McuManagerService` -> `SensorHubManager.checkSensorHubServiceReady()`) polls
 * `ServiceManager.getService("deamonserver")` in a blocking main-thread loop
 * ("Checking DccService Ready ..."), causing Android Watchdog to SIGKILL
 * `system_server` + `zygote` after 60 s if `"deamonserver"` is absent.
 *
 * Protocol reverse-engineered from OWW251 `/system/lib/liboppoDeamonData.so`,
 * `wear-services.jar`, `HeyHealthService.apk`, `HeyHeartRate.apk`, `HeyAltitude.apk`,
 * and `HeyTemperature.apk` (verified across both A.125 and A.319):
 *   - Service name: `"deamonserver"` (u:object_r:deamonserver_service:s0)
 *   - Interface descriptor: `"com.oppo.sensorhub.service.IDeamonService"`
 *       tx 1: sendInfo(int msgId, OppoDeamonData data) -> int (0 = SUCCESS)
 *       tx 2: registerCallback(int msgId, IDataChangedListener cb) -> int (0)
 *       tx 3: unregisterCallback(int msgId, IDataChangedListener cb) -> int (0)
 *       tx 4: getSensorChannel(int id) -> BitTube
 *       tx 5: createDataEventConnection(int msgId, IDataChangedListener cb) -> IDataEventConnection
 *   - Connection descriptor: `"com.oppo.sensorhub.service.IDataEventConnection"`
 *       tx 1: addRemoveMsgType(int msgType, int opmode) -> int (0)
 *       tx 2: destroy() -> void
 *       tx 3: registDataChangedListener(IDataChangedListener cb) -> int (0)
 *   - Listener callback descriptor: `"com.oppo.sensorhub.service.ISensorDataChangedListener"`
 *       tx 1: notify(int msgType, McuData data) -> void (FLAG_ONEWAY async)
 *       McuData wire format (verified against OWW251 framework.jar):
 *         int32 nonNull (0 -> empty data, 1 -> read McuData)
 *         int32 len (clamped to [0, 16364])
 *         ceil(len / 4) little-endian uint32 words unpacked by McuData.intToBytes()
 *
 * On Samsung Galaxy Watch Ultra (SM-L705F, Exynos W1000, no BES2700 MCU), this
 * daemon:
 *   1. Registers `"deamonserver"` (and `"dccservice"` alias) immediately at boot.
 *   2. Handles KSC pairing ACKs (389->390, 391->392), dynamic ANCS state (7215/7216),
 *      and multi-channel MCU->OAF forwarding (wear:devicemanager, wear:health, wear:sports).
 *   3. Runs `SensorHubBridge`, which connects via `libandroid.so` `ASensorManager`
 *      to SM-L705F's real CHUB hardware sensors (through `oww_sensors_bridge` ->
 *      `SensorService`) and translates them into OPPO's native MCU Protobuf messages:
 *        - On/Off-Wrist (`406->405`, `408->407`)  <- Samsung Offbody Detector (type 34)
 *        - Raise-to-Wake / Drop-Wrist (`410`, `411/412`, IPowerManager.wakeUp)
 *                                                 <- wrist_tilt_gesture (26) + Samsung wrist down (69655)
 *        - Heart Rate realtime (`2317->2318`) & daily stats (`2311->2312`)
 *                                                 <- Samsung HR None Wakeup Sensor (type 21)
 *        - Barometer & Altitude (`15105->15106`, live `15109`)
 *                                                 <- LPS28DFW Barometer (type 6)
 *        - Daily Steps / Activity (`1795->1796`)  <- Samsung Step Counter (type 19)
 *        - Skin Temperature (`15877->15878`)      <- Samsung Skin Temp Sensor (type 69686, MLX90632)
 *        - A.319 CombinedStats (`7943->7944`)     <- Combined Daily + HR + Skin Temp snapshot
 */

#define LOG_TAG "oww251-dcc-stub"

#include <android/sensor.h>
#include <binder/Binder.h>
#include <binder/IPCThreadState.h>
#include <binder/IServiceManager.h>
#include <binder/Parcel.h>
#include <binder/ProcessState.h>
#include <fcntl.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <utils/RefBase.h>
#include <utils/String16.h>
#include <utils/String8.h>

// Exact Android 11 (API 30) /system/lib/libsensor.so C++ ABI declarations (verified against
// OWW251 A.125 & A.319 ARM32 libsensor.so; avoids libandroid.so -> libandroid_runtime.so APEX deps).
struct ASensorEventQueue {
    void* looper;
    bool requestAdditionalInfo;
};
namespace android {
class Sensor {
public:
    const String8& getName() const;
    int32_t getType() const;
    bool isWakeUpSensor() const;
};
class SensorEventQueue : public ASensorEventQueue, public RefBase {
public:
    virtual ~SensorEventQueue();
    int getFd() const;
    ssize_t read(ASensorEvent* events, size_t numEvents);
    void sendAck(const ASensorEvent* events, int count);
    status_t enableSensor(Sensor const* sensor) const;
    status_t disableSensor(Sensor const* sensor) const;
    status_t setEventRate(Sensor const* sensor, int64_t ns) const;
};
class SensorManager {
public:
    static SensorManager& getInstanceForPackage(const String16& packageName);
    ssize_t getSensorList(Sensor const* const** list);
    sp<SensorEventQueue> createEventQueue(String8 packageName = String8(""), int mode = 0);
};
}  // namespace android

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

static const char* const kDeamonServiceDesc = "com.oppo.sensorhub.service.IDeamonService";
static const char* const kDataEventConnDesc = "com.oppo.sensorhub.service.IDataEventConnection";
static const char* const kSensorDataListenerDesc = "com.oppo.sensorhub.service.ISensorDataChangedListener";
static const char* const kPowerManagerDesc = "android.os.IPowerManager";
static const char* const kOafDmBridgeSocketName = "gw_oww251_oaf_dm_bridge";
static const char* const kDccEventsSocketName = "gw_oww251_dcc_events";

static constexpr int32_t kMaxPayloadBytes = 16364;  // Matches McuData.readFromParcel cap (0x3fec)
static constexpr size_t kOafDmBridgeMaxPayload = 460;  // Fits single unfragmented BLE MTU=517 OAF frame
static constexpr uint8_t kOafDmBridgeMagic[4] = {'G', 'W', 'D', 'M'};
static constexpr uint8_t kDccEventMagic[4] = {'G', 'W', 'E', 'V'};
static constexpr uint8_t kDccEventTypeAncs = 1u;
static constexpr uint8_t kOafBridgeChanDm = 0u;
static constexpr uint8_t kOafBridgeChanHealth = 1u;
static constexpr uint8_t kOafBridgeChanSports = 2u;
static constexpr uint8_t kOafBridgeChanOobe = 3u;
static constexpr size_t kMaxListeners = 64;
static constexpr uint32_t kDefaultResponseDelayMs = 30;
static constexpr uint32_t kLogFirstN = 200;
static constexpr uint32_t kLogEveryN = 100;

// Verified A.319/AOSP-11 IPowerManager transaction codes (framework.jar IPowerManager$Stub).
static constexpr uint32_t kPowerTxWakeUp = 12u;
static constexpr uint32_t kPowerTxIsInteractive = 16u;
static constexpr int32_t kWakeReasonGesture = 4;  // PowerManager.WAKE_REASON_GESTURE

// Verified OWW251 MCU message IDs (raw msgType or (classId << 8) | msgId).
static constexpr int32_t kMcuMsgOwSwitchResp = 405;       // PreferenceProvider$ResponseOWSwitchStatus
static constexpr int32_t kMcuMsgOwSwitchReq = 406;
static constexpr int32_t kMcuMsgOwStatusResp = 407;       // PreferenceProvider$OWStatus (1=on-wrist, 0=off-wrist)
static constexpr int32_t kMcuMsgOwStatusReq = 408;
static constexpr int32_t kMcuMsgLiftWristUpdate = 410;    // WristProto$liftwrist_response_update_status_t (0=drop, 1=lift)
static constexpr int32_t kMcuMsgLiftWristSwitchReq = 411; // Set/query lift-wrist switch
static constexpr int32_t kMcuMsgLiftWristSwitchResp = 412;// WristProto$liftwrist_switch_response_info_t (1=ON, 2=OFF)

static constexpr int32_t kMcuMsgDailyStatsReq = (7 << 8) | 3;     // 1795: ActivityStatsFetcher
static constexpr int32_t kMcuMsgDailyStatsResp = (7 << 8) | 4;    // 1796: Daily$DailyUiStats

static constexpr int32_t kMcuMsgHrStatsReq = (9 << 8) | 7;        // 2311: HeartRate$HrStatsDataReq
static constexpr int32_t kMcuMsgHrStatsResp = (9 << 8) | 8;       // 2312: HeartRate$HrStatsDataRsp
static constexpr int32_t kMcuMsgHrSwitchReq = (9 << 8) | 13;      // 2317: HeartRate$Switch {1:enable, 2:interval}
static constexpr int32_t kMcuMsgHrRealtimeResp = (9 << 8) | 14;   // 2318: HeartRate$Heart {1:hr, 2:accuracy, 3:state}

static constexpr int32_t kMcuMsgCombinedStatsReq = (31 << 8) | 7; // 7943: Common$CombinedStatsDataReq (A.319)
static constexpr int32_t kMcuMsgCombinedStatsResp = (31 << 8) | 8;// 7944: Common$CombinedStatsDataRsp (A.319)

static constexpr int32_t kMcuMsgAltitudeReq = (59 << 8) | 1;      // 15105: AltitudePressure$AltitudeBaroReq
static constexpr int32_t kMcuMsgAltitudeResp = (59 << 8) | 2;     // 15106: AltitudePressure$AltitudePressureData
static constexpr int32_t kMcuMsgAltitudePush = (59 << 8) | 5;     // 15109: AltitudePressure$AltitudePressureData (live)

static constexpr int32_t kMcuMsgTempStatsReq = (62 << 8) | 5;     // 15877: TemperatureMcuDataFetcher
static constexpr int32_t kMcuMsgTempStatsResp = (62 << 8) | 6;    // 15878: Temperature$McuTemperatureStatsRecord

// SM-L705F hardware sensor types exposed by oww_sensors_bridge.
static constexpr int32_t kSensorTypeLight = 5;
static constexpr int32_t kSensorTypePressure = 6;
static constexpr int32_t kSensorTypeStepCounter = 19;
static constexpr int32_t kSensorTypeHeartRate = 21;
static constexpr int32_t kSensorTypeWristTiltGesture = 26;
static constexpr int32_t kSensorTypeLowLatencyOffbody = 34;
static constexpr int32_t kSensorTypeSamsungWristDown = 69655;  // com.samsung.sensor.wrist_down
static constexpr int32_t kSensorTypeSamsungSkinTemp = 69686;   // com.samsung.sensor.skin_temp

// Standard sensor timing/retention policy.
static constexpr int64_t kHrMeasureMaxDurationMs = 75000;   // Safety cap if HeyHeartRate dies without enable=0
static constexpr int64_t kHrOneShotTimeoutMs = 15000;       // Brief on-demand HR read for stats/complications
static constexpr int64_t kBaroSampleDurationMs = 15000;     // Keep barometer active 15s on Altitude app open
static constexpr int64_t kTempSampleDurationMs = 10000;     // Keep MLX90632 skin temp active 10s on request
static constexpr int64_t kGestureDebounceMs = 1200;
static constexpr int64_t kStepPushMinIntervalMs = 3000;
static constexpr int64_t kBaroPushMinIntervalMs = 2000;
static constexpr size_t kMaxAltitudeHistory = 24;
static constexpr float kSeaLevelHpa = 1013.25f;
static constexpr float kWristSkinBaselineC = 33.5f;

// ============================================================================
// Minimal zero-dependency Proto3 wire encoder / decoder
// ============================================================================

void pbAppendVarint(std::vector<uint8_t>* out, uint64_t v) {
    while (v >= 0x80u) {
        out->push_back(static_cast<uint8_t>((v & 0x7fu) | 0x80u));
        v >>= 7;
    }
    out->push_back(static_cast<uint8_t>(v));
}

void pbAppendTag(std::vector<uint8_t>* out, uint32_t fieldNum, uint32_t wireType) {
    pbAppendVarint(out, (static_cast<uint64_t>(fieldNum) << 3) | (wireType & 0x7u));
}

void pbAppendUInt32(std::vector<uint8_t>* out, uint32_t fieldNum, uint32_t v, bool emitZero = false) {
    if (v == 0u && !emitZero) return;
    pbAppendTag(out, fieldNum, 0u);
    pbAppendVarint(out, v);
}

void pbAppendInt32(std::vector<uint8_t>* out, uint32_t fieldNum, int32_t v, bool emitZero = false) {
    if (v == 0 && !emitZero) return;
    pbAppendTag(out, fieldNum, 0u);
    // Protobuf int32 negative values are encoded as 10-byte two's-complement uint64 varints.
    pbAppendVarint(out, static_cast<uint64_t>(static_cast<int64_t>(v)));
}

void pbAppendBytes(std::vector<uint8_t>* out, uint32_t fieldNum, const std::vector<uint8_t>& msg) {
    if (msg.empty()) return;
    pbAppendTag(out, fieldNum, 2u);
    pbAppendVarint(out, msg.size());
    out->insert(out->end(), msg.begin(), msg.end());
}

void pbAppendPackedInt32(std::vector<uint8_t>* out, uint32_t fieldNum, const std::vector<int32_t>& vals) {
    if (vals.empty()) return;
    std::vector<uint8_t> packed;
    packed.reserve(vals.size() * 3u);
    for (int32_t v : vals) {
        pbAppendVarint(&packed, static_cast<uint64_t>(static_cast<int64_t>(v)));
    }
    pbAppendBytes(out, fieldNum, packed);
}

bool pbReadVarint(const uint8_t* data, size_t len, size_t* pos, uint64_t* outVal) {
    uint64_t result = 0;
    unsigned shift = 0;
    while (*pos < len && shift < 64u) {
        uint8_t b = data[(*pos)++];
        result |= static_cast<uint64_t>(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) {
            *outVal = result;
            return true;
        }
        shift += 7u;
    }
    return false;
}

// Extracts the first varint field with number `targetField` from a Protobuf message.
bool pbFindVarintField(const uint8_t* data, size_t len, uint32_t targetField, uint64_t* outVal) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(data, len, &pos, &tag)) return false;
        const uint32_t fieldNum = static_cast<uint32_t>(tag >> 3);
        const uint32_t wireType = static_cast<uint32_t>(tag & 0x7u);
        if (wireType == 0u) {
            uint64_t v = 0;
            if (!pbReadVarint(data, len, &pos, &v)) return false;
            if (fieldNum == targetField) {
                *outVal = v;
                return true;
            }
        } else if (wireType == 1u) {
            if (pos + 8u > len) return false;
            pos += 8u;
        } else if (wireType == 2u) {
            uint64_t subLen = 0;
            if (!pbReadVarint(data, len, &pos, &subLen) || subLen > (len - pos)) return false;
            pos += static_cast<size_t>(subLen);
        } else if (wireType == 5u) {
            if (pos + 4u > len) return false;
            pos += 4u;
        } else {
            return false;
        }
    }
    return false;
}

// ============================================================================
// Verified OPPO SensorHub Protobuf Builders
// ============================================================================

struct AltitudeSample {
    int32_t altitudeM = 0;
    int32_t pressureHpa = 1013;
    uint32_t timestampSec = 0;
    uint32_t pointId = 0;
};

// International Standard Atmosphere (ISA): h = 44330 * (1 - (P / P0)^(1/5.255))
int32_t pressureHpaToAltitudeM(float pressureHpa, float seaLevelHpa = kSeaLevelHpa) {
    if (!(pressureHpa >= 300.0f && pressureHpa <= 1100.0f) || seaLevelHpa <= 100.0f) {
        return 0;
    }
    const double ratio = static_cast<double>(pressureHpa) / static_cast<double>(seaLevelHpa);
    const double alt = 44330.0 * (1.0 - std::pow(ratio, 0.19029495718363465));
    const int32_t rounded = static_cast<int32_t>(std::lround(alt));
    return std::max<int32_t>(-800, std::min<int32_t>(8800, rounded));
}

int32_t clampPressureHpa(float pressureHpa) {
    const int32_t rounded = static_cast<int32_t>(std::lround(static_cast<double>(pressureHpa)));
    return std::max<int32_t>(300, std::min<int32_t>(1100, rounded));
}

std::vector<uint8_t> encodeSimpleStatusProto(uint32_t status) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, status, true);
    return out;
}

// HeartRate$Heart (msgId 2318): 1=hr, 2=accuracy, 3=state (0=valid, 1=off-wrist, 2=measuring)
std::vector<uint8_t> encodeHeartRateRealtimeProto(uint32_t bpm, uint32_t accuracy, uint32_t state) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, bpm, true);
    pbAppendUInt32(&out, 2u, accuracy, true);
    pbAppendUInt32(&out, 3u, state, true);
    return out;
}

std::vector<uint8_t> encodeHrItemProto(uint32_t bpm, uint32_t tsSec) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, bpm, true);
    pbAppendUInt32(&out, 2u, tsSec, true);
    return out;
}

// HeartRate$HrStatsDataRsp (msgId 2312)
std::vector<uint8_t> encodeHrStatsProto(uint32_t latestBpm, uint32_t latestTs,
                                        uint32_t minBpm, uint32_t minTs,
                                        uint32_t maxBpm, uint32_t maxTs) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, 0u, true);  // offset = 0 (today)
    if (latestBpm > 0u) {
        const auto latest = encodeHrItemProto(latestBpm, latestTs);
        pbAppendBytes(&out, 2u, latest);   // latest_
        pbAppendBytes(&out, 10u, latest);  // complication_ (WatchFace HR complication)
        pbAppendBytes(&out, 6u, encodeHrItemProto(minBpm > 0u ? minBpm : latestBpm,
                                                  minBpm > 0u ? minTs : latestTs));  // quiet_
    }
    if (minBpm > 0u) {
        pbAppendBytes(&out, 3u, encodeHrItemProto(minBpm, minTs));  // min_
    }
    if (maxBpm > 0u) {
        pbAppendBytes(&out, 4u, encodeHrItemProto(maxBpm, maxTs));  // max_
    }
    return out;
}

// Daily$DailyData: 1=step, 2=calorie, 3=exercise, 4=active
std::vector<uint8_t> encodeDailyDataProto(uint32_t steps, uint32_t calories,
                                          uint32_t exerciseMin, uint32_t activeHours) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, steps, true);
    pbAppendUInt32(&out, 2u, calories, true);
    pbAppendUInt32(&out, 3u, exerciseMin, true);
    pbAppendUInt32(&out, 4u, activeHours, true);
    return out;
}

// Daily$DailyUiStats (msgId 1796): 1=data, 2=goal, 7=distance(m), 8=baseCalorie, 9=sportMin, 10=activePercent, 14=light
std::vector<uint8_t> encodeDailyUiStatsProto(uint32_t steps, uint32_t lightLux) {
    const uint32_t activeCal = (steps * 4u) / 100u;     // ~0.04 kcal/step
    const uint32_t distanceM = (steps * 72u) / 100u;    // ~0.72 m/step
    const uint32_t exerciseMin = steps / 100u;          // ~100 steps/min brisk walk
    const uint32_t activeHours = (steps > 0u) ? std::min<uint32_t>(12u, 1u + steps / 500u) : 0u;
    const uint32_t activePct = std::min<uint32_t>(100u, (steps * 100u) / 8000u);

    std::vector<uint8_t> out;
    pbAppendBytes(&out, 1u, encodeDailyDataProto(steps, activeCal, exerciseMin, activeHours));
    pbAppendBytes(&out, 2u, encodeDailyDataProto(8000u, 300u, 30u, 12u));  // default daily goals
    pbAppendUInt32(&out, 7u, distanceM, true);
    pbAppendUInt32(&out, 8u, 1400u + activeCal, true);  // baseCalorie
    pbAppendUInt32(&out, 9u, exerciseMin, false);
    pbAppendUInt32(&out, 10u, activePct, false);
    pbAppendUInt32(&out, 14u, lightLux, false);
    return out;
}

// AltitudePressure$AltitudePressureData (msgId 15106 & 15109)
std::vector<uint8_t> encodeAltitudePressureProto(const AltitudeSample& cur,
                                                 const AltitudeSample& maxAlt,
                                                 const AltitudeSample& minAlt,
                                                 const AltitudeSample& maxPres,
                                                 const AltitudeSample& minPres,
                                                 uint32_t startTimeSec,
                                                 const std::deque<AltitudeSample>& history) {
    std::vector<uint8_t> out;
    pbAppendInt32(&out, 1u, 0, true);  // baseBaroErrCode = 0 (OK)
    pbAppendInt32(&out, 2u, maxAlt.altitudeM, true);
    pbAppendUInt32(&out, 3u, maxAlt.timestampSec, true);
    pbAppendUInt32(&out, 4u, static_cast<uint32_t>(maxPres.pressureHpa), true);
    pbAppendUInt32(&out, 5u, maxPres.timestampSec, true);
    pbAppendInt32(&out, 6u, minAlt.altitudeM, true);
    pbAppendUInt32(&out, 7u, minAlt.timestampSec, true);
    pbAppendUInt32(&out, 8u, static_cast<uint32_t>(minPres.pressureHpa), true);
    pbAppendUInt32(&out, 9u, minPres.timestampSec, true);
    pbAppendUInt32(&out, 10u, startTimeSec, true);
    pbAppendUInt32(&out, 11u, cur.timestampSec, true);
    pbAppendInt32(&out, 12u, cur.altitudeM, true);
    pbAppendInt32(&out, 13u, cur.pressureHpa, true);
    for (const auto& pt : history) {
        std::vector<uint8_t> item;
        pbAppendInt32(&item, 1u, pt.altitudeM, true);
        pbAppendUInt32(&item, 2u, static_cast<uint32_t>(pt.pressureHpa), true);
        pbAppendUInt32(&item, 3u, pt.pointId, true);
        pbAppendBytes(&out, 14u, item);
    }
    return out;
}

// Temperature$McuTemperatureStatsRecord (msgId 15878)
// 1=remainingDays, 2=state, 3=yAxisRange (hundredths C, e.g. 200 = +-2.0C), 4=timestamp, 5=repeated int32 temps (delta*100)
std::vector<uint8_t> encodeTemperatureStatsProto(uint32_t timestampSec,
                                                 const std::vector<int32_t>& deltaHundredths) {
    std::vector<uint8_t> out;
    pbAppendUInt32(&out, 1u, 0u, true);    // remainingDays = 0 (baseline ready)
    pbAppendUInt32(&out, 2u, 0u, true);    // state = 0 (normal)
    pbAppendUInt32(&out, 3u, 200u, true);  // yAxisRange = 200 (+-2.00 C)
    pbAppendUInt32(&out, 4u, timestampSec, true);
    pbAppendPackedInt32(&out, 5u, deltaHundredths);
    return out;
}

// Common$CombinedStatsDataRsp (msgId 7944, A.319): 1=daily, 2=hr, 6=temperature
std::vector<uint8_t> encodeCombinedStatsProto(const std::vector<uint8_t>& dailyProto,
                                              const std::vector<uint8_t>& hrProto,
                                              const std::vector<uint8_t>& tempProto) {
    std::vector<uint8_t> out;
    pbAppendBytes(&out, 1u, dailyProto);
    pbAppendBytes(&out, 2u, hrProto);
    pbAppendBytes(&out, 6u, tempProto);
    return out;
}

int64_t monotonicMs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

uint32_t wallClockSec() {
    const time_t now = std::time(nullptr);
    return (now > 0) ? static_cast<uint32_t>(now) : 0u;
}

int32_t localCalendarDay() {
    const time_t now = std::time(nullptr);
    struct tm lt {};
    if (localtime_r(&now, &lt) == nullptr) {
        return static_cast<int32_t>(now / 86400);
    }
    return (lt.tm_year + 1900) * 1000 + lt.tm_yday;
}

struct McuAutoResponse {
    int32_t reqMsgId;
    int32_t respMsgId;
    const uint8_t* payload;
    size_t payloadLen;
};

// HeyAccessory KscProto.SaveResponse / RemoveResponse: field 1 (errorCode, uint32) = 1 (success).
static constexpr uint8_t kKscSuccessProto[] = {0x08, 0x01};
// HeyAccessory AncsManager / HeyDeviceCompanion DmMcuDataService (7216): field 1 (status) = 0/1.
static constexpr uint8_t kAncsDisconnectedProto[] = {0x08, 0x00};
// HeyHealthService DetailFetcher packet response (all 17 fetchers share proto3 schema:
// field 1 = hasMore(bool), field 2 = startTime(uint32), field 3 = endTime(uint32), field 4 = data[]).
// Sending hasMore=false immediately completes syncEnd(timeout=false, size=0) and releases WakeLock
// without hanging 10 seconds per fetcher on SM-L705F (no BES2700 MCU history store).
static constexpr uint8_t kHealthEmptyDoneProto[] = {0x08, 0x00};

// Native HeySetupWizard CapabilitySynData$CapabilitySync for wear:oobe cmd=10
// (WHAT_FROM_ACTIVITY_SYNC_END: e(f2)=11, c(f4)=12, b(f5)=9, a(f6)=10, f(f9)=true).
static constexpr uint8_t kOobeFinishCapSyncProto[] = {
    0x10, 0x0b, 0x20, 0x0c, 0x28, 0x09, 0x30, 0x0a, 0x48, 0x01
};

// Add additional static request->response entries here when future logs reveal required MCU ACKs.
static constexpr McuAutoResponse kResponseTable[] = {
    {389, 390, kKscSuccessProto, sizeof(kKscSuccessProto)},               // KscProto SaveRequest -> SaveResponse
    {391, 392, kKscSuccessProto, sizeof(kKscSuccessProto)},               // KscProto RemoveRequest -> RemoveResponse
    {7215, 7216, kAncsDisconnectedProto, sizeof(kAncsDisconnectedProto)}, // AncsManager status query (payload built dynamically)
    // HeyHealthService 17 DetailFetchers (verified against A.319 HeyHealthService classes2.dis La3/a;):
    {1281, 1282, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 5:1->2   HrvDetailFetcher
    {1283, 1284, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 5:3->4   StressStatsDetailFetcher
    {1293, 1294, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 5:13->14 RelaxDetailFetcher
    {1537, 1538, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 6:1->2   DailySpO2DetailFetcher
    {1541, 1542, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 6:5->6   SpO2WarnDetailFetcher
    {1793, 1794, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 7:1->2   ActivityDetailFetcher
    {1835, 1836, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 7:43->44 ActivityStatsDetailFetcher
    {2305, 2306, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 9:1->2   HeartRateDetailFetcher
    {2307, 2308, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 9:3->4   AFibDetailFetcher
    {2309, 2310, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 9:5->6   HeartRateWarnDetailFetcher
    {2329, 2330, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 9:25->26 HeartRateStatsDetailFetcher
    {2561, 2562, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 10:1->2  SleepDetailFetcher
    {2563, 2564, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 10:3->4  SleepBreathDetailFetcher
    {2567, 2568, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)},   // 10:7->8  SleepStatsDetailFetcher
    {15875, 15876, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)}, // 62:3->4  TemperatureStatsDetailFetcher
    {29697, 29698, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)}, // 116:1->2 SunlightDetailFetcher
    {29699, 29700, kHealthEmptyDoneProto, sizeof(kHealthEmptyDoneProto)}, // 116:3->4 SunlightStatsDetailFetcher
};

const McuAutoResponse* lookupResponse(int32_t reqMsgId) {
    for (const auto& entry : kResponseTable) {
        if (entry.reqMsgId == reqMsgId) {
            return &entry;
        }
    }
    return nullptr;
}

const char* oafBridgeChannelName(uint8_t channel) {
    switch (channel) {
        case kOafBridgeChanDm: return "wear:devicemanager";
        case kOafBridgeChanHealth: return "wear:health";
        case kOafBridgeChanSports: return "wear:sports";
        case kOafBridgeChanOobe: return "wear:oobe";
        default: return "unknown";
    }
}

bool isValidMacString(const std::string& s) {
    if (s.size() != 17u) return false;
    for (size_t i = 0; i < 17u; ++i) {
        if ((i % 3u) == 2u) {
            if (s[i] != ':') return false;
        } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return s != "00:00:00:00:00:00";
}

std::string normalizeMacUpper(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return isValidMacString(s) ? s : std::string();
}

std::string formatMacBytesUpper(const uint8_t bda[6]) {
    if (!bda) return {};
    bool nonZero = false;
    for (int i = 0; i < 6; ++i) {
        if (bda[i] != 0u) {
            nonZero = true;
            break;
        }
    }
    if (!nonZero) return {};
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  static_cast<unsigned>(bda[0]), static_cast<unsigned>(bda[1]),
                  static_cast<unsigned>(bda[2]), static_cast<unsigned>(bda[3]),
                  static_cast<unsigned>(bda[4]), static_cast<unsigned>(bda[5]));
    return std::string(buf);
}

// Encodes A.319 HeyDeviceCompanion AncsStatusMessage$AncsStatus (MCU 7216):
//   field 1 (0x08, uint32): status (1=connected, 0=disconnected)
//   field 2 (0x12, string): btAddress  (matched against Settings.Secure primary_device_ios_bt_address)
//   field 3 (0x1a, string): bleAddress (matched against Settings.Secure multiple_link_primary_address)
std::vector<uint8_t> encodeAncsStatusProto(bool connected,
                                           const std::string& btAddr,
                                           const std::string& bleAddr) {
    std::vector<uint8_t> out;
    out.reserve(2u + (btAddr.empty() ? 0u : (2u + btAddr.size())) +
                (bleAddr.empty() ? 0u : (2u + bleAddr.size())));
    out.push_back(0x08u);
    out.push_back(connected ? 0x01u : 0x00u);
    if (!btAddr.empty() && btAddr.size() < 128u) {
        out.push_back(0x12u);
        out.push_back(static_cast<uint8_t>(btAddr.size()));
        out.insert(out.end(), btAddr.begin(), btAddr.end());
    }
    if (!bleAddr.empty() && bleAddr.size() < 128u) {
        out.push_back(0x1au);
        out.push_back(static_cast<uint8_t>(bleAddr.size()));
        out.insert(out.end(), bleAddr.begin(), bleAddr.end());
    }
    return out;
}

bool parseDccEventPacket(const uint8_t* pkt, size_t n, uint8_t* outType, uint8_t* outVal,
                         std::string* outBleMac = nullptr, std::string* outBtMac = nullptr) {
    if (!pkt || (n != 6u && n != 18u) || !outType || !outVal) {
        return false;
    }
    if (std::memcmp(pkt, kDccEventMagic, sizeof(kDccEventMagic)) != 0) {
        return false;
    }
    *outType = pkt[4];
    *outVal = pkt[5];
    if (outBleMac) {
        *outBleMac = (n == 18u) ? formatMacBytesUpper(pkt + 6) : std::string();
    }
    if (outBtMac) {
        *outBtMac = (n == 18u) ? formatMacBytesUpper(pkt + 12) : std::string();
    }
    return true;
}

// Safe argv-only subprocess execution (no shell) with stdout capture for Android settings/pm/am.
int runToolCapture(const std::vector<std::string>& args, std::string* outStdout = nullptr) {
    if (args.empty()) return -1;
    int pipefd[2] = {-1, -1};
    if (outStdout) {
        outStdout->clear();
        if (pipe2(pipefd, O_CLOEXEC) != 0) {
            return -1;
        }
    }
    pid_t pid = fork();
    if (pid < 0) {
        if (pipefd[0] >= 0) close(pipefd[0]);
        if (pipefd[1] >= 0) close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (!outStdout) dup2(devnull, STDOUT_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        if (outStdout) {
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[0]);
            close(pipefd[1]);
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1u);
        for (const auto& s : args) {
            argv.push_back(const_cast<char*>(s.c_str()));
        }
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
    if (outStdout) {
        close(pipefd[1]);
        char buf[256];
        for (;;) {
            ssize_t r = read(pipefd[0], buf, sizeof(buf));
            if (r > 0) {
                if (outStdout->size() < 4096u) {
                    outStdout->append(buf, static_cast<size_t>(r));
                }
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(pipefd[0]);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string trimCopy(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r')) {
        ++start;
    }
    return s.substr(start);
}

std::string readAndroidSetting(const char* ns, const char* key) {
    std::string out;
    int rc = runToolCapture({"/system/bin/settings", "get", ns, key}, &out);
    if (rc != 0) return {};
    out = trimCopy(out);
    if (out == "null") return {};
    return out;
}

bool writeAndroidSetting(const char* ns, const char* key, const std::string& val) {
    return runToolCapture({"/system/bin/settings", "put", ns, key, val}, nullptr) == 0;
}

// Inspects Fluoride /data/misc/bluedroid/bt_config.conf for a bonded iPhone/dual-mode identity
// BT address (the [xx:xx:xx:xx:xx:xx] section holding LE_KEY_PID / LinkKey) when distinct from
// the current BLE RPA. Returns empty string if unreadable or not present.
std::string lookupBtIdentityFromConfig(const std::string& bleMacUpper,
                                       const char* cfgPath = "/data/misc/bluedroid/bt_config.conf") {
    std::ifstream in(cfgPath);
    if (!in.is_open()) return {};
    std::string curSection;
    bool hasLePid = false;
    bool hasLinkKey = false;
    std::string bestPidMac;
    std::string bestAnyMac;
    auto flushSection = [&]() {
        if (isValidMacString(curSection) && curSection != bleMacUpper) {
            if (hasLePid && bestPidMac.empty()) {
                bestPidMac = curSection;
            }
            if ((hasLePid || hasLinkKey) && bestAnyMac.empty()) {
                bestAnyMac = curSection;
            }
        }
    };
    std::string line;
    while (std::getline(in, line)) {
        line = trimCopy(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            flushSection();
            curSection = normalizeMacUpper(line.substr(1, line.size() - 2));
            hasLePid = false;
            hasLinkKey = false;
        } else if (!curSection.empty()) {
            if (line.rfind("LE_KEY_PID", 0) == 0) {
                hasLePid = true;
            } else if (line.rfind("LinkKey", 0) == 0) {
                hasLinkKey = true;
            }
        }
    }
    flushSection();
    return !bestPidMac.empty() ? bestPidMac : bestAnyMac;
}

// HeyDeviceCompanion routes 5 wear:devicemanager responses through BES2700 MCU
// (classId=4, msgId=10/14/16/30 -> DCC 1034/1038/1040/1054) instead of AP OAF
// when persist.sys.oaf.support=true. Map them back to wear:devicemanager commandIds
// so libbluetooth_shim.c delivers them over the live 0000aa15 OAF session.
bool mapMcuMsgToOafDmCmd(int32_t msgId, size_t payloadLen, uint8_t* outCmd) {
    if (!outCmd) return false;
    switch (msgId) {
        case 1034:  // (4<<8)+10: TimeMessageHandler -> commandId 5
            *outCmd = 5u;
            return true;
        case 1038:  // (4<<8)+14: SystemInfoMessageHandler (ConnectDeviceInfo) -> commandId 7
            *outCmd = 7u;
            return true;
        case 1040:  // (4<<8)+16: BatteryMessageHandler (cmd 8, non-empty) / KeepAliveMessageHandler (cmd 73, empty)
            *outCmd = (payloadLen == 0u) ? 73u : 8u;
            return true;
        case 1054:  // (4<<8)+30: FindPhoneMessageHandler -> commandId 15
            *outCmd = 15u;
            return true;
        case 1105:  // (4<<8)+81: A.319 PeerDeviceInfoHandler -> commandId 35
            *outCmd = 35u;
            return true;
        case 1118:  // (4<<8)+94: A.319 TouchTransferWFHandler -> commandId 166 (0xA6)
            *outCmd = 166u;
            return true;
        default:
            return false;
    }
}

// On A.319 (ColorOS 17.0.0), HeyDeviceCompanion's SystemInfo/Battery/PeerDeviceInfo/TouchTransferWF
// handlers call AbsMessageHandler.e(), prepending a 5-byte Multi-Link mChannel header
// ({0x00, 0x00, 0x00, 0x00, deviceSequence=1|2}) before sending to McuManager. Strip it so the
// iPhone receives pure protobuf over 0000aa15 OAF while keeping A.125 raw payloads untouched.
void stripA319DmChannelPrefix(int32_t msgId, const uint8_t* payload, size_t payloadLen,
                              const uint8_t** outPayload, size_t* outLen) {
    if (outPayload) *outPayload = payload;
    if (outLen) *outLen = payloadLen;
    if (!payload || payloadLen < 5u) return;
    if (msgId != 1038 && msgId != 1040 && msgId != 1105 && msgId != 1118) return;
    if (payload[0] == 0x00u && payload[1] == 0x00u && payload[2] == 0x00u && payload[3] == 0x00u &&
        (payload[4] == 0x01u || payload[4] == 0x02u)) {
        if (outPayload) *outPayload = payload + 5;
        if (outLen) *outLen = payloadLen - 5;
    }
}

// Extended multi-channel MCU->OAF mapper (v0.2.25 / v0.3.3 A.319):
//   - Channel 0 (wear:devicemanager): 1034->5, 1038->7, 1040->8/73, 1054->15, 1105->35, 1118->166
//   - Channel 1 (wear:health):        9907 ((38<<8)+179) -> 135 (HeyHealthService Lk4/e;.b)
//   - Channel 2 (wear:sports):        10007 ((39<<8)+23) -> 12,
//                                     10011 ((39<<8)+27) -> 14,
//                                     10000 ((39<<8)+16) -> 44
bool mapMcuMsgToOafBridge(int32_t msgId, size_t payloadLen, uint8_t* outChannel, uint8_t* outCmd) {
    if (!outChannel || !outCmd) return false;
    if (mapMcuMsgToOafDmCmd(msgId, payloadLen, outCmd)) {
        *outChannel = kOafBridgeChanDm;
        return true;
    }
    switch (msgId) {
        case 9907:   // (38<<8)+179: HeyHealthService wear:health cmd 135
            *outChannel = kOafBridgeChanHealth;
            *outCmd = 135u;
            return true;
        case 10007:  // (39<<8)+23: HeyHealthService wear:sports cmd 12
            *outChannel = kOafBridgeChanSports;
            *outCmd = 12u;
            return true;
        case 10011:  // (39<<8)+27: HeyHealthService wear:sports cmd 14
            *outChannel = kOafBridgeChanSports;
            *outCmd = 14u;
            return true;
        case 10000:  // (39<<8)+16: HeyHealthService wear:sports cmd 44
            *outChannel = kOafBridgeChanSports;
            *outCmd = 44u;
            return true;
        default:
            return false;
    }
}

ssize_t forwardDmPayloadToOafBridge(int32_t msgId, uint8_t cmdId,
                                    const uint8_t* payload, size_t payloadLen,
                                    const char* sockNameOverride = nullptr,
                                    uint8_t channel = kOafBridgeChanDm) {
    if (payloadLen > kOafDmBridgeMaxPayload) {
        ALOGW("MCU OAF bridge msgId=%d ch=%u cmd=%u payload=%zu exceeds bridge cap (%zu); dropping",
              msgId, static_cast<unsigned>(channel), static_cast<unsigned>(cmdId),
              payloadLen, kOafDmBridgeMaxPayload);
        return -1;
    }
    const char* sockName = sockNameOverride ? sockNameOverride : kOafDmBridgeSocketName;
    const size_t nameLen = std::strlen(sockName);
    if (nameLen == 0 || nameLen >= sizeof(sockaddr_un::sun_path) - 1) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ALOGW("MCU OAF bridge socket() failed errno=%d", errno);
        return -1;
    }

    sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';  // Abstract Unix namespace (zero filesystem permission friction)
    std::memcpy(addr.sun_path + 1, sockName, nameLen);
    const socklen_t addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + nameLen);

    std::vector<uint8_t> pkt(8 + payloadLen);
    std::memcpy(pkt.data(), kOafDmBridgeMagic, 4);
    pkt[4] = cmdId;
    pkt[5] = channel;
    pkt[6] = static_cast<uint8_t>((payloadLen >> 8) & 0xffu);
    pkt[7] = static_cast<uint8_t>(payloadLen & 0xffu);
    if (payloadLen > 0 && payload != nullptr) {
        std::memcpy(pkt.data() + 8, payload, payloadLen);
    }

    const ssize_t rc = sendto(fd, pkt.data(), pkt.size(), MSG_DONTWAIT,
                              reinterpret_cast<const sockaddr*>(&addr), addrLen);
    const int savedErr = errno;
    close(fd);

    if (rc < 0) {
        ALOGW("MCU OAF bridge sendto(@%s, msgId=%d, ch=%s, cmd=%u, len=%zu) failed errno=%d",
              sockName, msgId, oafBridgeChannelName(channel),
              static_cast<unsigned>(cmdId), payloadLen, savedErr);
    } else {
        ALOGI("Forwarded MCU msgId=%d -> OAF %s cmd=%u (len=%zu, sent=%zd)",
              msgId, oafBridgeChannelName(channel), static_cast<unsigned>(cmdId), payloadLen, rc);
    }
    return rc;
}

// Encodes payload matching android.app.wear.IDataChangeListener$Stub.onTransact +
// McuData.readFromParcel (little-endian int32 words unpacked via McuData.intToBytes).
void buildNotifyParcel(android::Parcel* out, int32_t msgType, const uint8_t* payload, size_t len) {
    out->writeInterfaceToken(android::String16(kSensorDataListenerDesc));
    out->writeInt32(msgType);
    if (!payload || len == 0) {
        out->writeInt32(0);
        return;
    }
    const size_t clampedLen = std::min<size_t>(len, static_cast<size_t>(kMaxPayloadBytes));
    out->writeInt32(1);
    out->writeInt32(static_cast<int32_t>(clampedLen));
    for (size_t off = 0; off < clampedLen; off += 4) {
        uint32_t word = 0;
        for (size_t i = 0; i < 4 && (off + i) < clampedLen; ++i) {
            word |= static_cast<uint32_t>(payload[off + i]) << (i * 8);
        }
        out->writeInt32(static_cast<int32_t>(word));
    }
}

class DccStubService;

class DataEventConnectionStub final : public android::BBinder {
public:
    explicit DataEventConnectionStub(const android::wp<DccStubService>& parent)
        : mParent(parent) {}

    android::status_t onTransact(uint32_t code,
                                 const android::Parcel& data,
                                 android::Parcel* reply,
                                 uint32_t flags) override;

private:
    android::wp<DccStubService> mParent;
};

class DccStubService final : public android::BBinder {
public:
    DccStubService() : mDeathRecipient(new ListenerDeathRecipient(this)) {}

    void addListener(const android::sp<android::IBinder>& cb, int32_t msgId) {
        if (!cb) return;
        bool added = false;
        size_t total = 0;
        {
            std::lock_guard<std::mutex> lock(mListenerLock);
            for (const auto& existing : mListeners) {
                if (existing == cb) {
                    return;
                }
            }
            if (mListeners.size() >= kMaxListeners) {
                ALOGW("Listener table full (%zu); dropping oldest listener", mListeners.size());
                mListeners.front()->unlinkToDeath(mDeathRecipient);
                mListeners.erase(mListeners.begin());
            }
            mListeners.push_back(cb);
            added = true;
            total = mListeners.size();
        }
        if (added) {
            // linkToDeath returns INVALID_OPERATION on local BBinders (e.g. --self-test); ignore it.
            (void)cb->linkToDeath(mDeathRecipient);
            ALOGI("Registered MCU listener %p (msgId=%d, total=%zu)", cb.get(), msgId, total);
        }
    }

    void removeListener(const android::sp<android::IBinder>& cb, const char* reason) {
        if (!cb) return;
        bool removed = false;
        size_t remaining = 0;
        {
            std::lock_guard<std::mutex> lock(mListenerLock);
            auto it = std::find(mListeners.begin(), mListeners.end(), cb);
            if (it != mListeners.end()) {
                mListeners.erase(it);
                removed = true;
            }
            remaining = mListeners.size();
        }
        if (removed) {
            (void)cb->unlinkToDeath(mDeathRecipient);
            ALOGI("Removed MCU listener %p (%s, remaining=%zu)", cb.get(), reason, remaining);
        }
    }

    bool waitForPendingDispatches(uint32_t timeoutMs) {
        std::unique_lock<std::mutex> lock(mDispatchLock);
        return mDispatchCv.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this]() { return mPendingDispatches == 0; });
    }

    android::status_t onTransact(uint32_t code,
                                 const android::Parcel& data,
                                 android::Parcel* reply,
                                 uint32_t flags) override {
        (void)flags;
        if (code == INTERFACE_TRANSACTION) {
            if (reply) reply->writeString16(android::String16(kDeamonServiceDesc));
            return android::NO_ERROR;
        }
        switch (code) {
            case 1: { /* sendInfo(int msgId, OppoDeamonData data) -> int */
                if (!data.enforceInterface(android::String16(kDeamonServiceDesc))) {
                    ALOGW("sendInfo: interface mismatch");
                    replyInt(reply, 0);
                    return android::NO_ERROR;
                }
                int32_t msgId = -1;
                if (data.readInt32(&msgId) != android::OK) {
                    ALOGW("sendInfo: failed to read msgId");
                    replyInt(reply, 0);
                    return android::NO_ERROR;
                }
                int32_t nonNull = 0;
                if (data.readInt32(&nonNull) != android::OK) {
                    ALOGW("sendInfo: failed to read nonNull marker (msgId=%d)", msgId);
                    replyInt(reply, 0);
                    return android::NO_ERROR;
                }
                int32_t payloadLen = 0;
                bool payloadValid = true;
                std::vector<uint8_t> payloadBytes;
                if (nonNull != 0) {
                    if (data.readInt32(&payloadLen) != android::OK) {
                        ALOGW("sendInfo: failed to read payload len (msgId=%d)", msgId);
                        payloadValid = false;
                        payloadLen = -1;
                    } else if (payloadLen == -1 && data.dataAvail() == 0) {
                        uint8_t ch = 0, cmd = 0;
                        const bool allowNullBytes =
                            mapMcuMsgToOafBridge(msgId, 0u, &ch, &cmd) ||
                            lookupResponse(msgId) != nullptr ||
                            msgId == kMcuMsgOwSwitchReq ||
                            msgId == kMcuMsgOwStatusReq ||
                            msgId == kMcuMsgDailyStatsReq ||
                            msgId == kMcuMsgHrStatsReq ||
                            msgId == kMcuMsgCombinedStatsReq ||
                            msgId == kMcuMsgAltitudeReq ||
                            msgId == kMcuMsgTempStatsReq;
                        if (allowNullBytes) {
                            // Java callers may pass null byte[] for zero-arg queries -> Parcel.writeByteArray(null) writes -1.
                            payloadLen = 0;
                        } else {
                            ALOGW("sendInfo: invalid/truncated payload len=%d avail=%zu (msgId=%d)",
                                  payloadLen, data.dataAvail(), msgId);
                            payloadValid = false;
                            payloadLen = -1;
                        }
                    } else if (payloadLen < 0 ||
                               payloadLen > kMaxPayloadBytes ||
                               static_cast<size_t>(payloadLen) > data.dataAvail()) {
                        ALOGW("sendInfo: invalid/truncated payload len=%d avail=%zu (msgId=%d)",
                              payloadLen, data.dataAvail(), msgId);
                        payloadValid = false;
                        payloadLen = -1;
                    } else if (payloadLen > 0) {
                        payloadBytes.resize(static_cast<size_t>(payloadLen));
                        if (data.read(payloadBytes.data(), payloadBytes.size()) != android::OK) {
                            ALOGW("sendInfo: failed to read %d payload bytes (msgId=%d)",
                                  payloadLen, msgId);
                            payloadBytes.clear();
                            payloadValid = false;
                        }
                    }
                }
                const uint32_t seq = mSendSeq.fetch_add(1, std::memory_order_relaxed) + 1;
                if (seq <= kLogFirstN || (seq % kLogEveryN) == 0) {
                    ALOGI("sendInfo msgId=%d len=%d (seq=%u)", msgId, payloadLen, seq);
                }
                if (payloadValid) {
                    uint8_t oafChan = 0;
                    uint8_t oafCmd = 0;
                    if (mapMcuMsgToOafBridge(msgId, payloadBytes.size(), &oafChan, &oafCmd)) {
                        const uint8_t* fwdPtr = payloadBytes.empty() ? nullptr : payloadBytes.data();
                        size_t fwdLen = payloadBytes.size();
                        stripA319DmChannelPrefix(msgId, fwdPtr, fwdLen, &fwdPtr, &fwdLen);
                        (void)forwardDmPayloadToOafBridge(msgId, oafCmd,
                                                          fwdPtr,
                                                          fwdLen,
                                                          nullptr,
                                                          oafChan);
                        // After SystemInfo (1038 -> cmd 7) updates phone_linkage_capacity=2 (iOS),
                        // schedule one delayed 3-field MCU 7216 re-sync so HeyDeviceCompanion,
                        // HeyLauncher (mIsPrimaryLinkIOS=true), and HeySystemUI all converge to connected=1.
                        if (msgId == 1038 && mAncsConnected.load(std::memory_order_acquire) &&
                            mRuntimeHelpersEnabled.load(std::memory_order_acquire)) {
                            scheduleAncsIdentityResyncAsync("SystemInfo(1038)", 1200u);
                        }
                    }
                    if (msgId == 3329 /* classId=13, msgId=1: McuSystemSettingsPb.sync_switch_info_t */) {
                        uint64_t swId = 0;
                        uint64_t swState = 0;
                        if (pbFindVarintField(payloadBytes.data(), payloadBytes.size(), 1u, &swId)) {
                            (void)pbFindVarintField(payloadBytes.data(), payloadBytes.size(), 2u, &swState);
                            if (swId == 5u || swId == 23u) {
                                const int32_t respId = (swId == 5u) ? 3383 /* 13:55 SleepMode */
                                                                    : 3407 /* 13:79 DisturbMode */;
                                const uint32_t stVal = (swState != 0u) ? 1u : 0u;
                                const uint32_t cntVal = mSleepSyncCnt.fetch_add(1u, std::memory_order_relaxed) + 1u;
                                std::vector<uint8_t> respBuf;
                                pbAppendUInt32(&respBuf, 1u, stVal, true);  // sync_sleep_mode_t.state
                                pbAppendUInt32(&respBuf, 2u, cntVal, true); // sync_sleep_mode_t.cnt
                                ALOGI("SystemSettings switch loopback: id=%llu state=%u -> respMsgId=%d (cnt=%u)",
                                      static_cast<unsigned long long>(swId), stVal, respId, cntVal);
                                scheduleDynamicResponseAsync(msgId, respId, std::move(respBuf), 10u);
                            }
                        }
                    } else if (!handleSensorHubRequest(msgId, payloadBytes)) {
                        if (const McuAutoResponse* resp = lookupResponse(msgId)) {
                            if (msgId == 7215) {
                                const bool ancsOn = mAncsConnected.load(std::memory_order_acquire);
                                std::vector<uint8_t> buf = buildCurrentAncsProto(ancsOn);
                                scheduleDynamicResponseAsync(msgId, resp->respMsgId, std::move(buf),
                                                             kDefaultResponseDelayMs);
                            } else {
                                scheduleResponseAsync(msgId, resp->respMsgId, resp->payload, resp->payloadLen,
                                                      kDefaultResponseDelayMs);
                            }
                        }
                    }
                }
                replyInt(reply, 0);
                return android::NO_ERROR;
            }
            case 2: { /* registerCallback(int msgId, IDataChangedListener cb) -> int */
                if (data.enforceInterface(android::String16(kDeamonServiceDesc))) {
                    int32_t msgId = -1;
                    if (data.readInt32(&msgId) == android::OK) {
                        android::sp<android::IBinder> cb = data.readStrongBinder();
                        addListener(cb, msgId);
                    }
                } else {
                    ALOGW("registerCallback: interface mismatch");
                }
                replyInt(reply, 0);
                return android::NO_ERROR;
            }
            case 3: { /* unregisterCallback(int msgId, IDataChangedListener cb) -> int */
                if (data.enforceInterface(android::String16(kDeamonServiceDesc))) {
                    int32_t msgId = -1;
                    if (data.readInt32(&msgId) == android::OK) {
                        android::sp<android::IBinder> cb = data.readStrongBinder();
                        removeListener(cb, "unregisterCallback");
                    }
                } else {
                    ALOGW("unregisterCallback: interface mismatch");
                }
                replyInt(reply, 0);
                return android::NO_ERROR;
            }
            case 4: { /* getSensorChannel(int) -> BitTube */
                if (reply) {
                    int fds[2] = {-1, -1};
                    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, fds) == 0) {
                        reply->writeInt32(1);
                        reply->writeDupFileDescriptor(fds[0]);
                        close(fds[0]);
                        // Keep peer end open in a bounded ring so callers polling the BitTube
                        // do not receive an immediate POLLHUP/EOF.
                        std::lock_guard<std::mutex> lock(mRingLock);
                        unsigned slot = mPeerIdx++ & 15u;
                        if (mPeerRing[slot] >= 0) close(mPeerRing[slot]);
                        mPeerRing[slot] = fds[1];
                    } else {
                        reply->writeInt32(0);
                    }
                }
                return android::NO_ERROR;
            }
            case 5: { /* createDataEventConnection(int, IDataChangedListener) -> IDataEventConnection */
                if (data.enforceInterface(android::String16(kDeamonServiceDesc))) {
                    int32_t msgId = -1;
                    if (data.readInt32(&msgId) == android::OK) {
                        android::sp<android::IBinder> cb = data.readStrongBinder();
                        addListener(cb, msgId);
                    }
                } else {
                    ALOGW("createDataEventConnection: interface mismatch");
                }
                if (reply) {
                    android::sp<DataEventConnectionStub> conn = new DataEventConnectionStub(this);
                    reply->writeNoException();
                    reply->writeStrongBinder(conn);
                }
                return android::NO_ERROR;
            }
            default:
                replyInt(reply, 0);
                return android::NO_ERROR;
        }
    }

    bool isAncsConnected() const {
        return mAncsConnected.load(std::memory_order_acquire);
    }

    void enableRuntimeHelpers(bool enabled) {
        mRuntimeHelpersEnabled.store(enabled, std::memory_order_release);
    }

    std::vector<uint8_t> buildCurrentAncsProto(bool connected) {
        std::string btAddr, bleAddr;
        {
            std::lock_guard<std::mutex> lk(mAncsAddrLock);
            btAddr = mAncsBtAddr;
            bleAddr = mAncsBleAddr;
        }
        return encodeAncsStatusProto(connected, btAddr, bleAddr);
    }

    struct ResolvedIosAddresses {
        std::string ble;
        std::string bt;
        bool writeSecureBle = false;
        bool writeSecureBt = false;
    };

    static ResolvedIosAddresses resolvePrimaryIosAddresses(const std::string& curSecureBle,
                                                           const std::string& curSecureBt,
                                                           const std::string& hintBle,
                                                           const std::string& hintBt,
                                                           const std::string& fallbackGlobalBle,
                                                           const std::string& btConfigIdentity) {
        ResolvedIosAddresses res;
        const std::string cBle = normalizeMacUpper(curSecureBle);
        const std::string cBt = normalizeMacUpper(curSecureBt);
        const std::string hBle = normalizeMacUpper(hintBle);
        const std::string hBt = normalizeMacUpper(hintBt);
        const std::string fBle = normalizeMacUpper(fallbackGlobalBle);
        const std::string cfgId = normalizeMacUpper(btConfigIdentity);

        // Always prefer existing non-empty Settings.Secure primary addresses over incoming
        // rotating BLE RPAs so A.319 HeyDeviceCompanion.saveAncsStatus() TextUtils.equals()
        // continues to match after iPhone RPA rotation.
        res.ble = !cBle.empty() ? cBle : (!hBle.empty() ? hBle : fBle);
        res.bt = !cBt.empty() ? cBt : (!hBt.empty() ? hBt : (!cfgId.empty() ? cfgId : res.ble));
        res.writeSecureBle = cBle.empty() && !res.ble.empty();
        res.writeSecureBt = cBt.empty() && !res.bt.empty();
        return res;
    }

    static bool isGuideStepBlocking(const std::string& stepVal) {
        return stepVal.empty() || (stepVal != "-1" && stepVal != "9" && stepVal != "10");
    }

    // Directly synchronizes BOTH iOS (Settings.Global.ancs_connect) and pre-OOBE/boot-race
    // (Settings.System.link_service_device_connection_state) connection keys so HeySystemUI
    // and HeyLauncher reflect live 0000aa15 OAF/ANCS link state immediately.
    void syncConnectionStateSettings(bool connected) {
        if (!mRuntimeHelpersEnabled.load(std::memory_order_acquire)) {
            return;
        }
        const std::string val = connected ? "1" : "0";
        (void)writeAndroidSetting("global", "ancs_connect", val);
        (void)writeAndroidSetting("system", "link_service_device_connection_state", val);
    }

    // Unlocks post-OOBE watch UX:
    //   1. Sets guide_notify_fw_current_step=10 (finished) if currently unset or stuck in
    //      novice-guide blocking steps (0..8, 11) so NaviKeyCtrl allows single-press upper
    //      button (KEYCODE_F1) inside any app to exit back to the watchface.
    //   2. Restores screen_off_timeout from our 120000ms OOBE keep-awake value back to stock
    //      15000ms (preserving any user-chosen timeout).
    void ensurePostOobeUxUnlocked(const char* reason) {
        if (!mRuntimeHelpersEnabled.load(std::memory_order_acquire)) {
            return;
        }
        std::string curGuide = readAndroidSetting("global", "guide_notify_fw_current_step");
        if (isGuideStepBlocking(curGuide)) {
            if (writeAndroidSetting("global", "guide_notify_fw_current_step", "10")) {
                ALOGI("Post-OOBE UX (%s): unlocked upper-key home (guide_notify_fw_current_step %s -> 10)",
                      reason, curGuide.empty() ? "<unset>" : curGuide.c_str());
            }
        }
        std::string curTimeout = readAndroidSetting("system", "screen_off_timeout");
        if (curTimeout == "120000") {
            if (writeAndroidSetting("system", "screen_off_timeout", "15000")) {
                ALOGI("Post-OOBE UX (%s): restored screen_off_timeout 120000 -> 15000", reason);
            }
        }
    }

    // Populates missing A.319 Settings.Secure primary iOS device address keys
    // (multiple_link_primary_address & primary_device_ios_bt_address) while ALWAYS
    // preferring existing non-empty stored primary addresses for 7216 broadcasts so A.319
    // HeyDeviceCompanion McuDataServiceClient.saveAncsStatus matches cleanly.
    // Must only be called on background worker threads (never on Binder threads).
    void syncPrimaryIosAddressesFromSettings(const std::string& hintBle, const std::string& hintBt) {
        std::string curBle = readAndroidSetting("secure", "multiple_link_primary_address");
        std::string curBt = readAndroidSetting("secure", "primary_device_ios_bt_address");
        std::string fallbackBle = readAndroidSetting("global", "ios_device_mac");
        if (normalizeMacUpper(fallbackBle).empty()) {
            fallbackBle = readAndroidSetting("global", "oobe_mac");
        }
        std::string probeBle = !normalizeMacUpper(curBle).empty() ? normalizeMacUpper(curBle)
                                                                  : normalizeMacUpper(hintBle);
        if (probeBle.empty()) probeBle = normalizeMacUpper(fallbackBle);
        std::string cfgId = !probeBle.empty() ? lookupBtIdentityFromConfig(probeBle) : std::string();

        ResolvedIosAddresses resolved =
            resolvePrimaryIosAddresses(curBle, curBt, hintBle, hintBt, fallbackBle, cfgId);

        if (resolved.writeSecureBle) {
            if (writeAndroidSetting("secure", "multiple_link_primary_address", resolved.ble)) {
                ALOGI("Populated Settings.Secure multiple_link_primary_address=%s", resolved.ble.c_str());
            }
        }
        if (resolved.writeSecureBt) {
            if (writeAndroidSetting("secure", "primary_device_ios_bt_address", resolved.bt)) {
                ALOGI("Populated Settings.Secure primary_device_ios_bt_address=%s", resolved.bt.c_str());
            }
        }

        if (!resolved.ble.empty() || !resolved.bt.empty()) {
            std::lock_guard<std::mutex> lk(mAncsAddrLock);
            if (!resolved.ble.empty()) mAncsBleAddr = resolved.ble;
            if (!resolved.bt.empty()) mAncsBtAddr = resolved.bt;
            else if (!resolved.ble.empty() && mAncsBtAddr.empty()) mAncsBtAddr = resolved.ble;
        }
    }

    void scheduleAncsIdentityResyncAsync(const char* reason, uint32_t delayMs) {
        android::sp<DccStubService> self(this);
        std::string why(reason ? reason : "resync");
        std::thread([self, why, delayMs]() {
            if (delayMs > 0u) {
                std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            }
            if (!self->isAncsConnected()) {
                return;
            }
            std::string bleCopy, btCopy;
            {
                std::lock_guard<std::mutex> lk(self->mAncsAddrLock);
                bleCopy = self->mAncsBleAddr;
                btCopy = self->mAncsBtAddr;
            }
            self->syncPrimaryIosAddressesFromSettings(bleCopy, btCopy);
            if (!self->isAncsConnected()) {
                return;
            }
            self->syncConnectionStateSettings(true);
            std::vector<uint8_t> buf = self->buildCurrentAncsProto(true);
            ALOGI("ANCS 7216 identity re-sync (%s): %zu B", why.c_str(), buf.size());
            self->scheduleDynamicResponseAsync(7215, 7216, std::move(buf), 0);
        }).detach();
    }

    // Updates ANCS state from libbluetooth_shim (@gw_oww251_dcc_events) and broadcasts
    // full 3-field MCU 7216 {status, btAddress, bleAddress} on transitions (or when peer
    // address newly arrives). Dedupes identical state+address notifications.
    void onAncsStateEvent(bool connected,
                          const std::string& bleMac = std::string(),
                          const std::string& btMac = std::string(),
                          bool syncSettings = false) {
        std::string normBle = normalizeMacUpper(bleMac);
        std::string normBt = normalizeMacUpper(btMac);
        if (normBt.empty() && !normBle.empty()) {
            normBt = normBle;
        }
        bool addrChanged = false;
        {
            std::lock_guard<std::mutex> lk(mAncsAddrLock);
            if (!normBle.empty() && mAncsBleAddr != normBle) {
                mAncsBleAddr = normBle;
                addrChanged = true;
            }
            if (!normBt.empty() && mAncsBtAddr != normBt) {
                mAncsBtAddr = normBt;
                addrChanged = true;
            }
        }
        const bool prev = mAncsConnected.exchange(connected, std::memory_order_acq_rel);
        if (prev == connected && !addrChanged) {
            ALOGI("ANCS state unchanged (%d); skipping duplicate 7216 broadcast",
                  connected ? 1 : 0);
            return;
        }
        if (syncSettings && mRuntimeHelpersEnabled.load(std::memory_order_acquire)) {
            if (connected) {
                syncPrimaryIosAddressesFromSettings(normBle, normBt);
            }
            syncConnectionStateSettings(connected);
        }
        std::vector<uint8_t> buf = buildCurrentAncsProto(connected);
        std::string logBt, logBle;
        {
            std::lock_guard<std::mutex> lk(mAncsAddrLock);
            logBt = mAncsBtAddr;
            logBle = mAncsBleAddr;
        }
        ALOGI("ANCS state transition %d -> %d; broadcasting MCU 7216 (%zu B, bt=%s, ble=%s)",
              prev ? 1 : 0, connected ? 1 : 0, buf.size(),
              logBt.empty() ? "<empty>" : logBt.c_str(),
              logBle.empty() ? "<empty>" : logBle.c_str());
        scheduleDynamicResponseAsync(7215, 7216, std::move(buf), 0);
    }

    // ========================================================================
    // SensorHubBridge: real SM-L705F CHUB hardware sensors -> OPPO MCU protocol
    // ========================================================================

    // Processes an incoming hardware sensor reading (also callable directly by --self-test).
    void onHardwareSensorSample(int32_t sensorType, float v0, int32_t accuracy,
                                uint64_t stepCounterVal = 0u, bool allowPowerWake = true) {
        const int64_t nowMs = monotonicMs();
        const uint32_t nowSec = wallClockSec();

        switch (sensorType) {
            case kSensorTypeLowLatencyOffbody: {
                const uint32_t newState = (v0 >= 0.5f) ? 1u : 0u;  // 1=ON-WRIST, 0=OFF-WRIST
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (!mHasOffbody || mOnWristState != newState) {
                        mHasOffbody = true;
                        mOnWristState = newState;
                        changed = true;
                    }
                }
                if (changed) {
                    ALOGI("SensorHubBridge: Offbody -> %s (status=%u); pushing MCU %d",
                          newState ? "ON-WRIST" : "OFF-WRIST", newState, kMcuMsgOwStatusResp);
                    scheduleDynamicResponseAsync(kMcuMsgOwStatusReq, kMcuMsgOwStatusResp,
                                                 encodeSimpleStatusProto(newState), 0);
                }
                break;
            }
            case kSensorTypeWristTiltGesture: {
                bool shouldWake = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (mLiftWristEnabled && (nowMs - mLastLiftWakeMs >= kGestureDebounceMs)) {
                        mLastLiftWakeMs = nowMs;
                        shouldWake = true;
                    }
                }
                if (shouldWake) {
                    ALOGI("SensorHubBridge: wrist_tilt_gesture -> LIFT_WRIST");
                    if (allowPowerWake) {
                        wakeDisplayIfSleeping();
                    }
                    scheduleDynamicResponseAsync(kMcuMsgLiftWristUpdate, kMcuMsgLiftWristUpdate,
                                                 encodeSimpleStatusProto(1u), 0);
                }
                break;
            }
            case kSensorTypeSamsungWristDown: {
                bool shouldDrop = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (mLiftWristEnabled && (nowMs - mLastDropWristMs >= kGestureDebounceMs)) {
                        mLastDropWristMs = nowMs;
                        shouldDrop = true;
                    }
                }
                if (shouldDrop) {
                    ALOGI("SensorHubBridge: wrist_down -> HANG_WRIST (MCU %d status=0)",
                          kMcuMsgLiftWristUpdate);
                    scheduleDynamicResponseAsync(kMcuMsgLiftWristUpdate, kMcuMsgLiftWristUpdate,
                                                 encodeSimpleStatusProto(0u), 0);
                }
                break;
            }
            case kSensorTypeHeartRate: {
                const int32_t bpmInt = static_cast<int32_t>(std::lround(static_cast<double>(v0)));
                const bool noContact = (accuracy == ASENSOR_STATUS_NO_CONTACT);
                const bool validBpm = (!noContact && bpmInt >= 30 && bpmInt <= 240);
                bool pushRealtime = false;
                bool pushStats = false;
                uint32_t rtHr = 0u, rtAcc = 0u, rtState = 2u;
                std::vector<uint8_t> statsProto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (validBpm) {
                        const uint32_t ubpm = static_cast<uint32_t>(bpmInt);
                        mLatestHrBpm = ubpm;
                        mLatestHrTs = nowSec;
                        mLatestHrMonoMs = nowMs;
                        if (mMinHrBpm == 0u || ubpm < mMinHrBpm) {
                            mMinHrBpm = ubpm;
                            mMinHrTs = nowSec;
                        }
                        if (ubpm > mMaxHrBpm) {
                            mMaxHrBpm = ubpm;
                            mMaxHrTs = nowSec;
                        }
                        rtHr = ubpm;
                        rtAcc = (accuracy > 0) ? static_cast<uint32_t>(accuracy) : 3u;
                        rtState = 0u;  // 0 = normal valid HR (MeasureViewModel checks 40..220)
                        if (mHrOneShotPending) {
                            mHrOneShotPending = false;
                            mSensorConfigDirty = true;
                            pushStats = true;
                            statsProto = encodeHrStatsProto(mLatestHrBpm, mLatestHrTs,
                                                            mMinHrBpm, mMinHrTs,
                                                            mMaxHrBpm, mMaxHrTs);
                        }
                    } else if (noContact) {
                        rtHr = 0u;
                        rtAcc = 0u;
                        rtState = 1u;  // 1 = off-wrist / no contact
                    } else {
                        rtHr = 0u;
                        rtAcc = 0u;
                        rtState = 2u;  // 2 = measuring / acquiring
                    }
                    if (mHrMeasureActive) {
                        pushRealtime = true;
                    }
                }
                if (pushRealtime) {
                    scheduleDynamicResponseAsync(kMcuMsgHrSwitchReq, kMcuMsgHrRealtimeResp,
                                                 encodeHeartRateRealtimeProto(rtHr, rtAcc, rtState), 0);
                }
                if (pushStats) {
                    wakeSensorLooper();
                    scheduleDynamicResponseAsync(kMcuMsgHrStatsReq, kMcuMsgHrStatsResp,
                                                 std::move(statsProto), 0);
                }
                break;
            }
            case kSensorTypePressure: {
                if (!(v0 >= 300.0f && v0 <= 1100.0f)) {
                    break;
                }
                const int32_t pHpa = clampPressureHpa(v0);
                const int32_t altM = pressureHpaToAltitudeM(v0);
                bool shouldPush = false;
                bool sendQueryReply = false;
                std::vector<uint8_t> altProto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    AltitudeSample s{altM, pHpa, nowSec, static_cast<uint32_t>(mAltitudeHistory.size())};
                    if (!mHasBaro) {
                        mHasBaro = true;
                        mBaroStartTimeSec = nowSec;
                        mCurAlt = mMaxAlt = mMinAlt = mMaxPres = mMinPres = s;
                        mAltitudeHistory.push_back(s);
                        shouldPush = true;
                        sendQueryReply = mBaroReplyPending;
                        if (mBaroBootProbePending) {
                            mBaroBootProbePending = false;
                            if (!mBaroReplyPending) {
                                mBaroDeadlineMs = 0;
                            }
                            mSensorConfigDirty = true;
                        }
                    } else {
                        const bool changed = (pHpa != mCurAlt.pressureHpa || altM != mCurAlt.altitudeM);
                        mCurAlt = s;
                        if (altM >= mMaxAlt.altitudeM) mMaxAlt = s;
                        if (altM <= mMinAlt.altitudeM) mMinAlt = s;
                        if (pHpa >= mMaxPres.pressureHpa) mMaxPres = s;
                        if (pHpa <= mMinPres.pressureHpa) mMinPres = s;
                        if (mAltitudeHistory.empty() ||
                            (nowSec >= mAltitudeHistory.back().timestampSec + 300u) ||
                            (mAltitudeHistory.size() < 4u && changed)) {
                            s.pointId = static_cast<uint32_t>(mAltitudeHistory.size());
                            mAltitudeHistory.push_back(s);
                            if (mAltitudeHistory.size() > kMaxAltitudeHistory) {
                                mAltitudeHistory.pop_front();
                            }
                        }
                        if ((changed || mBaroReplyPending) &&
                            (nowMs - mLastBaroPushMs >= kBaroPushMinIntervalMs || mBaroReplyPending)) {
                            shouldPush = true;
                            sendQueryReply = mBaroReplyPending;
                        }
                    }
                    if (shouldPush) {
                        mLastBaroPushMs = nowMs;
                        mBaroReplyPending = false;
                        altProto = encodeAltitudePressureProto(mCurAlt, mMaxAlt, mMinAlt,
                                                               mMaxPres, mMinPres,
                                                               mBaroStartTimeSec, mAltitudeHistory);
                    }
                }
                if (shouldPush) {
                    wakeSensorLooper();
                    if (sendQueryReply) {
                        scheduleDynamicResponseAsync(kMcuMsgAltitudeReq, kMcuMsgAltitudeResp,
                                                     altProto, 0);
                    }
                    scheduleDynamicResponseAsync(kMcuMsgAltitudeReq, kMcuMsgAltitudePush,
                                                 std::move(altProto), 0);
                }
                break;
            }
            case kSensorTypeStepCounter: {
                const uint64_t totalSteps = (stepCounterVal > 0u)
                    ? stepCounterVal
                    : ((v0 >= 0.0f) ? static_cast<uint64_t>(v0) : 0u);
                const int32_t today = localCalendarDay();
                bool shouldPush = false;
                std::vector<uint8_t> dailyProto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (!mHasStepBase || mStepBaseDay != today || totalSteps < mStepBaseCount) {
                        mHasStepBase = true;
                        mStepBaseDay = today;
                        mStepBaseCount = totalSteps;
                    }
                    const uint32_t dailySteps = static_cast<uint32_t>(
                        std::min<uint64_t>(totalSteps - mStepBaseCount, 999999ULL));
                    if (dailySteps != mDailySteps) {
                        mDailySteps = dailySteps;
                        if (nowMs - mLastStepPushMs >= kStepPushMinIntervalMs) {
                            mLastStepPushMs = nowMs;
                            shouldPush = true;
                            dailyProto = encodeDailyUiStatsProto(mDailySteps, mLatestLightLux);
                        }
                    }
                }
                if (shouldPush) {
                    scheduleDynamicResponseAsync(kMcuMsgDailyStatsReq, kMcuMsgDailyStatsResp,
                                                 std::move(dailyProto), 0);
                }
                break;
            }
            case kSensorTypeSamsungSkinTemp: {
                // MLX90632 skin temperature sensor reports degrees Celsius in data[0].
                if (!(v0 >= 20.0f && v0 <= 45.0f)) {
                    break;
                }
                const int32_t deltaH = std::max<int32_t>(
                    -150, std::min<int32_t>(150, static_cast<int32_t>(std::lround((v0 - kWristSkinBaselineC) * 100.0))));
                bool pushTemp = false;
                std::vector<uint8_t> tempProto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    mHasSkinTemp = true;
                    mLatestSkinTempTs = nowSec;
                    if (mSkinTempHistory.size() >= 7u) {
                        mSkinTempHistory.erase(mSkinTempHistory.begin());
                    }
                    mSkinTempHistory.push_back(deltaH);
                    if (mTempOneShotPending) {
                        mTempOneShotPending = false;
                        mSensorConfigDirty = true;
                        pushTemp = true;
                        tempProto = encodeTemperatureStatsProto(mLatestSkinTempTs, mSkinTempHistory);
                    }
                }
                if (pushTemp) {
                    wakeSensorLooper();
                    scheduleDynamicResponseAsync(kMcuMsgTempStatsReq, kMcuMsgTempStatsResp,
                                                 std::move(tempProto), 0);
                }
                break;
            }
            case kSensorTypeLight: {
                if (std::isfinite(v0) && v0 >= 0.0f) {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    mLatestLightLux = static_cast<uint32_t>(std::min<float>(v0, 100000.0f));
                }
                break;
            }
            default:
                break;
        }
    }

    // Handles SensorHub/Health/Gesture MCU requests sent via IDeamonService::sendInfo().
    // Returns true if the message was handled by SensorHubBridge.
    bool handleSensorHubRequest(int32_t msgId, const std::vector<uint8_t>& payload) {
        const int64_t nowMs = monotonicMs();
        const uint32_t nowSec = wallClockSec();

        switch (msgId) {
            case kMcuMsgOwSwitchReq: {  // 406 -> 405
                scheduleDynamicResponseAsync(msgId, kMcuMsgOwSwitchResp,
                                             encodeSimpleStatusProto(1u), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgOwStatusReq: {  // 408 -> 407
                uint32_t st = 1u;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    st = mOnWristState;
                }
                scheduleDynamicResponseAsync(msgId, kMcuMsgOwStatusResp,
                                             encodeSimpleStatusProto(st), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgLiftWristSwitchReq: {  // 411 -> 412
                uint64_t reqVal = 0;
                if (!payload.empty() && pbFindVarintField(payload.data(), payload.size(), 1u, &reqVal)) {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (reqVal == 1u) {
                        mLiftWristEnabled = true;
                    } else if (reqVal == 2u || reqVal == 0u) {
                        mLiftWristEnabled = false;
                    }
                    mSensorConfigDirty = true;
                    ALOGI("SensorHubBridge: lift-wrist switch set -> %s (raw=%llu)",
                          mLiftWristEnabled ? "ON" : "OFF",
                          static_cast<unsigned long long>(reqVal));
                }
                uint32_t respCode = 1u;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    respCode = mLiftWristEnabled ? 1u : 2u;  // McuGestureController: 1=ON, 2=OFF
                }
                wakeSensorLooper();
                scheduleDynamicResponseAsync(msgId, kMcuMsgLiftWristSwitchResp,
                                             encodeSimpleStatusProto(respCode), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgHrSwitchReq: {  // 2317 (class 9, msg 13): HeartRate$Switch {1:enable, 2:interval}
                uint64_t enableVal = 0;
                (void)pbFindVarintField(payload.data(), payload.size(), 1u, &enableVal);
                const bool enable = (enableVal != 0u);
                uint32_t cachedBpm = 0u;
                bool hasFreshBpm = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    mHrMeasureActive = enable;
                    mHrMeasureDeadlineMs = enable ? (nowMs + kHrMeasureMaxDurationMs) : 0;
                    mSensorConfigDirty = true;
                    if (enable && mLatestHrBpm >= 40u && mLatestHrBpm <= 220u &&
                        (nowMs - mLatestHrMonoMs) < 10000LL) {
                        cachedBpm = mLatestHrBpm;
                        hasFreshBpm = true;
                    }
                }
                ALOGI("SensorHubBridge: HeartRate realtime measure -> %s", enable ? "START" : "STOP");
                wakeSensorLooper();
                if (enable) {
                    // Emit immediate state=2 ("measuring") or fresh BPM so UI transitions smoothly.
                    auto resp = hasFreshBpm
                        ? encodeHeartRateRealtimeProto(cachedBpm, 3u, 0u)
                        : encodeHeartRateRealtimeProto(0u, 0u, 2u);
                    scheduleDynamicResponseAsync(msgId, kMcuMsgHrRealtimeResp,
                                                 std::move(resp), kDefaultResponseDelayMs);
                }
                return true;
            }
            case kMcuMsgHrStatsReq: {  // 2311 -> 2312
                std::vector<uint8_t> proto;
                bool triggerProbe = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    proto = encodeHrStatsProto(mLatestHrBpm, mLatestHrTs,
                                               mMinHrBpm, mMinHrTs,
                                               mMaxHrBpm, mMaxHrTs);
                    if (mOnWristState == 1u &&
                        (mLatestHrBpm == 0u || (nowMs - mLatestHrMonoMs) > 600000LL)) {
                        mHrOneShotPending = true;
                        mHrOneShotDeadlineMs = nowMs + kHrOneShotTimeoutMs;
                        mSensorConfigDirty = true;
                        triggerProbe = true;
                    }
                }
                if (triggerProbe) wakeSensorLooper();
                scheduleDynamicResponseAsync(msgId, kMcuMsgHrStatsResp,
                                             std::move(proto), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgDailyStatsReq: {  // 1795 -> 1796
                std::vector<uint8_t> proto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    proto = encodeDailyUiStatsProto(mDailySteps, mLatestLightLux);
                }
                scheduleDynamicResponseAsync(msgId, kMcuMsgDailyStatsResp,
                                             std::move(proto), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgAltitudeReq: {  // 15105 -> 15106 (+ arm barometer sampling for live 15109)
                bool hasBaro = false;
                std::vector<uint8_t> proto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    mBaroDeadlineMs = nowMs + kBaroSampleDurationMs;
                    mBaroReplyPending = true;
                    mSensorConfigDirty = true;
                    hasBaro = mHasBaro;
                    if (hasBaro) {
                        proto = encodeAltitudePressureProto(mCurAlt, mMaxAlt, mMinAlt,
                                                            mMaxPres, mMinPres,
                                                            mBaroStartTimeSec, mAltitudeHistory);
                    }
                }
                wakeSensorLooper();
                if (hasBaro) {
                    scheduleDynamicResponseAsync(msgId, kMcuMsgAltitudeResp,
                                                 std::move(proto), kDefaultResponseDelayMs);
                }
                return true;
            }
            case kMcuMsgTempStatsReq: {  // 15877 -> 15878
                std::vector<uint8_t> proto;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    mTempOneShotPending = true;
                    mTempDeadlineMs = nowMs + kTempSampleDurationMs;
                    mSensorConfigDirty = true;
                    if (mHasSkinTemp) {
                        proto = encodeTemperatureStatsProto(mLatestSkinTempTs, mSkinTempHistory);
                    } else {
                        proto = encodeTemperatureStatsProto(nowSec, {});
                    }
                }
                wakeSensorLooper();
                scheduleDynamicResponseAsync(msgId, kMcuMsgTempStatsResp,
                                             std::move(proto), kDefaultResponseDelayMs);
                return true;
            }
            case kMcuMsgCombinedStatsReq: {  // 7943 -> 7944 (A.319 CombinedStatsFetcher)
                std::vector<uint8_t> dailyProto, hrProto, tempProto;
                bool wake = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    dailyProto = encodeDailyUiStatsProto(mDailySteps, mLatestLightLux);
                    if (mLatestHrBpm > 0u) {
                        hrProto = encodeHrStatsProto(mLatestHrBpm, mLatestHrTs,
                                                     mMinHrBpm, mMinHrTs,
                                                     mMaxHrBpm, mMaxHrTs);
                    } else if (mOnWristState == 1u) {
                        mHrOneShotPending = true;
                        mHrOneShotDeadlineMs = nowMs + kHrOneShotTimeoutMs;
                        mSensorConfigDirty = true;
                        wake = true;
                    }
                    if (mHasSkinTemp) {
                        tempProto = encodeTemperatureStatsProto(mLatestSkinTempTs, mSkinTempHistory);
                    }
                }
                if (wake) wakeSensorLooper();
                scheduleDynamicResponseAsync(msgId, kMcuMsgCombinedStatsResp,
                                             encodeCombinedStatsProto(dailyProto, hrProto, tempProto),
                                             kDefaultResponseDelayMs);
                return true;
            }
            default:
                return false;
        }
    }

    void startSensorHubBridge() {
        android::sp<DccStubService> self(this);
        std::thread([self]() { self->sensorHubWorkerLoop(); }).detach();
    }

    void startEventListener(const char* sockName = kDccEventsSocketName) {
        android::sp<DccStubService> self(this);
        std::string name(sockName ? sockName : kDccEventsSocketName);
        std::thread([self, name]() {
            int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            if (fd < 0) {
                ALOGE("DCC event listener socket() failed errno=%d", errno);
                return;
            }
            sockaddr_un addr;
            std::memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            addr.sun_path[0] = '\0';
            if (name.empty() || name.size() >= sizeof(addr.sun_path) - 1) {
                close(fd);
                return;
            }
            std::memcpy(addr.sun_path + 1, name.data(), name.size());
            const socklen_t addrLen =
                static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
            bool bound = false;
            for (int attempt = 0; attempt < 5; ++attempt) {
                if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), addrLen) == 0) {
                    bound = true;
                    break;
                }
                const int err = errno;
                ALOGW("DCC event listener bind(@%s) attempt %d failed errno=%d",
                      name.c_str(), attempt + 1, err);
                if (err != EADDRINUSE) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (!bound) {
                close(fd);
                return;
            }
            ALOGI("Started DCC event listener on @%s (fd=%d)", name.c_str(), fd);
            uint8_t buf[64];
            for (;;) {
                ssize_t n = recv(fd, buf, sizeof(buf), 0);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    ALOGW("DCC event listener recv() error errno=%d", errno);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    continue;
                }
                uint8_t evType = 0, evVal = 0;
                std::string bleMac, btMac;
                if (!parseDccEventPacket(buf, static_cast<size_t>(n), &evType, &evVal,
                                         &bleMac, &btMac)) {
                    ALOGW("DCC event listener ignored malformed datagram (n=%zd)", n);
                    continue;
                }
                if (evType == kDccEventTypeAncs) {
                    self->onAncsStateEvent(evVal != 0u, bleMac, btMac, true);
                }
            }
        }).detach();
    }

    // Native A.319 OOBE completion watchdog (preserves stock platform-signed HeySetupWizard.apk!).
    // On A.319, ContinueAndSetSyncActivity.j() writes Settings.Global.device_provisioned=1 after
    // real pairing + sync succeeds (action25), then waits for settings_success.mp4 onCompletion()
    // before invoking d() -> k() + h() + La1/n.e(cr, false). When c2.android.avc.decoder stalls
    // on SM-L705F, onCompletion() never fires and OOBE stays stuck forever (device_provisioned=1,
    // user_setup_complete=0). If that exact post-sync state persists for >= 3s, emit native
    // wear:oobe cmd=10 CapabilitySync and execute the exact native k()+h()+La1/n.e(cr, false)
    // transition (setup_wizard_skip_state=0), then launch HeyLauncher and re-sync ANCS 7216.
    void startOobeCompletionWatchdog() {
        android::sp<DccStubService> self(this);
        std::thread([self]() {
            ALOGI("Started A.319 OOBE completion watchdog");
            auto syncLiveOafIfConnected = [&]() {
                if (self->isAncsConnected()) {
                    self->scheduleAncsIdentityResyncAsync("PostOobeSync", 500u);
                    return;
                }
                // If HeyAccessory already established OAF before dccservice_stub bound
                // @gw_oww251_dcc_events, device_accessory_link_status contains "<MAC>_1".
                std::string linkStatus = readAndroidSetting("secure", "device_accessory_link_status");
                if (linkStatus.find("_1") != std::string::npos) {
                    ALOGI("OOBE watchdog: live OAF link detected (%s); converging ANCS + connection settings",
                          linkStatus.c_str());
                    self->syncPrimaryIosAddressesFromSettings(std::string(), std::string());
                    self->syncConnectionStateSettings(true);
                    std::vector<uint8_t> buf = self->buildCurrentAncsProto(true);
                    self->scheduleDynamicResponseAsync(7215, 7216, std::move(buf), 0);
                }
            };

            int stuckSeconds = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                std::string setupComplete = readAndroidSetting("secure", "user_setup_complete");
                if (setupComplete == "1") {
                    self->ensurePostOobeUxUnlocked("boot");
                    syncLiveOafIfConnected();
                    // Re-check briefly while HeyLauncher finishes cold start in case OobeService
                    // writes a blocking novice-guide step (0..8) right after boot.
                    for (int delaySec : {5, 10, 15}) {
                        std::this_thread::sleep_for(std::chrono::seconds(delaySec));
                        self->ensurePostOobeUxUnlocked("post-boot");
                    }
                    syncLiveOafIfConnected();
                    ALOGI("OOBE watchdog: user_setup_complete=1; post-boot UX checks done");
                    return;
                }
                std::string devProv = readAndroidSetting("global", "device_provisioned");
                if (devProv == "1") {
                    stuckSeconds++;
                    if (stuckSeconds == 1) {
                        ALOGI("OOBE watchdog: device_provisioned=1 while user_setup_complete=%s; awaiting native onCompletion",
                              setupComplete.empty() ? "0" : setupComplete.c_str());
                    }
                    if (stuckSeconds >= 3) {
                        ALOGI("OOBE watchdog: ContinueAndSetSyncActivity stalled %ds after device_provisioned=1; executing native k()+h() completion",
                              stuckSeconds);
                        // 1. Send native wear:oobe cmd=10 (CapabilitySync WHAT_FROM_ACTIVITY_SYNC_END)
                        //    to iPhone over live 0000aa15 OAF session if open.
                        (void)forwardDmPayloadToOafBridge(0, 10u,
                                                          kOobeFinishCapSyncProto,
                                                          sizeof(kOobeFinishCapSyncProto),
                                                          nullptr,
                                                          kOafBridgeChanOobe);

                        // 2. Exact native ContinueAndSetSyncActivity.k() + h() + La1/n.e(cr, false):
                        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
                        (void)writeAndroidSetting("global", "user_setup_click", "1");
                        (void)writeAndroidSetting("global", "oobe_complete_time", std::to_string(nowMs));
                        (void)writeAndroidSetting("secure", "user_setup_complete", "1");
                        (void)writeAndroidSetting("secure", "tv_user_setup_complete", "1");
                        (void)writeAndroidSetting("secure", "setup_wizard_skip_state", "0");
                        self->ensurePostOobeUxUnlocked("oobe-exit");

                        // 3. Disable SplashActivity + OOBE app (matching h() setComponentEnabledSetting
                        //    + setApplicationEnabledSetting) and launch HeyLauncher with extra_show_watch=true.
                        (void)runToolCapture({"/system/bin/pm", "disable",
                                              "com.heytap.wearable.oobe/com.heytap.wearable.oobe.activity.SplashActivity"});
                        (void)runToolCapture({"/system/bin/pm", "disable", "com.heytap.wearable.oobe"});
                        (void)runToolCapture({"/system/bin/am", "start",
                                              "-n", "com.heytap.wearable.launcher/com.heytap.wearable.launcher.Launcher",
                                              "-f", "0x10000000",
                                              "--ez", "extra_show_watch", "true"});
                        ALOGI("OOBE watchdog: completed native exit to HeyLauncher (oobe_complete_time=%lld)",
                              static_cast<long long>(nowMs));

                        // 4. Re-sync primary iOS addresses + 3-field MCU 7216 + connection settings
                        //    and keep upper-key home unlocked after HeyLauncher's first launch.
                        syncLiveOafIfConnected();
                        for (int delaySec : {4, 6}) {
                            std::this_thread::sleep_for(std::chrono::seconds(delaySec));
                            self->ensurePostOobeUxUnlocked("oobe-post-launcher");
                        }
                        syncLiveOafIfConnected();
                        return;
                    }
                } else {
                    stuckSeconds = 0;
                }
            }
        }).detach();
    }

    ~DccStubService() override {
        {
            std::lock_guard<std::mutex> lock(mRingLock);
            for (int& fd : mPeerRing) {
                if (fd >= 0) {
                    close(fd);
                    fd = -1;
                }
            }
        }
        int wfd = mWakeEventFd.exchange(-1, std::memory_order_acq_rel);
        if (wfd >= 0) {
            close(wfd);
        }
    }

private:
    class ListenerDeathRecipient final : public android::IBinder::DeathRecipient {
    public:
        explicit ListenerDeathRecipient(const android::wp<DccStubService>& owner)
            : mOwner(owner) {}

        void binderDied(const android::wp<android::IBinder>& who) override {
            android::sp<DccStubService> owner = mOwner.promote();
            android::sp<android::IBinder> dead = who.promote();
            if (owner && dead) {
                owner->removeListener(dead, "binderDied");
            }
        }

    private:
        android::wp<DccStubService> mOwner;
    };

    static void replyInt(android::Parcel* reply, int32_t value) {
        if (reply) {
            reply->writeNoException();
            reply->writeInt32(value);
        }
    }

    void wakeSensorLooper() {
        const int fd = mWakeEventFd.load(std::memory_order_acquire);
        if (fd >= 0) {
            const uint64_t one = 1u;
            (void)write(fd, &one, sizeof(one));
        }
    }

    void wakeDisplayIfSleeping() {
        android::sp<android::IServiceManager> sm = android::defaultServiceManager();
        if (!sm) return;
        android::sp<android::IBinder> pwr = sm->checkService(android::String16("power"));
        if (!pwr) return;

        // Check IPowerManager::isInteractive() (tx 16) first so we never spam wakeUp when awake.
        {
            android::Parcel req, rep;
            req.writeInterfaceToken(android::String16(kPowerManagerDesc));
            if (pwr->transact(kPowerTxIsInteractive, req, &rep, 0) == android::OK) {
                if (rep.readExceptionCode() == 0) {
                    int32_t interactive = 0;
                    if (rep.readInt32(&interactive) == android::OK && interactive != 0) {
                        return;
                    }
                }
            }
        }
        // Call IPowerManager::wakeUp(uptimeMillis, WAKE_REASON_GESTURE, "oww251:wrist_tilt", "android") (tx 12).
        android::Parcel req, rep;
        req.writeInterfaceToken(android::String16(kPowerManagerDesc));
        req.writeInt64(monotonicMs());
        req.writeInt32(kWakeReasonGesture);
        req.writeString16(android::String16("oww251:wrist_tilt"));
        req.writeString16(android::String16("android"));
        android::status_t st = pwr->transact(kPowerTxWakeUp, req, &rep, 0);
        if (st != android::OK) {
            ALOGW("SensorHubBridge: IPowerManager.wakeUp failed: %d", st);
        } else {
            ALOGI("SensorHubBridge: woke display via IPowerManager.wakeUp (wrist_tilt_gesture)");
        }
    }

    void sensorHubWorkerLoop() {
        const int wakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakeFd < 0) {
            ALOGW("SensorHubBridge: eventfd() failed errno=%d (falling back to 1s poll cadence)", errno);
        } else {
            mWakeEventFd.store(wakeFd, std::memory_order_release);
        }

        for (;;) {
            // Wait until system_server's SensorService has initialized SM-L705F sensors.
            android::SensorManager& mgr =
                android::SensorManager::getInstanceForPackage(android::String16("android"));
            android::Sensor const* const* list = nullptr;
            ssize_t count = 0;
            while (count <= 0) {
                count = mgr.getSensorList(&list);
                if (count <= 0) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
            }

            const android::Sensor* sOffbody = nullptr;
            const android::Sensor* sWristTilt = nullptr;
            const android::Sensor* sWristDown = nullptr;
            const android::Sensor* sStepCounter = nullptr;
            const android::Sensor* sHeartRate = nullptr;
            const android::Sensor* sBaro = nullptr;
            const android::Sensor* sSkinTemp = nullptr;

            for (ssize_t i = 0; i < count; ++i) {
                const android::Sensor* s = list[i];
                if (!s) continue;
                const int32_t t = s->getType();
                const bool wake = s->isWakeUpSensor();
                switch (t) {
                    case kSensorTypeLowLatencyOffbody:
                        if (!sOffbody || wake) sOffbody = s;
                        break;
                    case kSensorTypeWristTiltGesture:
                        if (!sWristTilt || wake) sWristTilt = s;
                        break;
                    case kSensorTypeSamsungWristDown:
                        if (!sWristDown) sWristDown = s;
                        break;
                    case kSensorTypeStepCounter:
                        if (!sStepCounter || !wake) sStepCounter = s;
                        break;
                    case kSensorTypeHeartRate:
                        // Prefer non-wakeup Samsung HR None Wakeup Sensor (0x50) for realtime streaming.
                        if (!sHeartRate || !wake) sHeartRate = s;
                        break;
                    case kSensorTypePressure:
                        if (!sBaro || !wake) sBaro = s;
                        break;
                    case kSensorTypeSamsungSkinTemp:
                        if (!sSkinTemp) sSkinTemp = s;
                        break;
                    default:
                        break;
                }
            }

            ALOGI("SensorHubBridge: bound SM-L705F sensors (total=%zd): offbody=%s tilt=%s down=%s step=%s hr=%s baro=%s temp=%s",
                  count,
                  sOffbody ? sOffbody->getName().c_str() : "NONE",
                  sWristTilt ? sWristTilt->getName().c_str() : "NONE",
                  sWristDown ? sWristDown->getName().c_str() : "NONE",
                  sStepCounter ? sStepCounter->getName().c_str() : "NONE",
                  sHeartRate ? sHeartRate->getName().c_str() : "NONE",
                  sBaro ? sBaro->getName().c_str() : "NONE",
                  sSkinTemp ? sSkinTemp->getName().c_str() : "NONE");

            android::sp<android::SensorEventQueue> queue = mgr.createEventQueue(android::String8("android"), 0);
            if (!queue) {
                ALOGW("SensorHubBridge: createEventQueue failed; retrying in 2s");
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }
            const int qfd = queue->getFd();
            if (qfd < 0) {
                ALOGW("SensorHubBridge: invalid SensorEventQueue fd=%d; retrying in 2s", qfd);
                std::this_thread::sleep_for(std::chrono::seconds(2));
                continue;
            }

            // Enable ultra-low-power always-on CHUB sensors immediately.
            if (sOffbody) {
                android::status_t rc = queue->enableSensor(sOffbody);
                ALOGI("SensorHubBridge: enable(Offbody) rc=%d", rc);
            }
            if (sStepCounter) {
                android::status_t rc = queue->enableSensor(sStepCounter);
                ALOGI("SensorHubBridge: enable(StepCounter) rc=%d", rc);
            }

            bool enWristGestures = false;
            bool enHr = false;
            bool enBaro = false;
            bool enTemp = false;

            // Schedule a brief initial barometer probe (5 s) so Altitude/Pressure has real data at boot.
            {
                std::lock_guard<std::mutex> lk(mSensorLock);
                mBaroBootProbePending = true;
                mBaroDeadlineMs = monotonicMs() + 5000LL;
                mSensorConfigDirty = true;
            }

            ASensorEvent evBuf[32];
            for (;;) {
                const int64_t nowMs = monotonicMs();
                bool wantGestures = false;
                bool wantHr = false;
                bool wantBaro = false;
                bool wantTemp = false;
                {
                    std::lock_guard<std::mutex> lk(mSensorLock);
                    if (mHrMeasureActive && mHrMeasureDeadlineMs > 0 && nowMs >= mHrMeasureDeadlineMs) {
                        mHrMeasureActive = false;
                        mHrMeasureDeadlineMs = 0;
                        ALOGI("SensorHubBridge: HR realtime safety timeout expired; disabling HR sensor");
                    }
                    if (mHrOneShotPending && nowMs >= mHrOneShotDeadlineMs) {
                        mHrOneShotPending = false;
                    }
                    if (mBaroBootProbePending && nowMs >= mBaroDeadlineMs) {
                        mBaroBootProbePending = false;
                    }
                    if (mTempOneShotPending && nowMs >= mTempDeadlineMs) {
                        mTempOneShotPending = false;
                    }
                    wantGestures = mLiftWristEnabled;
                    wantHr = mHrMeasureActive || mHrOneShotPending;
                    wantBaro = (nowMs < mBaroDeadlineMs);
                    wantTemp = (nowMs < mTempDeadlineMs) && mTempOneShotPending;
                    mSensorConfigDirty = false;
                }

                if (wantGestures != enWristGestures) {
                    if (wantGestures) {
                        if (sWristTilt) (void)queue->enableSensor(sWristTilt);
                        if (sWristDown) (void)queue->enableSensor(sWristDown);
                    } else {
                        if (sWristTilt) (void)queue->disableSensor(sWristTilt);
                        if (sWristDown) (void)queue->disableSensor(sWristDown);
                    }
                    enWristGestures = wantGestures;
                    ALOGI("SensorHubBridge: wrist gestures (tilt+down) -> %s", enWristGestures ? "ON" : "OFF");
                }
                if (sHeartRate && wantHr != enHr) {
                    android::status_t rc = wantHr ? queue->enableSensor(sHeartRate)
                                                  : queue->disableSensor(sHeartRate);
                    enHr = wantHr;
                    ALOGI("SensorHubBridge: HeartRate hardware -> %s (rc=%d)", enHr ? "ON" : "OFF", rc);
                }
                if (sBaro && wantBaro != enBaro) {
                    android::status_t rc = wantBaro ? queue->enableSensor(sBaro)
                                                    : queue->disableSensor(sBaro);
                    if (wantBaro && rc == android::OK) {
                        (void)queue->setEventRate(sBaro, 500000000LL /* 500ms = 2 Hz in ns */);
                    }
                    enBaro = wantBaro;
                    ALOGI("SensorHubBridge: Barometer hardware -> %s (rc=%d)", enBaro ? "ON" : "OFF", rc);
                }
                if (sSkinTemp && wantTemp != enTemp) {
                    android::status_t rc = wantTemp ? queue->enableSensor(sSkinTemp)
                                                    : queue->disableSensor(sSkinTemp);
                    enTemp = wantTemp;
                    ALOGI("SensorHubBridge: SkinTemp hardware -> %s (rc=%d)", enTemp ? "ON" : "OFF", rc);
                }

                // Poll 1s when any on-demand sensor has a deadline, else 5s idle.
                const int pollTimeoutMs = (enHr || enBaro || enTemp) ? 1000 : 5000;
                struct pollfd pfds[2];
                pfds[0].fd = qfd;
                pfds[0].events = POLLIN;
                pfds[0].revents = 0;
                pfds[1].fd = wakeFd;
                pfds[1].events = POLLIN;
                pfds[1].revents = 0;
                int prc = poll(pfds, (wakeFd >= 0) ? 2 : 1, pollTimeoutMs);
                if (prc < 0) {
                    if (errno == EINTR) continue;
                    ALOGW("SensorHubBridge: poll() error errno=%d; reconnecting", errno);
                    break;
                }
                if (wakeFd >= 0 && (pfds[1].revents & POLLIN)) {
                    uint64_t drain = 0;
                    while (read(wakeFd, &drain, sizeof(drain)) > 0) {}
                }
                if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    ALOGW("SensorHubBridge: SensorEventQueue fd hangup/err (0x%x); reconnecting",
                          static_cast<unsigned>(pfds[0].revents));
                    break;
                }
                if (pfds[0].revents & POLLIN) {
                    bool needReconnect = false;
                    for (;;) {
                        ssize_t n = queue->read(evBuf, sizeof(evBuf) / sizeof(evBuf[0]));
                        if (n <= 0) {
                            if (n == -EAGAIN || n == -EINTR || n == 0) break;
                            ALOGW("SensorHubBridge: queue->read error=%zd; reconnecting", n);
                            needReconnect = true;
                            break;
                        }
                        // Acknowledge any wake-up sensor events (Offbody / wrist_tilt_gesture)
                        // so SensorService releases SensorService_wakelock immediately.
                        queue->sendAck(evBuf, static_cast<int>(n));
                        for (ssize_t i = 0; i < n; ++i) {
                            const ASensorEvent& ev = evBuf[i];
                            if (ev.type == kSensorTypeStepCounter) {
                                onHardwareSensorSample(ev.type, static_cast<float>(ev.u64.step_counter),
                                                       0, ev.u64.step_counter);
                            } else if (ev.type == kSensorTypeHeartRate) {
                                onHardwareSensorSample(ev.type, ev.heart_rate.bpm,
                                                       static_cast<int32_t>(ev.heart_rate.status));
                            } else if (ev.type == kSensorTypePressure) {
                                onHardwareSensorSample(ev.type, ev.pressure, 3);
                            } else {
                                onHardwareSensorSample(ev.type, ev.data[0], 3);
                            }
                        }
                    }
                    if (needReconnect) break;
                }
            }

            queue.clear();
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
    }

    void scheduleResponseAsync(int32_t reqMsgId, int32_t respMsgId,
                               const uint8_t* payload, size_t payloadLen, uint32_t delayMs) {
        std::vector<uint8_t> buf;
        if (payload && payloadLen > 0u) {
            buf.assign(payload, payload + payloadLen);
        }
        scheduleDynamicResponseAsync(reqMsgId, respMsgId, std::move(buf), delayMs);
    }

    void scheduleDynamicResponseAsync(int32_t reqMsgId, int32_t respMsgId,
                                      std::vector<uint8_t> payload, uint32_t delayMs) {
        {
            std::lock_guard<std::mutex> lock(mDispatchLock);
            ++mPendingDispatches;
        }
        android::sp<DccStubService> self(this);
        std::thread([self, reqMsgId, respMsgId, data = std::move(payload), delayMs]() {
            if (delayMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
            }
            self->deliverDynamicResponse(reqMsgId, respMsgId, data);
            {
                std::lock_guard<std::mutex> lock(self->mDispatchLock);
                --self->mPendingDispatches;
            }
            self->mDispatchCv.notify_all();
        }).detach();
    }

    void deliverDynamicResponse(int32_t reqMsgId, int32_t respMsgId,
                                const std::vector<uint8_t>& payload) {
        std::vector<android::sp<android::IBinder>> targets;
        {
            std::lock_guard<std::mutex> lock(mListenerLock);
            targets = mListeners;
        }
        if (targets.empty()) {
            ALOGW("No MCU listeners registered for response %d -> %d", reqMsgId, respMsgId);
            return;
        }
        android::Parcel notifyData;
        buildNotifyParcel(&notifyData, respMsgId,
                          payload.empty() ? nullptr : payload.data(), payload.size());
        size_t delivered = 0;
        for (const auto& listener : targets) {
            if (!listener) continue;
            android::Parcel unusedReply;
            android::status_t st = listener->transact(
                1, notifyData, &unusedReply, android::IBinder::FLAG_ONEWAY);
            if (st == android::DEAD_OBJECT) {
                removeListener(listener, "DEAD_OBJECT");
            } else if (st != android::OK) {
                ALOGW("MCU response %d -> %d transact to %p failed: %d",
                      reqMsgId, respMsgId, listener.get(), st);
            } else {
                ++delivered;
            }
        }
        ALOGI("Delivered async MCU response %d -> %d (%zu B) to %zu/%zu listener(s)",
              reqMsgId, respMsgId, payload.size(), delivered, targets.size());
    }

    std::mutex mRingLock;
    int mPeerRing[16] = {
        -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1,
    };
    unsigned mPeerIdx = 0;

    std::mutex mListenerLock;
    std::vector<android::sp<android::IBinder>> mListeners;
    android::sp<ListenerDeathRecipient> mDeathRecipient;

    std::atomic<uint32_t> mSendSeq{0};
    std::atomic<bool> mAncsConnected{false};
    std::atomic<bool> mRuntimeHelpersEnabled{false};
    std::mutex mAncsAddrLock;
    std::string mAncsBleAddr;
    std::string mAncsBtAddr;
    std::mutex mDispatchLock;
    std::condition_variable mDispatchCv;
    size_t mPendingDispatches = 0;

    // SensorHubBridge state
    std::atomic<int> mWakeEventFd{-1};
    std::atomic<uint32_t> mSleepSyncCnt{0};

    std::mutex mSensorLock;
    bool mSensorConfigDirty = false;
    bool mHasOffbody = false;
    uint32_t mOnWristState = 1u;  // Default ON-WRIST until Offbody sensor reports actual state
    bool mLiftWristEnabled = true;
    int64_t mLastLiftWakeMs = 0;
    int64_t mLastDropWristMs = 0;

    bool mHrMeasureActive = false;
    int64_t mHrMeasureDeadlineMs = 0;
    bool mHrOneShotPending = false;
    int64_t mHrOneShotDeadlineMs = 0;
    uint32_t mLatestHrBpm = 0u;
    uint32_t mLatestHrTs = 0u;
    int64_t mLatestHrMonoMs = 0;
    uint32_t mMinHrBpm = 0u;
    uint32_t mMinHrTs = 0u;
    uint32_t mMaxHrBpm = 0u;
    uint32_t mMaxHrTs = 0u;

    bool mHasBaro = false;
    bool mBaroBootProbePending = false;
    bool mBaroReplyPending = false;
    int64_t mBaroDeadlineMs = 0;
    int64_t mLastBaroPushMs = 0;
    uint32_t mBaroStartTimeSec = 0u;
    AltitudeSample mCurAlt{};
    AltitudeSample mMaxAlt{};
    AltitudeSample mMinAlt{};
    AltitudeSample mMaxPres{};
    AltitudeSample mMinPres{};
    std::deque<AltitudeSample> mAltitudeHistory;

    bool mHasStepBase = false;
    int32_t mStepBaseDay = 0;
    uint64_t mStepBaseCount = 0u;
    uint32_t mDailySteps = 0u;
    int64_t mLastStepPushMs = 0;
    uint32_t mLatestLightLux = 0u;

    bool mHasSkinTemp = false;
    bool mTempOneShotPending = false;
    int64_t mTempDeadlineMs = 0;
    uint32_t mLatestSkinTempTs = 0u;
    std::vector<int32_t> mSkinTempHistory;
};

android::status_t DataEventConnectionStub::onTransact(uint32_t code,
                                                      const android::Parcel& data,
                                                      android::Parcel* reply,
                                                      uint32_t flags) {
    (void)flags;
    if (code == INTERFACE_TRANSACTION) {
        if (reply) reply->writeString16(android::String16(kDataEventConnDesc));
        return android::NO_ERROR;
    }
    switch (code) {
        case 1: /* addRemoveMsgType(int, int) -> int */
            if (reply) {
                reply->writeNoException();
                reply->writeInt32(0);
            }
            return android::NO_ERROR;
        case 2: /* destroy() -> void */
            if (reply) {
                reply->writeNoException();
            }
            return android::NO_ERROR;
        case 3: { /* registDataChangedListener(cb) -> int */
            if (data.enforceInterface(android::String16(kDataEventConnDesc))) {
                android::sp<android::IBinder> cb = data.readStrongBinder();
                android::sp<DccStubService> parent = mParent.promote();
                if (parent && cb) {
                    parent->addListener(cb, -1);
                }
            }
            if (reply) {
                reply->writeNoException();
                reply->writeInt32(0);
            }
            return android::NO_ERROR;
        }
        default:
            if (reply) {
                reply->writeNoException();
                reply->writeInt32(0);
            }
            return android::NO_ERROR;
    }
}

// Mirrors android.app.wear.McuData.readFromParcel + intToBytes in --self-test.
bool decodeMcuDataFromParcel(const android::Parcel& p, std::vector<uint8_t>* outBytes) {
    int32_t nonNull = 0;
    if (p.readInt32(&nonNull) != android::OK) return false;
    outBytes->clear();
    if (nonNull == 0) return true;
    int32_t len = 0;
    if (p.readInt32(&len) != android::OK || len < 0 || len > kMaxPayloadBytes) return false;
    if (len == 0) return true;
    const int32_t rem = len % 4;
    const int32_t words = (len / 4) + (rem > 0 ? 1 : 0);
    outBytes->reserve(static_cast<size_t>(len));
    for (int32_t w = 0; w < words; ++w) {
        int32_t val = 0;
        if (p.readInt32(&val) != android::OK) return false;
        const uint32_t u = static_cast<uint32_t>(val);
        // Exact McuData.intToBytes(val): b[3-i] = (val >>> (24 - i*8)) => little-endian bytes.
        const uint8_t b[4] = {
            static_cast<uint8_t>(u & 0xFFu),
            static_cast<uint8_t>((u >> 8) & 0xFFu),
            static_cast<uint8_t>((u >> 16) & 0xFFu),
            static_cast<uint8_t>((u >> 24) & 0xFFu),
        };
        const int32_t take = (w == words - 1 && rem > 0) ? rem : 4;
        for (int32_t i = 0; i < take; ++i) {
            outBytes->push_back(b[i]);
        }
    }
    return true;
}

class FakeDataChangeListener final : public android::BBinder {
public:
    struct Event {
        uint32_t code = 0;
        uint32_t flags = 0;
        bool ifaceOk = false;
        int32_t msgType = -1;
        std::vector<uint8_t> bytes;
    };

    android::status_t onTransact(uint32_t code,
                                 const android::Parcel& data,
                                 android::Parcel* reply,
                                 uint32_t flags) override {
        (void)reply;
        Event ev;
        ev.code = code;
        ev.flags = flags;
        data.setDataPosition(0);
        ev.ifaceOk = data.enforceInterface(android::String16(kSensorDataListenerDesc));
        if (ev.ifaceOk && data.readInt32(&ev.msgType) == android::OK) {
            (void)decodeMcuDataFromParcel(data, &ev.bytes);
        }
        {
            std::lock_guard<std::mutex> lock(mLock);
            mEvents.push_back(ev);
        }
        mCv.notify_all();
        return android::NO_ERROR;
    }

    bool waitForCount(size_t want, uint32_t timeoutMs) {
        std::unique_lock<std::mutex> lock(mLock);
        return mCv.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this, want]() { return mEvents.size() >= want; });
    }

    std::vector<Event> snapshot() {
        std::lock_guard<std::mutex> lock(mLock);
        return mEvents;
    }

private:
    std::mutex mLock;
    std::condition_variable mCv;
    std::vector<Event> mEvents;
};

int runSelfTest() {
    android::sp<DccStubService> svc = new DccStubService();
    android::sp<DataEventConnectionStub> conn = new DataEventConnectionStub(svc);
    android::sp<FakeDataChangeListener> listener = new FakeDataChangeListener();

    // 1. Verify parcel round-trip for empty and odd-length payloads via McuData.intToBytes rules.
    {
        android::Parcel emptyP;
        buildNotifyParcel(&emptyP, 999, nullptr, 0);
        emptyP.setDataPosition(0);
        int32_t msg = -1;
        std::vector<uint8_t> decoded;
        if (!emptyP.enforceInterface(android::String16(kSensorDataListenerDesc)) ||
            emptyP.readInt32(&msg) != android::OK || msg != 999 ||
            !decodeMcuDataFromParcel(emptyP, &decoded) || !decoded.empty()) {
            std::fprintf(stderr, "[FAIL] empty notify parcel round-trip failed\n");
            return 1;
        }

        const uint8_t sampleOdd[5] = {0x11, 0x22, 0x33, 0x44, 0x55};
        android::Parcel oddP;
        buildNotifyParcel(&oddP, 1234, sampleOdd, sizeof(sampleOdd));
        oddP.setDataPosition(0);
        if (!oddP.enforceInterface(android::String16(kSensorDataListenerDesc)) ||
            oddP.readInt32(&msg) != android::OK || msg != 1234 ||
            !decodeMcuDataFromParcel(oddP, &decoded) ||
            decoded.size() != sizeof(sampleOdd) ||
            std::memcmp(decoded.data(), sampleOdd, sizeof(sampleOdd)) != 0) {
            std::fprintf(stderr, "[FAIL] odd-length notify parcel round-trip failed\n");
            return 1;
        }
    }

    auto callSendInfo = [&](int32_t msgId, const uint8_t* bytes, int32_t len, bool rawBadLen = false) -> bool {
        android::Parcel req, rep;
        req.writeInterfaceToken(android::String16(kDeamonServiceDesc));
        req.writeInt32(msgId);
        req.writeInt32(1);
        if (rawBadLen) {
            req.writeInt32(len);
        } else {
            static const uint8_t kEmptyByte = 0;
            req.writeByteArray(static_cast<size_t>(len), bytes ? bytes : &kEmptyByte);
        }
        req.setDataPosition(0);
        if (svc->onTransact(1, req, &rep, 0) != android::NO_ERROR) return false;
        rep.setDataPosition(0);
        int32_t rc = -1;
        return rep.readExceptionCode() == 0 && rep.readInt32(&rc) == android::OK && rc == 0;
    };

    // 2. Register listener twice (tx 2 handler) to verify deduplication.
    svc->addListener(listener, 100);
    svc->addListener(listener, 100);
    {
        android::Parcel req, rep;
        req.writeInterfaceToken(android::String16(kDeamonServiceDesc));
        req.writeInt32(100);
        req.setDataPosition(0);
        if (svc->onTransact(2, req, &rep, 0) != android::NO_ERROR) {
            std::fprintf(stderr, "[FAIL] tx 2 onTransact failed\n");
            return 1;
        }
        rep.setDataPosition(0);
        int32_t rc = -1;
        if (rep.readExceptionCode() != 0 || rep.readInt32(&rc) != android::OK || rc != 0) {
            std::fprintf(stderr, "[FAIL] tx 2 reply mismatch\n");
            return 1;
        }
        android::Parcel creq, crep;
        creq.writeInterfaceToken(android::String16(kDataEventConnDesc));
        creq.setDataPosition(0);
        if (conn->onTransact(3, creq, &crep, 0) != android::NO_ERROR) {
            std::fprintf(stderr, "[FAIL] conn tx 3 onTransact failed\n");
            return 1;
        }
    }

    // 3. Send KSC SaveRequest (389) and assert async FLAG_ONEWAY SaveResponse (390, {0x08, 0x01}).
    const uint8_t fakeSaveReq[6] = {0x0A, 0x00, 0x12, 0x00, 0x1A, 0x00};
    if (!callSendInfo(389, fakeSaveReq, static_cast<int32_t>(sizeof(fakeSaveReq)))) {
        std::fprintf(stderr, "[FAIL] sendInfo(389) reply check failed\n");
        return 1;
    }
    if (!listener->waitForCount(1, 500) || !svc->waitForPendingDispatches(500)) {
        std::fprintf(stderr, "[FAIL] timed out waiting for async 390 callback\n");
        return 1;
    }
    auto events = listener->snapshot();
    if (events.size() != 1 || events[0].code != 1 ||
        (events[0].flags & android::IBinder::FLAG_ONEWAY) == 0 ||
        !events[0].ifaceOk || events[0].msgType != 390 ||
        events[0].bytes != std::vector<uint8_t>({0x08, 0x01})) {
        std::fprintf(stderr, "[FAIL] unexpected 390 callback (count=%zu)\n", events.size());
        return 1;
    }

    // 4. Send KSC RemoveRequest (391) -> 392 and AncsManager query (7215) -> 7216.
    if (!callSendInfo(391, fakeSaveReq, 2) ||
        !listener->waitForCount(2, 500) || !svc->waitForPendingDispatches(500) ||
        !callSendInfo(7215, fakeSaveReq, 0) ||
        !listener->waitForCount(3, 500) || !svc->waitForPendingDispatches(500)) {
        std::fprintf(stderr, "[FAIL] 391/7215 callbacks failed\n");
        return 1;
    }
    events = listener->snapshot();
    if (events[1].msgType != 392 || events[1].bytes != std::vector<uint8_t>({0x08, 0x01}) ||
        events[2].msgType != 7216 || events[2].bytes != std::vector<uint8_t>({0x08, 0x00})) {
        std::fprintf(stderr, "[FAIL] unexpected 392/7216 payloads\n");
        return 1;
    }

    // 5. Malformed/oversized payload lengths must return cleanly without dispatching.
    if (!callSendInfo(389, nullptr, -1, true) ||
        !callSendInfo(389, nullptr, 1000000, true)) {
        std::fprintf(stderr, "[FAIL] malformed sendInfo did not return cleanly\n");
        return 1;
    }

    // 6. Unregister listener (tx 3 handler) and confirm subsequent 389 does not deliver to it.
    svc->removeListener(listener, "self-test unregister");
    if (!callSendInfo(389, fakeSaveReq, static_cast<int32_t>(sizeof(fakeSaveReq))) ||
        !svc->waitForPendingDispatches(500)) {
        std::fprintf(stderr, "[FAIL] post-unregister sendInfo failed\n");
        return 1;
    }
    if (listener->snapshot().size() != 3) {
        std::fprintf(stderr, "[FAIL] unregistered listener still received callback\n");
        return 1;
    }

    // 7. Verify MCU->OAF multi-channel bridge mapping (DM + health + sports) & abstract SOCK_DGRAM forwarding.
    {
        uint8_t cmd = 0;
        uint8_t ch = 0;
        if (!mapMcuMsgToOafDmCmd(1034, 4, &cmd) || cmd != 5 ||
            !mapMcuMsgToOafDmCmd(1038, 189, &cmd) || cmd != 7 ||
            !mapMcuMsgToOafDmCmd(1040, 12, &cmd) || cmd != 8 ||
            !mapMcuMsgToOafDmCmd(1040, 0, &cmd) || cmd != 73 ||
            !mapMcuMsgToOafDmCmd(1054, 2, &cmd) || cmd != 15 ||
            !mapMcuMsgToOafDmCmd(1105, 7, &cmd) || cmd != 35 ||
            !mapMcuMsgToOafDmCmd(1118, 9, &cmd) || cmd != 166 ||
            mapMcuMsgToOafDmCmd(1052, 8, &cmd)) {
            std::fprintf(stderr, "[FAIL] mapMcuMsgToOafDmCmd mapping mismatch\n");
            return 1;
        }
        // Verify A.319 5-byte Multi-Link mChannel prefix strip (and no-op on A.125 raw payloads).
        {
            const uint8_t a319Prefixed[] = {0x00, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x06, 'b', 't'};
            const uint8_t a125Raw[] = {0x0a, 0x06, 'b', 't', '_', '1'};
            const uint8_t* outP = nullptr;
            size_t outL = 0;
            stripA319DmChannelPrefix(1038, a319Prefixed, sizeof(a319Prefixed), &outP, &outL);
            if (outP != a319Prefixed + 5 || outL != 4) {
                std::fprintf(stderr, "[FAIL] stripA319DmChannelPrefix failed on A.319 prefixed 1038\n");
                return 1;
            }
            stripA319DmChannelPrefix(1105, a319Prefixed, sizeof(a319Prefixed), &outP, &outL);
            if (outP != a319Prefixed + 5 || outL != 4) {
                std::fprintf(stderr, "[FAIL] stripA319DmChannelPrefix failed on A.319 prefixed 1105\n");
                return 1;
            }
            stripA319DmChannelPrefix(1038, a125Raw, sizeof(a125Raw), &outP, &outL);
            if (outP != a125Raw || outL != sizeof(a125Raw)) {
                std::fprintf(stderr, "[FAIL] stripA319DmChannelPrefix erroneously altered A.125 raw payload\n");
                return 1;
            }
            stripA319DmChannelPrefix(1034, a319Prefixed, sizeof(a319Prefixed), &outP, &outL);
            if (outP != a319Prefixed || outL != sizeof(a319Prefixed)) {
                std::fprintf(stderr, "[FAIL] stripA319DmChannelPrefix erroneously altered msgId 1034\n");
                return 1;
            }
        }
        if (!mapMcuMsgToOafBridge(9907, 16, &ch, &cmd) || ch != kOafBridgeChanHealth || cmd != 135 ||
            !mapMcuMsgToOafBridge(10007, 8, &ch, &cmd) || ch != kOafBridgeChanSports || cmd != 12 ||
            !mapMcuMsgToOafBridge(10011, 8, &ch, &cmd) || ch != kOafBridgeChanSports || cmd != 14 ||
            !mapMcuMsgToOafBridge(10000, 8, &ch, &cmd) || ch != kOafBridgeChanSports || cmd != 44 ||
            mapMcuMsgToOafBridge(1052, 8, &ch, &cmd)) {
            std::fprintf(stderr, "[FAIL] mapMcuMsgToOafBridge health/sports mapping mismatch\n");
            return 1;
        }

        const char* testSock = "gw_oww251_oaf_dm_bridge_selftest";
        int rfd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (rfd < 0) {
            std::fprintf(stderr, "[FAIL] self-test bridge receiver socket() failed\n");
            return 1;
        }
        sockaddr_un addr;
        std::memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        addr.sun_path[0] = '\0';
        std::memcpy(addr.sun_path + 1, testSock, std::strlen(testSock));
        socklen_t addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + std::strlen(testSock));
        if (bind(rfd, reinterpret_cast<const sockaddr*>(&addr), addrLen) != 0) {
            close(rfd);
            std::fprintf(stderr, "[FAIL] self-test bridge receiver bind() failed errno=%d\n", errno);
            return 1;
        }
        uint8_t sampleDm7[189];
        for (size_t i = 0; i < sizeof(sampleDm7); ++i) sampleDm7[i] = static_cast<uint8_t>((i * 7 + 3) & 0xffu);
        ssize_t sent = forwardDmPayloadToOafBridge(1038, 7, sampleDm7, sizeof(sampleDm7), testSock);
        uint8_t rxBuf[256];
        ssize_t got = recv(rfd, rxBuf, sizeof(rxBuf), MSG_DONTWAIT);
        close(rfd);
        if (sent != static_cast<ssize_t>(8 + sizeof(sampleDm7)) || got != sent ||
            std::memcmp(rxBuf, kOafDmBridgeMagic, 4) != 0 ||
            rxBuf[4] != 7 || rxBuf[5] != kOafBridgeChanDm || rxBuf[6] != 0 || rxBuf[7] != 189) {
            std::fprintf(stderr, "[FAIL] self-test DM bridge SOCK_DGRAM round-trip failed\n");
            return 1;
        }
    }

    // 8. Verify dynamic ANCS event parser (6B legacy + 18B v2 with peer BLE/BT MACs)
    //    and 3-field AncsStatusMessage$AncsStatus (7216) transitions.
    {
        const uint8_t goodEv[6] = {'G', 'W', 'E', 'V', kDccEventTypeAncs, 1u};
        const uint8_t goodEvV2[18] = {
            'G', 'W', 'E', 'V', kDccEventTypeAncs, 1u,
            0x6Eu, 0xC4u, 0x12u, 0x87u, 0xF5u, 0x5Fu,
            0xD4u, 0x68u, 0xAAu, 0x14u, 0xEDu, 0x11u,
        };
        const uint8_t badEv[5] = {'G', 'W', 'E', 'V', 1u};
        uint8_t evType = 0, evVal = 0;
        std::string bleMac, btMac;
        if (!parseDccEventPacket(goodEv, sizeof(goodEv), &evType, &evVal, &bleMac, &btMac) ||
            evType != kDccEventTypeAncs || evVal != 1u || !bleMac.empty() || !btMac.empty() ||
            !parseDccEventPacket(goodEvV2, sizeof(goodEvV2), &evType, &evVal, &bleMac, &btMac) ||
            bleMac != "6E:C4:12:87:F5:5F" || btMac != "D4:68:AA:14:ED:11" ||
            parseDccEventPacket(badEv, sizeof(badEv), &evType, &evVal)) {
            std::fprintf(stderr, "[FAIL] parseDccEventPacket validation failed\n");
            return 1;
        }

        svc->addListener(listener, 7216);
        const size_t baseCount = listener->snapshot().size();
        svc->onAncsStateEvent(true);
        if (!listener->waitForCount(baseCount + 1, 500) || !svc->waitForPendingDispatches(500)) return 1;
        svc->onAncsStateEvent(true);  // deduped (same state + same empty addr)
        if (!svc->waitForPendingDispatches(500) || listener->snapshot().size() != baseCount + 1) return 1;
        if (!callSendInfo(7215, fakeSaveReq, 0) ||
            !listener->waitForCount(baseCount + 2, 500) || !svc->waitForPendingDispatches(500)) return 1;
        // Now supply v2 peer BLE/BT MACs -> triggers updated 3-field 7216 (40 B: 2 + 19 + 19).
        svc->onAncsStateEvent(true, bleMac, btMac, false);
        if (!listener->waitForCount(baseCount + 3, 500) || !svc->waitForPendingDispatches(500)) return 1;
        svc->onAncsStateEvent(false);
        if (!listener->waitForCount(baseCount + 4, 500) || !svc->waitForPendingDispatches(500)) return 1;
        if (!callSendInfo(7215, fakeSaveReq, 0) ||
            !listener->waitForCount(baseCount + 5, 500) || !svc->waitForPendingDispatches(500)) return 1;
        const std::vector<uint8_t> wantOn3 = encodeAncsStatusProto(true, btMac, bleMac);
        const std::vector<uint8_t> wantOff3 = encodeAncsStatusProto(false, btMac, bleMac);
        auto evs = listener->snapshot();
        if (wantOn3.size() != 40u || wantOff3.size() != 40u ||
            evs[baseCount + 0].msgType != 7216 || evs[baseCount + 0].bytes != std::vector<uint8_t>({0x08, 0x01}) ||
            evs[baseCount + 1].msgType != 7216 || evs[baseCount + 1].bytes != std::vector<uint8_t>({0x08, 0x01}) ||
            evs[baseCount + 2].msgType != 7216 || evs[baseCount + 2].bytes != wantOn3 ||
            evs[baseCount + 3].msgType != 7216 || evs[baseCount + 3].bytes != wantOff3 ||
            evs[baseCount + 4].msgType != 7216 || evs[baseCount + 4].bytes != wantOff3) {
            std::fprintf(stderr, "[FAIL] dynamic ANCS 7216 3-field sequence mismatch\n");
            return 1;
        }
    }

    // 9. Verify SensorHubBridge: ISA altitude math, Offbody (406/408->405/407), Lift/Drop wrist (410/411/412),
    //    HeartRate realtime (2317->2318) & stats (2311->2312), Barometer/Altitude (15105->15106/15109),
    //    Daily Steps (1795->1796), SkinTemp (15877->15878), and A.319 CombinedStats (7943->7944).
    {
        if (pressureHpaToAltitudeM(1013.25f) != 0 ||
            std::abs(pressureHpaToAltitudeM(967.01f) - 392) > 5 ||
            pressureHpaToAltitudeM(1050.0f) >= 0) {
            std::fprintf(stderr, "[FAIL] ISA pressureHpaToAltitudeM math mismatch (967.01 -> %d)\n",
                         pressureHpaToAltitudeM(967.01f));
            return 1;
        }

        const size_t base = listener->snapshot().size();
        // 9a. Offbody OFF->ON transitions & queries (406->405, 408->407)
        svc->onHardwareSensorSample(kSensorTypeLowLatencyOffbody, 0.0f, 3, 0, false);  // OFF-WRIST -> 407 {08 00}
        svc->onHardwareSensorSample(kSensorTypeLowLatencyOffbody, 1.0f, 3, 0, false);  // ON-WRIST  -> 407 {08 01}
        if (!callSendInfo(kMcuMsgOwSwitchReq, nullptr, 0) ||
            !callSendInfo(kMcuMsgOwStatusReq, nullptr, 0)) return 1;

        // 9b. Wrist-down -> 410 {08 00} & Lift-wrist switch 411 -> 412 {08 01}
        svc->onHardwareSensorSample(kSensorTypeSamsungWristDown, 1.0f, 3, 0, false);
        const uint8_t liftOn[2] = {0x08, 0x01};
        if (!callSendInfo(kMcuMsgLiftWristSwitchReq, liftOn, 2)) return 1;

        // 9c. HeartRate realtime measure: 2317(enable=1) -> 2318(state=2), then HW 76 BPM -> 2318(hr=76, acc=3, state=0), then 2311 -> 2312
        const uint8_t hrStart[4] = {0x08, 0x01, 0x10, 0x01};
        if (!callSendInfo(kMcuMsgHrSwitchReq, hrStart, sizeof(hrStart))) return 1;
        svc->onHardwareSensorSample(kSensorTypeHeartRate, 76.0f, 3, 0, false);
        const uint8_t hrStop[2] = {0x08, 0x00};
        if (!callSendInfo(kMcuMsgHrSwitchReq, hrStop, sizeof(hrStop))) return 1;
        if (!callSendInfo(kMcuMsgHrStatsReq, nullptr, 0)) return 1;

        // 9d. Barometer 967.01 hPa -> live 15109 + request 15105 -> 15106 (pressure=967, altitude~392)
        svc->onHardwareSensorSample(kSensorTypePressure, 967.01f, 3, 0, false);
        const uint8_t altReq[2] = {0x08, 0x01};
        if (!callSendInfo(kMcuMsgAltitudeReq, altReq, 2)) return 1;

        // 9e. StepCounter 1000 (baseline) -> 1350 (+350 daily steps) & request 1795 -> 1796
        svc->onHardwareSensorSample(kSensorTypeStepCounter, 0.0f, 3, 1000u, false);
        svc->onHardwareSensorSample(kSensorTypeStepCounter, 0.0f, 3, 1350u, false);
        if (!callSendInfo(kMcuMsgDailyStatsReq, nullptr, 0)) return 1;

        // 9f. SkinTemp 34.20 C (+70 hundredths vs 33.50 C) & request 15877 -> 15878
        svc->onHardwareSensorSample(kSensorTypeSamsungSkinTemp, 34.20f, 3, 0, false);
        if (!callSendInfo(kMcuMsgTempStatsReq, nullptr, 0)) return 1;

        // 9g. A.319 CombinedStats 7943 -> 7944
        if (!callSendInfo(kMcuMsgCombinedStatsReq, nullptr, 0)) return 1;

        if (!svc->waitForPendingDispatches(1000)) {
            std::fprintf(stderr, "[FAIL] timed out waiting for SensorHubBridge dispatches\n");
            return 1;
        }
        auto evs = listener->snapshot();
        bool saw405 = false, saw407Off = false, saw407On = false, saw410Drop = false, saw412On = false;
        bool saw2318Valid = false, saw2312 = false, saw15106 = false, saw15109 = false;
        bool saw1796 = false, saw15878 = false, saw7944 = false;
        for (size_t i = base; i < evs.size(); ++i) {
            const auto& e = evs[i];
            uint64_t f1 = 0, f3 = 0, f13 = 0;
            if (e.msgType == kMcuMsgOwSwitchResp && e.bytes == std::vector<uint8_t>({0x08, 0x01})) saw405 = true;
            if (e.msgType == kMcuMsgOwStatusResp && e.bytes == std::vector<uint8_t>({0x08, 0x00})) saw407Off = true;
            if (e.msgType == kMcuMsgOwStatusResp && e.bytes == std::vector<uint8_t>({0x08, 0x01})) saw407On = true;
            if (e.msgType == kMcuMsgLiftWristUpdate && e.bytes == std::vector<uint8_t>({0x08, 0x00})) saw410Drop = true;
            if (e.msgType == kMcuMsgLiftWristSwitchResp && e.bytes == std::vector<uint8_t>({0x08, 0x01})) saw412On = true;
            if (e.msgType == kMcuMsgHrRealtimeResp &&
                pbFindVarintField(e.bytes.data(), e.bytes.size(), 1u, &f1) && f1 == 76u &&
                pbFindVarintField(e.bytes.data(), e.bytes.size(), 3u, &f3) && f3 == 0u) {
                saw2318Valid = true;
            }
            if (e.msgType == kMcuMsgHrStatsResp && !e.bytes.empty()) saw2312 = true;
            if (e.msgType == kMcuMsgAltitudeResp &&
                pbFindVarintField(e.bytes.data(), e.bytes.size(), 13u, &f13) && f13 == 967u) {
                saw15106 = true;
            }
            if (e.msgType == kMcuMsgAltitudePush &&
                pbFindVarintField(e.bytes.data(), e.bytes.size(), 13u, &f13) && f13 == 967u) {
                saw15109 = true;
            }
            if (e.msgType == kMcuMsgDailyStatsResp && !e.bytes.empty()) saw1796 = true;
            if (e.msgType == kMcuMsgTempStatsResp && !e.bytes.empty()) saw15878 = true;
            if (e.msgType == kMcuMsgCombinedStatsResp && !e.bytes.empty()) saw7944 = true;
        }
        if (!(saw405 && saw407Off && saw407On && saw410Drop && saw412On &&
              saw2318Valid && saw2312 && saw15106 && saw15109 &&
              saw1796 && saw15878 && saw7944)) {
            std::fprintf(stderr,
                         "[FAIL] SensorHubBridge self-test missing response(s): "
                         "405=%d 407off=%d 407on=%d 410=%d 412=%d 2318=%d 2312=%d 15106=%d 15109=%d 1796=%d 15878=%d 7944=%d\n",
                         saw405, saw407Off, saw407On, saw410Drop, saw412On,
                         saw2318Valid, saw2312, saw15106, saw15109,
                         saw1796, saw15878, saw7944);
            return 1;
        }
        svc->removeListener(listener, "self-test final cleanup");
    }

    // 10. Verify all 17 HeyHealthService DetailFetcher responses (hasMore=false {0x08, 0x00})
    //     and wear:oobe channel 3 name + CapabilitySync cmd=10 payload.
    {
        if (std::strcmp(oafBridgeChannelName(kOafBridgeChanOobe), "wear:oobe") != 0 ||
            sizeof(kOobeFinishCapSyncProto) != 10u) {
            std::fprintf(stderr, "[FAIL] wear:oobe bridge channel or CapabilitySync proto mismatch\n");
            return 1;
        }
        static constexpr int32_t kDetailReqs[] = {
            1281, 1283, 1293, 1537, 1541, 1793, 1835,
            2305, 2307, 2309, 2329, 2561, 2563, 2567,
            15875, 29697, 29699,
        };
        svc->addListener(listener, -1);
        const size_t baseCount = listener->snapshot().size();
        const uint8_t req6[6] = {0x08, 0x00, 0x10, 0x80, 0x01, 0x00};
        for (int32_t reqId : kDetailReqs) {
            if (!callSendInfo(reqId, req6, sizeof(req6))) {
                std::fprintf(stderr, "[FAIL] DetailFetcher sendInfo(%d) failed\n", reqId);
                return 1;
            }
        }
        const size_t nFetch = sizeof(kDetailReqs) / sizeof(kDetailReqs[0]);
        if (!listener->waitForCount(baseCount + nFetch, 1500) || !svc->waitForPendingDispatches(1500)) {
            std::fprintf(stderr, "[FAIL] DetailFetcher responses timed out\n");
            return 1;
        }
        auto evs = listener->snapshot();
        for (int32_t reqId : kDetailReqs) {
            bool found = false;
            for (size_t i = baseCount; i < evs.size(); ++i) {
                if (evs[i].msgType == reqId + 1 &&
                    evs[i].bytes == std::vector<uint8_t>({0x08, 0x00})) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::fprintf(stderr, "[FAIL] missing DetailFetcher response %d -> %d\n",
                             reqId, reqId + 1);
                return 1;
            }
        }
        svc->removeListener(listener, "self-test detail fetcher cleanup");
    }

    // 11. Verify primary iOS address preservation (existing Settings.Secure MACs must beat
    //     rotating BLE RPAs) and novice guide step blocking predicate.
    {
        auto r1 = DccStubService::resolvePrimaryIosAddresses(
            "6E:C4:12:87:F5:5F", "D4:68:AA:14:ED:11",
            "5A:11:22:33:44:55", "", "", "");
        if (r1.ble != "6E:C4:12:87:F5:5F" || r1.bt != "D4:68:AA:14:ED:11" ||
            r1.writeSecureBle || r1.writeSecureBt) {
            std::fprintf(stderr, "[FAIL] resolvePrimaryIosAddresses overwrote existing Settings.Secure MACs\n");
            return 1;
        }
        auto r2 = DccStubService::resolvePrimaryIosAddresses(
            "", "", "6e:c4:12:87:f5:5f", "", "", "d4:68:aa:14:ed:11");
        if (r2.ble != "6E:C4:12:87:F5:5F" || r2.bt != "D4:68:AA:14:ED:11" ||
            !r2.writeSecureBle || !r2.writeSecureBt) {
            std::fprintf(stderr, "[FAIL] resolvePrimaryIosAddresses failed initial population\n");
            return 1;
        }
        if (!DccStubService::isGuideStepBlocking("") ||
            !DccStubService::isGuideStepBlocking("0") ||
            !DccStubService::isGuideStepBlocking("6") ||
            !DccStubService::isGuideStepBlocking("7") ||
            !DccStubService::isGuideStepBlocking("11") ||
            DccStubService::isGuideStepBlocking("-1") ||
            DccStubService::isGuideStepBlocking("9") ||
            DccStubService::isGuideStepBlocking("10")) {
            std::fprintf(stderr, "[FAIL] isGuideStepBlocking predicate mismatch\n");
            return 1;
        }
    }

    // 12. Verify Sleep Mode (3329 id=5 -> 3383) and Do-Not-Disturb (3329 id=23 -> 3407) MCU loopback.
    {
        svc->addListener(listener, 3383);
        svc->addListener(listener, 3407);
        const size_t before = listener->snapshot().size();
        const uint8_t sleepOn[]  = {0x08, 0x05, 0x10, 0x01};  // id=5, state=1
        const uint8_t sleepOff[] = {0x08, 0x05};              // id=5, state=0 (proto3 default omitted)
        const uint8_t dndOn[]    = {0x08, 0x17, 0x10, 0x01};  // id=23, state=1
        if (!callSendInfo(3329, sleepOn, sizeof(sleepOn)) ||
            !callSendInfo(3329, sleepOff, sizeof(sleepOff)) ||
            !callSendInfo(3329, dndOn, sizeof(dndOn)) ||
            !listener->waitForCount(before + 3, 1500)) {
            std::fprintf(stderr, "[FAIL] SleepMode/DND loopback did not emit 3 responses\n");
            return 1;
        }
        auto evs = listener->snapshot();
        bool sawSleepOn = false, sawSleepOff = false, sawDndOn = false;
        for (size_t i = before; i < evs.size(); ++i) {
            uint64_t st = 99;
            if (pbFindVarintField(evs[i].bytes.data(), evs[i].bytes.size(), 1u, &st)) {
                if (evs[i].msgType == 3383 && st == 1u) sawSleepOn = true;
                if (evs[i].msgType == 3383 && st == 0u) sawSleepOff = true;
                if (evs[i].msgType == 3407 && st == 1u) sawDndOn = true;
            }
        }
        if (!sawSleepOn || !sawSleepOff || !sawDndOn) {
            std::fprintf(stderr, "[FAIL] SleepMode/DND loopback mismatch (on=%d off=%d dnd=%d)\n",
                         sawSleepOn ? 1 : 0, sawSleepOff ? 1 : 0, sawDndOn ? 1 : 0);
            return 1;
        }
        svc->removeListener(listener, "self-test sleep/dnd cleanup");
    }

    std::printf("[PASS] oww251 dccservice_stub self-test: KSC(389/391), ANCS(7215/7216 3-field+MAC-preserve), GuideUnlock, OAF(DM/health/sports/oobe), DetailFetchers(17/17), Sleep/DND(3329->3383/3407), SensorHubBridge(Offbody 405/407, Wrist 410/412, HR 2317/2318/2311/2312, Baro/Alt 15105/15106/15109, Steps 1795/1796, SkinTemp 15877/15878, CombinedStats 7943/7944) OK\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--self-test") == 0) {
        return runSelfTest();
    }

    ALOGI("Starting OWW251 deamonserver/dccservice with KSC + 3-field ANCS + OOBE watchdog + 17 DetailFetchers + multi-channel OAF + SM-L705F SensorHubBridge");
    android::sp<android::ProcessState> proc(android::ProcessState::self());
    android::sp<android::IServiceManager> sm = android::defaultServiceManager();
    if (!sm) {
        ALOGE("defaultServiceManager() returned null");
        return 1;
    }

    android::sp<DccStubService> svc = new DccStubService();
    svc->enableRuntimeHelpers(true);
    android::status_t st = sm->addService(android::String16("deamonserver"), svc);
    if (st != android::OK) {
        ALOGE("addService(deamonserver) failed: %d", st);
        return 1;
    }
    ALOGI("Registered binder service 'deamonserver' (%s)", kDeamonServiceDesc);

    android::status_t st2 = sm->addService(android::String16("dccservice"), svc);
    if (st2 != android::OK) {
        ALOGW("addService(dccservice) alias failed: %d (non-fatal)", st2);
    } else {
        ALOGI("Registered compatibility alias 'dccservice'");
    }

    svc->startEventListener();
    svc->startOobeCompletionWatchdog();
    svc->startSensorHubBridge();

    proc->startThreadPool();
    android::IPCThreadState::self()->joinThreadPool();
    return 0;
}
