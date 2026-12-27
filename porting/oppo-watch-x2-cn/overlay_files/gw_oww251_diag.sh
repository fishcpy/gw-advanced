#!/system/bin/sh
# OWW251 on SM-L705F Stage-1 Early Boot Diagnostics & Wi-Fi ADB (:5555) Watchdog
# Writes persistent snapshots to /cache/oww251_boot.log and /cache/oww251_logcat.log
# so boot failures can be diagnosed immediately after rebooting to stock / TWRP.

LOG="/cache/oww251_boot.log"
LOGCAT="/cache/oww251_logcat.log"

# Rotate previous boot log once and drop stale rotated logcat files so boots don't mix
[ -f "$LOG" ] && mv "$LOG" "${LOG}.prev" 2>/dev/null || true
[ -f "$LOGCAT" ] && mv "$LOGCAT" "${LOGCAT}.prev" 2>/dev/null || true
rm -f "${LOGCAT}".[0-9] "${LOGCAT}".[0-9][0-9] 2>/dev/null || true

log_hdr() {
    {
        echo ""
        echo "============================================================"
        echo "[$(cat /proc/uptime 2>/dev/null || echo 0)] $1"
        echo "============================================================"
    } >> "$LOG"
}

# Enable HeyTap / ColorOS Watch diagnostic logging early (v0.2.16)
setprop persist.sys.assert.panic true 2>/dev/null || true
setprop persist.sys.assert.enable true 2>/dev/null || true
setprop persist.sys.oaflog.enable true 2>/dev/null || true

# Size continuous background logcat recorder to <= ~60% of /cache free space
# Target: logcat -G 16M, -r 8192 -n 8 (~64 MiB rotated, 72 MiB max incl. active file)
CACHE_FREE_KB="$(df -Pk /cache 2>/dev/null | awk 'NR==2 {print $4}' || true)"
case "${CACHE_FREE_KB:-}" in
    ''|*[!0-9]*)
        CACHE_FREE_KB="$(stat -f -c '%a %S' /cache 2>/dev/null | awk '{print int(($1 * $2) / 1024)}' || echo 0)"
        ;;
esac
case "${CACHE_FREE_KB:-}" in
    ''|*[!0-9]*) CACHE_FREE_KB=0 ;;
esac

CACHE_BUDGET_KB=0
LOGCAT_R=4096
LOGCAT_N=2
if [ "$CACHE_FREE_KB" -gt 0 ]; then
    CACHE_BUDGET_KB=$((CACHE_FREE_KB * 60 / 100))
    FIT_N8=$((CACHE_BUDGET_KB / 8192 - 1))
    if [ "$FIT_N8" -ge 8 ]; then
        LOGCAT_R=8192
        LOGCAT_N=8
    elif [ "$FIT_N8" -ge 2 ]; then
        LOGCAT_R=8192
        LOGCAT_N="$FIT_N8"
    else
        LOGCAT_R=4096
        FIT_N4=$((CACHE_BUDGET_KB / 4096 - 1))
        if [ "$FIT_N4" -gt 8 ]; then
            LOGCAT_N=8
        elif [ "$FIT_N4" -lt 2 ]; then
            LOGCAT_N=2
        else
            LOGCAT_N="$FIT_N4"
        fi
    fi
fi

log_hdr "LOGCAT RECORDER CONFIG"
echo "cache_free_kb=${CACHE_FREE_KB} budget_60pct_kb=${CACHE_BUDGET_KB} chosen_r=${LOGCAT_R} chosen_n=${LOGCAT_N} max_total_kb=$(((LOGCAT_N + 1) * LOGCAT_R))" >> "$LOG"

# Start continuous background logcat recorder to /cache
if [ -x /system/bin/logcat ]; then
    /system/bin/logcat -G 16M >/dev/null 2>&1 || true
    /system/bin/logcat -b all -v threadtime -f "$LOGCAT" -r "$LOGCAT_R" -n "$LOGCAT_N" >/dev/null 2>&1 &
fi

ensure_adb_5555() {
    setprop persist.adb.tcp.port 5555 2>/dev/null || true
    setprop service.adb.tcp.port 5555 2>/dev/null || true
    setprop persist.sys.usb.config adb 2>/dev/null || true
    setprop sys.usb.config adb 2>/dev/null || true
    # Port 5555 in hex = 15B3
    if ! grep -qi ":15B3 " /proc/net/tcp /proc/net/tcp6 2>/dev/null; then
        start adbd 2>/dev/null || true
    fi
}

snapshot() {
    tag="$1"
    log_hdr "SNAPSHOT: $tag"
    {
        echo "--- uname / selinux / props ---"
        uname -a 2>&1 || true
        echo "getenforce=$(getenforce 2>&1 || true)"
        for p in \
            ro.gw_port.donor ro.gw_port.version ro.gw_port.patch ro.hardware ro.boot.hardware \
            ro.oppo.salemode.state ro.vndk.version ro.apex.updatable \
            ro.adb.secure ro.debuggable service.adb.tcp.port persist.adb.tcp.port \
            sys.usb.config sys.usb.state sys.use_memfd \
            persist.sys.oaf.support persist.sys.oaflog.enable \
            persist.sys.assert.panic persist.sys.assert.enable \
            persist.bluetooth.a2dp_offload.disabled persist.bluetooth.bluetooth_audio_hal.disabled \
            ro.crypto.state ro.crypto.type \
            ro.crypto.dm_default_key.options_format.version ro.crypto.set_dun \
            apexd.status vold.post_fs_data_done sys.boot_completed \
            vendor.system_dlkm.modules.ready vendor.vendor_dlkm.modules.ready hwservicemanager.ready \
            init.svc.hwservicemanager init.svc.servicemanager init.svc.vold \
            init.svc.adbd init.svc.surfaceflinger init.svc.bootanim init.svc.zygote \
            init.svc.audioserver init.svc.wificond init.svc.wlbtd \
            init.svc.vendor.gralloc-v1 init.svc.vendor.hwcomposer-3 \
            init.svc.vendor.sensors-hal-multihal init.svc.vendor.audio-hal \
            init.svc.vendor.wifi_hal_legacy init.svc.wpa_supplicant \
            init.svc.vendor.bluetooth-1-0 init.svc.vendor.gnss-2-1 \
            init.svc.sec-vibrator-aidl init.svc.vendor.light-samsung \
            init.svc.vendor.gatekeeper-default init.svc.vendor.nfc_hal_service \
            init.svc.oww_keymaster_soft init.svc.oww_allocator_bridge \
            init.svc.oww_composer_bridge init.svc.oww_health_bridge init.svc.oww_dcc_stub \
            init.svc.oww_sensors_bridge init.svc.oww_audio_bridge \
            init.svc.oww_wifi_bridge init.svc.oww_supplicant_bridge \
            init.svc.oww_light_bridge init.svc.oww_gatekeeper_bridge \
            init.svc.oww_nfc_bridge init.svc.oww_thermal_bridge; do
            printf "  %s=%s\n" "$p" "$(getprop "$p" 2>/dev/null)"
        done

        echo "--- Reserve Apps / BakaSU / ANCS ---"
        echo "data_app_dirs=$(ls -1 /data/app 2>/dev/null | wc -l || echo 0) sentinel=$(cat /data/system/.gw_reserve_seeded 2>/dev/null || echo none)"
        ls -la /data/adb/ksud /system/etc/bakasu 2>&1 || true
        echo "bakasu_pkg=$(/system/bin/cmd package path com.resukisu.resukisu 2>/dev/null | tr -d '\r\n' || true)"
        echo "ancs_connect=$(/system/bin/cmd settings get global ancs_connect 2>/dev/null | tr -d '\r\n' || true)"
        [ -f /cache/oww251_reserve_seed.log ] && tail -n 10 /cache/oww251_reserve_seed.log 2>&1 || true

        echo "--- DRM / Backlight / APEX / Input / WiFi & BT ---"
        ls -la /dev/dri /sys/class/drm /sys/class/backlight/panel /apex /system/lib/modules 2>&1 || true
        echo "backlight_brightness=$(cat /sys/class/backlight/panel/brightness 2>&1 || true)"
        lsmod 2>&1 | grep -iE "rfkill|cfg80211|scsc" || true
        grep -E "^(Name|Address) = " /data/misc/bluedroid/bt_config.conf 2>/dev/null || true

        echo "--- TCP 5555 (0x15B3) listening sockets & net ---"
        grep -i "15B3" /proc/net/tcp /proc/net/tcp6 2>&1 || echo "(port 5555 not listening yet)"
        ip addr 2>&1 || true

        echo "--- Key processes ---"
        ps -A 2>&1 | grep -E "PID|init|vold|apexd|servicemanager|adbd|surfaceflinger|bootanim|zygote|system_server|gralloc|allocator|composer|keymaster|health|dcc|sensor|audio|wifi|wpa|wlbtd|light|gatekeeper|nfc|thermal|bluetooth|gnss|vibrator|Hey" || true

        echo "--- Binder services ---"
        service list 2>&1 | grep -iE "SurfaceFlinger|allocator|dcc|deamonserver|power|vibrator|light|battery|sensor|audio|wifi|supplicant|gatekeeper|nfc|window|activity" | head -n 60 || true

        echo "--- SurfaceFlinger summary ---"
        dumpsys SurfaceFlinger --list 2>&1 | head -n 40 || true

        echo "--- Tombstones ---"
        ls -lt /data/tombstones 2>&1 | head -n 10 || true
        newest="$(ls -t /data/tombstones/tombstone_* 2>/dev/null | head -n 1)"
        if [ -n "$newest" ] && [ -f "$newest" ]; then
            echo "--- Newest tombstone: $newest (head 60) ---"
            head -n 60 "$newest" 2>&1 || true
        fi

        echo "--- dmesg tail (120 lines) ---"
        dmesg 2>&1 | tail -n 120 || true
    } >> "$LOG"
    sync 2>/dev/null || true
}

OOBE_LOCK_DIR="/dev/.oww251_oobe_lock"
NFC_DONE_FLAG="/dev/.oww251_nfc_disabled"
WIFI_MODS_FLAG="/dev/.oww251_wifi_mods_checked"
BAKASU_DONE_FLAG="/dev/.oww251_bakasu_checked"
BAKASU_LOCK_DIR="/dev/.oww251_bakasu_lock"
MT_DONE_FLAG="/dev/.oww251_mt_checked"
MT_LOCK_DIR="/dev/.oww251_mt_lock"
BACK_DONE_FLAG="/dev/.oww251_watchback_checked"
BACK_LOCK_DIR="/dev/.oww251_watchback_lock"
BEZEL_APP_DONE_FLAG="/dev/.oww251_watchbezel_checked"
BEZEL_APP_LOCK_DIR="/dev/.oww251_watchbezel_lock"
RTOS_PS_DONE_FLAG="/dev/.oww251_rtos_ps_disabled"
BT_KEEPALIVE_DONE_FLAG="/dev/.oww251_bt_keepalive_done"
BEZEL_DONE_FLAG="/dev/.oww251_bezel_enabled"
HWLOG_STARTED_FLAG="/dev/.oww251_hwlog_started"
HWLOG_PID=""

ensure_virtual_bezel() {
    [ -f "$BEZEL_DONE_FLAG" ] && return 0
    if [ -w /sys/class/sec/tsp/cmd ]; then
        echo "bezel_enable,1" > /sys/class/sec/tsp/cmd 2>/dev/null || true
        res="$(cat /sys/class/sec/tsp/cmd_result 2>/dev/null | tr -d '\r\n' || true)"
        if echo "$res" | grep -qi "OK"; then
            echo "--- [Bezel] Enabled Zinitix virtual bezel: ${res} ---" >> "$LOG"
            touch "$BEZEL_DONE_FLAG" 2>/dev/null || true
            return 0
        fi
    fi
    return 1
}

ensure_wifi_modules() {
    [ -f "$WIFI_MODS_FLAG" ] && return 0
    if [ -d /sys/class/net/wlan0 ]; then
        touch "$WIFI_MODS_FLAG" 2>/dev/null || true
        return 0
    fi
    if [ -x /vendor/bin/modprobe ]; then
        # Load in strict dependency order (rfkill -> cfg80211 -> scsc_wlan) in case
        # init.s5e5535.rc parallel insmod_sh_system / insmod_sh_common raced.
        for d in /system_dlkm/lib/modules /system/lib/modules /system_dlkm/lib/modules/*; do
            if [ -f "$d/modules.dep" ]; then
                /vendor/bin/modprobe -s -a -d "$d" rfkill.ko 2>/dev/null || true
                break
            fi
        done
        if [ -f /vendor_dlkm/lib/modules/modules.dep ]; then
            /vendor/bin/modprobe -s -a -d /vendor_dlkm/lib/modules cfg80211.ko scsc_wlan.ko 2>/dev/null || true
        fi
        if [ "$(getprop vendor.system_dlkm.modules.ready 2>/dev/null)" != "true" ]; then
            setprop vendor.system_dlkm.modules.ready true 2>/dev/null || true
        fi
        if [ -d /sys/class/net/wlan0 ]; then
            echo "--- [Wi-Fi] Loaded rfkill/cfg80211/scsc_wlan; wlan0 is up, restarting wificond ---" >> "$LOG"
            restart wificond 2>/dev/null || true
            touch "$WIFI_MODS_FLAG" 2>/dev/null || true
        fi
    fi
}

silence_nfc_erpc_crash() {
    [ -f "$NFC_DONE_FLAG" ] && return 0
    # OWW251 NfcNci's libnfc_nci_jni.so calls BES2700 init_nfcc_erpc() and SIGSEGVs every 0.8s.
    if /system/bin/cmd package disable-user --user 0 com.android.nfc >/dev/null 2>&1; then
        touch "$NFC_DONE_FLAG" 2>/dev/null || true
        echo "--- [NFC] Disabled com.android.nfc (stops BES-eRPC SIGSEGV storm) ---" >> "$LOG"
        return 0
    fi
    return 1
}

ensure_bakasu_manager() {
    [ -f "$BAKASU_DONE_FLAG" ] && return 0
    # Ensure /data/adb/ksud is always present for the host SM-L705F kernel's built-in BakaSU
    if [ -f /system/etc/bakasu/ksud ] && [ ! -x /data/adb/ksud ]; then
        mkdir -p /data/adb /data/adb/modules 2>/dev/null || true
        chmod 0700 /data/adb 2>/dev/null || true
        cp /system/etc/bakasu/ksud /data/adb/ksud.tmp 2>/dev/null && \
            chmod 0755 /data/adb/ksud.tmp 2>/dev/null && \
            chown 0:0 /data/adb/ksud.tmp 2>/dev/null && \
            mv /data/adb/ksud.tmp /data/adb/ksud 2>/dev/null || rm -f /data/adb/ksud.tmp 2>/dev/null || true
    fi
    BAKASU_APK="/system/etc/bakasu/BakaSU-Wear.apk"
    [ -f "$BAKASU_APK" ] || { touch "$BAKASU_DONE_FLAG" 2>/dev/null || true; return 0; }
    # Wait until PackageManager + boot_completed are ready so install triggers KernelSU pkg_observer cleanly
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    mkdir "$BAKASU_LOCK_DIR" 2>/dev/null || return 0
    rc=1
    if /system/bin/cmd package path com.resukisu.resukisu 2>/dev/null | grep -q "^package:"; then
        touch "$BAKASU_DONE_FLAG" 2>/dev/null || true
        rc=0
    else
        apk_sz="$(wc -c < "$BAKASU_APK" 2>/dev/null | tr -d ' ' || echo 0)"
        inst_out=""
        if [ "${apk_sz:-0}" -gt 0 ]; then
            inst_out="$(/system/bin/cmd package install -r -S "$apk_sz" < "$BAKASU_APK" 2>&1 || true)"
        fi
        if ! echo "$inst_out" | grep -qi "Success"; then
            inst_out="$(/system/bin/pm install -r "$BAKASU_APK" 2>&1 || true)"
        fi
        if /system/bin/cmd package path com.resukisu.resukisu 2>/dev/null | grep -q "^package:"; then
            echo "--- [BakaSU] Installed com.resukisu.resukisu (${apk_sz} B): ${inst_out} ---" >> "$LOG"
            touch "$BAKASU_DONE_FLAG" 2>/dev/null || true
            rc=0
        else
            echo "--- [BakaSU] Install retry pending: ${inst_out} ---" >> "$LOG"
        fi
    fi
    rmdir "$BAKASU_LOCK_DIR" 2>/dev/null || true
    return "$rc"
}

ensure_mt_manager_and_script() {
    [ -f "$MT_DONE_FLAG" ] && return 0
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    # Always mirror diagnostic log script to /sdcard for 1-tap execution in MT Manager
    if [ -f /system/bin/grab_hw_touch_logs.sh ] && [ -d /sdcard ]; then
        cp -f /system/bin/grab_hw_touch_logs.sh /sdcard/grab_hw_touch_logs.sh 2>/dev/null || true
        chmod 0644 /sdcard/grab_hw_touch_logs.sh 2>/dev/null || true
    fi
    MT_APK="/system/etc/tools/MTManager.apk"
    [ -f "$MT_APK" ] || { touch "$MT_DONE_FLAG" 2>/dev/null || true; return 0; }
    mkdir "$MT_LOCK_DIR" 2>/dev/null || return 0
    rc=1
    if /system/bin/cmd package path bin.mt.plus 2>/dev/null | grep -q "^package:"; then
        touch "$MT_DONE_FLAG" 2>/dev/null || true
        rc=0
    else
        apk_sz="$(wc -c < "$MT_APK" 2>/dev/null | tr -d ' ' || echo 0)"
        inst_out=""
        if [ "${apk_sz:-0}" -gt 0 ]; then
            inst_out="$(/system/bin/cmd package install -r -S "$apk_sz" < "$MT_APK" 2>&1 || true)"
        fi
        if ! echo "$inst_out" | grep -qi "Success"; then
            inst_out="$(/system/bin/pm install -r "$MT_APK" 2>&1 || true)"
        fi
        if /system/bin/cmd package path bin.mt.plus 2>/dev/null | grep -q "^package:"; then
            echo "--- [Tools] Installed MT Manager bin.mt.plus (${apk_sz} B): ${inst_out} ---" >> "$LOG"
            touch "$MT_DONE_FLAG" 2>/dev/null || true
            rc=0
        else
            echo "--- [Tools] MT Manager install retry pending: ${inst_out} ---" >> "$LOG"
        fi
    fi
    rmdir "$MT_LOCK_DIR" 2>/dev/null || true
    return "$rc"
}

ensure_watch_back_app() {
    [ -f "$BACK_DONE_FLAG" ] && return 0
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    BACK_APK="/system/etc/tools/WatchBackKey.apk"
    [ -f "$BACK_APK" ] || { touch "$BACK_DONE_FLAG" 2>/dev/null || true; return 0; }
    mkdir "$BACK_LOCK_DIR" 2>/dev/null || return 0
    rc=1
    if ! /system/bin/cmd package path com.gwadvanced.watchback 2>/dev/null | grep -q "^package:"; then
        apk_sz="$(wc -c < "$BACK_APK" 2>/dev/null | tr -d ' ' || echo 0)"
        inst_out=""
        if [ "${apk_sz:-0}" -gt 0 ]; then
            inst_out="$(/system/bin/cmd package install -r -S "$apk_sz" < "$BACK_APK" 2>&1 || true)"
        fi
        if ! echo "$inst_out" | grep -qi "Success"; then
            inst_out="$(/system/bin/pm install -r "$BACK_APK" 2>&1 || true)"
        fi
        echo "--- [Tools] WatchBackKey install (${apk_sz} B): ${inst_out} ---" >> "$LOG"
    fi
    if /system/bin/cmd package path com.gwadvanced.watchback 2>/dev/null | grep -q "^package:"; then
        SVC="com.gwadvanced.watchback/com.gwadvanced.watchback.BackAccessibilityService"
        CUR_A11Y="$(/system/bin/cmd settings get secure enabled_accessibility_services 2>/dev/null | tr -d '\r\n' || true)"
        case "$CUR_A11Y" in
            *"$SVC"*)
                ;;
            ""|"null")
                /system/bin/cmd settings put secure enabled_accessibility_services "$SVC" >/dev/null 2>&1 || true
                ;;
            *)
                /system/bin/cmd settings put secure enabled_accessibility_services "${CUR_A11Y}:${SVC}" >/dev/null 2>&1 || true
                ;;
        esac
        /system/bin/cmd settings put secure accessibility_enabled 1 >/dev/null 2>&1 || true
        echo "--- [Tools] WatchBackKey ready + BackAccessibilityService enabled ---" >> "$LOG"
        touch "$BACK_DONE_FLAG" 2>/dev/null || true
        rc=0
    fi
    rmdir "$BACK_LOCK_DIR" 2>/dev/null || true
    return "$rc"
}

disable_rtos_powersaver() {
    [ -f "$RTOS_PS_DONE_FLAG" ] && return 0
    # OPPO Long-Battery ("长续航模式") invokes EnterPowerSaverModeService ->
    # PowerManager.shutdown("ENTER_WRIST_BAND_MODE") expecting BES2700 RTOS handoff,
    # which hangs/freezes SM-L705F. Disabling this service component prevents accidental
    # freezes when tapping Long-Battery in QuickCenter or Settings without affecting SystemUI.
    if /system/bin/cmd package disable --user 0 \
        com.heytap.wearable.systemui/com.heytap.wearable.systemui.powersaver.EnterPowerSaverModeService >/dev/null 2>&1; then
        touch "$RTOS_PS_DONE_FLAG" 2>/dev/null || true
        echo "--- [Power] Disabled BES2700 RTOS EnterPowerSaverModeService (prevents Long-Battery freeze) ---" >> "$LOG"
        return 0
    fi
    return 1
}

ensure_bt_doze_keepalive() {
    [ -f "$BT_KEEPALIVE_DONE_FLAG" ] && return 0
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    # Prevent Wear Doze / App Standby from deferring HeyAccessory HeartBeat alarms
    # when the screen turns off (otherwise HeartBeat timeout triggers disconnectDevice).
    for pkg in com.heytap.accessory com.heytap.wearable.devicemanager com.heytap.wearable.health \
               com.heytap.wearable.launcher com.heytap.wearable.systemui com.android.bluetooth; do
        /system/bin/cmd deviceidle whitelist "+${pkg}" >/dev/null 2>&1 || true
        /system/bin/cmd appops set "$pkg" RUN_IN_BACKGROUND allow >/dev/null 2>&1 || true
        /system/bin/cmd appops set "$pkg" RUN_ANY_IN_BACKGROUND allow >/dev/null 2>&1 || true
    done
    # Keep BMManager in SMART mode (0), never dormant BALANCE mode (1).
    /system/bin/cmd settings put system smart_mode_switch 0 >/dev/null 2>&1 || true
    echo "--- [BT KeepAlive] Whitelisted HeyTap OAF/BT packages from Doze & set smart_mode_switch=0 ---" >> "$LOG"
    touch "$BT_KEEPALIVE_DONE_FLAG" 2>/dev/null || true
    return 0
}

ensure_watch_bezel_app() {
    [ -f "$BEZEL_APP_DONE_FLAG" ] && return 0
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    BEZEL_APK="/system/etc/tools/WatchBezelTune.apk"
    [ -f "$BEZEL_APK" ] || { touch "$BEZEL_APP_DONE_FLAG" 2>/dev/null || true; return 0; }
    mkdir "$BEZEL_APP_LOCK_DIR" 2>/dev/null || return 0
    rc=1
    want_ver="2"
    cur_ver="$(/system/bin/dumpsys package com.gwadvanced.bezeltune 2>/dev/null | grep -m1 'versionCode=' | sed 's/.*versionCode=\([0-9]*\).*/\1/' || true)"
    if [ "$cur_ver" != "$want_ver" ]; then
        apk_sz="$(wc -c < "$BEZEL_APK" 2>/dev/null | tr -d ' ' || echo 0)"
        inst_out=""
        if [ "${apk_sz:-0}" -gt 0 ]; then
            inst_out="$(/system/bin/cmd package install -r -S "$apk_sz" < "$BEZEL_APK" 2>&1 || true)"
        fi
        if ! echo "$inst_out" | grep -qi "Success"; then
            inst_out="$(/system/bin/pm install -r "$BEZEL_APK" 2>&1 || true)"
        fi
        echo "--- [Tools] WatchBezelTune install v${want_ver} (${apk_sz} B, prev=${cur_ver:-none}): ${inst_out} ---" >> "$LOG"
    fi
    if /system/bin/cmd package path com.gwadvanced.bezeltune 2>/dev/null | grep -q "^package:"; then
        echo "--- [Tools] WatchBezelTune ready (com.gwadvanced.bezeltune) ---" >> "$LOG"
        touch "$BEZEL_APP_DONE_FLAG" 2>/dev/null || true
        rc=0
    fi
    rmdir "$BEZEL_APP_LOCK_DIR" 2>/dev/null || true
    return "$rc"
}

start_auto_hw_touch_collector() {
    [ -f "$HWLOG_STARTED_FLAG" ] && return 0
    [ "$(getprop sys.boot_completed 2>/dev/null)" = "1" ] || return 1
    [ -x /system/bin/grab_hw_touch_logs.sh ] || return 1
    touch "$HWLOG_STARTED_FLAG" 2>/dev/null || true
    (
        sleep 10
        echo "--- [AutoHwLog] Starting 45s live touch/bezel + full hardware capture -> /cache/oww251_hw_touch_logs.tar.gz ---" >> "$LOG"
        /system/bin/sh /system/bin/grab_hw_touch_logs.sh --auto >> "$LOG" 2>&1 || true
        if [ -f /cache/oww251_hw_touch_logs.done ]; then
            echo "--- [AutoHwLog] Done: $(cat /cache/oww251_hw_touch_logs.done 2>/dev/null) ---" >> "$LOG"
        else
            echo "--- [AutoHwLog] Finished (no .done marker) ---" >> "$LOG"
        fi
        sync 2>/dev/null || true
    ) >/dev/null 2>&1 &
    HWLOG_PID="$!"
    return 0
}

enable_oobe_skip_mcu() {
    mkdir "$OOBE_LOCK_DIR" 2>/dev/null || return 0
    rc=1
    silence_nfc_erpc_crash || true
    # Restore stock 15s screen timeout & unlock upper-key Home (guide_notify_fw_current_step=10)
    # once OOBE is complete (HeyLauncher dynamically resets step=8 on cold start).
    setup_done="$(/system/bin/cmd settings get secure user_setup_complete 2>/dev/null | tr -d '\r\n' || echo 0)"
    if [ "$setup_done" = "1" ]; then
        cur_to="$(/system/bin/cmd settings get system screen_off_timeout 2>/dev/null | tr -d '\r\n' || true)"
        if [ "$cur_to" = "120000" ]; then
            /system/bin/cmd settings put system screen_off_timeout 15000 >/dev/null 2>&1 || true
            echo "--- [Power] Restored post-OOBE screen_off_timeout 120000 -> 15000 ---" >> "$LOG"
        fi
        cur_guide="$(/system/bin/cmd settings get global guide_notify_fw_current_step 2>/dev/null | tr -d '\r\n' || true)"
        if [ "$cur_guide" != "10" ] && [ "$cur_guide" != "9" ] && [ "$cur_guide" != "-1" ]; then
            /system/bin/cmd settings put global guide_notify_fw_current_step 10 >/dev/null 2>&1 || true
            echo "--- [HomeKey] Unlocked upper-key Home (guide_notify_fw_current_step ${cur_guide:-null} -> 10) ---" >> "$LOG"
        fi
    fi
    cur="$(/system/bin/cmd settings get global oobe_skip_update_mcu 2>/dev/null | tr -d '\r\n' || true)"
    if [ "$cur" = "1" ]; then
        rmdir "$OOBE_LOCK_DIR" 2>/dev/null || true
        return 0
    fi
    if /system/bin/cmd settings put global oobe_skip_update_mcu 1 >/dev/null 2>&1; then
        verify="$(/system/bin/cmd settings get global oobe_skip_update_mcu 2>/dev/null | tr -d '\r\n' || true)"
        if [ "$verify" = "1" ]; then
            {
                echo ""
                echo "--- [OOBE MCU Skip] Set global oobe_skip_update_mcu=1 (preserves full HeyTap phone pairing!) ---"
                if [ "$(/system/bin/cmd settings get global device_provisioned 2>/dev/null | tr -d '\r\n' || echo 0)" != "1" ]; then
                    /system/bin/cmd settings put system screen_off_timeout 120000 2>&1 || true
                    /system/bin/cmd activity force-stop com.heytap.wearable.oobe 2>&1 || true
                    /system/bin/cmd activity start-activity --activity-new-task --activity-clear-top \
                        -n com.heytap.wearable.oobe/com.heytap.wearable.oobe.activity.SplashActivity 2>&1 || true
                    /system/bin/input keyevent 224 2>&1 || true
                fi
                echo "--- [OOBE MCU Skip] Done (oobe_skip_update_mcu=$(/system/bin/cmd settings get global oobe_skip_update_mcu 2>/dev/null | tr -d '\r\n' || echo ?)) ---"
            } >> "$LOG"
            sync 2>/dev/null || true
            rc=0
        fi
    fi
    rmdir "$OOBE_LOCK_DIR" 2>/dev/null || true
    return "$rc"
}

ensure_adb_5555
ensure_wifi_modules
ensure_virtual_bezel || true
snapshot "T+0s (early core)"

# Fast watcher: set oobe_skip_update_mcu=1, enable virtual bezel (bezel_enable,1),
# whitelist HeyTap BT/OAF packages from Doze, unlock upper-key Home, silence NfcNci
# BES-eRPC storm, disable BES2700 RTOS EnterPowerSaverModeService, install
# BakaSU-Wear.apk, MTManager.apk, WatchBackKey.apk & WatchBezelTune.apk, and mirror
# /system/bin/grab_hw_touch_logs.sh -> /sdcard/grab_hw_touch_logs.sh on boot_completed.
(
    i=0
    while [ "$i" -lt 120 ]; do
        enable_oobe_skip_mcu || true
        disable_rtos_powersaver || true
        ensure_bt_doze_keepalive || true
        ensure_virtual_bezel || true
        ensure_bakasu_manager || true
        ensure_mt_manager_and_script || true
        ensure_watch_back_app || true
        ensure_watch_bezel_app || true
        if [ -f "$NFC_DONE_FLAG" ] && [ -f "$RTOS_PS_DONE_FLAG" ] && [ -f "$BT_KEEPALIVE_DONE_FLAG" ] && \
           [ -f "$BEZEL_DONE_FLAG" ] && [ -f "$BAKASU_DONE_FLAG" ] && [ -f "$MT_DONE_FLAG" ] && \
           [ -f "$BACK_DONE_FLAG" ] && [ -f "$BEZEL_APP_DONE_FLAG" ] && \
           [ "$(/system/bin/cmd settings get global oobe_skip_update_mcu 2>/dev/null | tr -d '\r\n' || true)" = "1" ]; then
            break
        fi
        sleep 1
        i=$((i + 1))
    done
) >/dev/null 2>&1 &

for delay in 5 10 15 30 60; do
    sleep "$delay"
    ensure_adb_5555
    ensure_wifi_modules || true
    ensure_virtual_bezel || true
    enable_oobe_skip_mcu || true
    disable_rtos_powersaver || true
    ensure_bt_doze_keepalive || true
    ensure_bakasu_manager || true
    ensure_mt_manager_and_script || true
    ensure_watch_back_app || true
    ensure_watch_bezel_app || true
    start_auto_hw_touch_collector || true
    snapshot "T+${delay}s step"
done

# Ensure the automatic hardware/touch log bundle finishes cleanly before oneshot exits
if [ -n "$HWLOG_PID" ]; then
    wait "$HWLOG_PID" 2>/dev/null || true
fi

exit 0


