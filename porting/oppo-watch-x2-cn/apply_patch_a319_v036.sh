#!/system/bin/sh
# =============================================================================
# One-Tap Zero-Argument 5-Base Incremental Patcher:
#   OWW251 A.319 v0.3.1 / v0.3.2 / v0.3.3 / v0.3.4 / v0.3.5 -> v0.3.6
#
# Fixes delivered in A.319 v0.3.6 (ColorOS 17.0.0 Watch 8.0):
#   1. Manual Screen Brightness (Composer HIDL 2.3 native setDisplayBrightness):
#      Upgrades composer_drm_bridge to android.hardware.graphics.composer@2.3
#      (getDisplayBrightnessSupport=true, DisplayCapability::BRIGHTNESS,
#      setDisplayBrightness(float) -> perceptual OLED gamma -> /sys/class/backlight/panel/brightness)
#      + SELinux allow on sysfs_lcd_writable, matching A.319 LightsService.
#   2. Automatic Brightness (SM-L705F STK31E15 Light sensor):
#      sensors21_bridge_service sets OPPO's valid-light sentinel
#      (values[5]=-1.0f, values[9]=0.0f) on TYPE_LIGHT events so
#      AutomaticBrightnessController immediately accepts the first ON_CHANGE reading.
#   3. Global Right-Semicircle Virtual Bezel + Standalone "表圈调节" App:
#      gw_bezel_daemon exclusively grabs detent_bezel, filters to the right-side
#      arc (default 12->3->6 o'clock, 0..30/60) to ignore left-bezel touches,
#      injects global smooth touch scrolls (works in 100% of apps) or amplified
#      rotary ticks, and pairs live over UDP 127.0.0.1:47321 with pre-installed
#      WatchBezelTune.apk ("表圈调节") for live sensitivity/arc/mode tuning.
#   4. Native Sleep Mode & Do-Not-Disturb Toggle:
#      dccservice_stub handles MCU msg 3329 id=5 (Sleep -> 3383) and id=23
#      (DND -> 3407) so Sleep Mode / DND tiles work natively.
#   5. Long-Battery Mode Freeze Guard:
#      Disables EnterPowerSaverModeService (BES2700 RTOS shutdown path) on boot
#      so tapping Long-Battery Mode no longer hangs/shuts down SM-L705F.
#
# Usage on watch (no arguments needed):
#   sh /sdcard/oww251_a319_patch_v036/apply_patch.sh
# =============================================================================
set -eu

export PATH=/system/bin:/vendor/bin:/data/adb/ksu/bin:/data/adb/ap/bin:/data/adb/magisk:/sbin:/usr/bin:/bin
unset LD_LIBRARY_PATH

SELF_DIR="$(cd "$(dirname "$0")" && pwd)"
SELF_ABS="${SELF_DIR}/$(basename "$0")"

if [ "$(id -u)" -ne 0 ]; then
    echo "[INFO] Requesting root via su..."
    exec su -c "/system/bin/sh '${SELF_ABS}'"
fi

PATCH_31_36="${SELF_DIR}/system_a319_v031_to_v036.bdp"
PATCH_32_36="${SELF_DIR}/system_a319_v032_to_v036.bdp"
PATCH_33_36="${SELF_DIR}/system_a319_v033_to_v036.bdp"
PATCH_34_36="${SELF_DIR}/system_a319_v034_to_v036.bdp"
PATCH_35_36="${SELF_DIR}/system_a319_v035_to_v036.bdp"
APPLIER_SRC="${SELF_DIR}/blkdelta_apply"
APPLIER_TMP="/data/local/tmp/oww_blkdelta_apply"

V031_SYS_SHA="32763cb766100a1f1dafe24120d5c685006c0bdff80acab7b1f8dcd7ba0753a7"
V032_SYS_SHA="355a901ed8e59072df2420e398b0b2d837328e41b7f8d1de2cb98a22b24014b6"
V033_SYS_SHA="18a728afcae1bc8b145c59cd0cc8f6efa944ed947fb3e73efcf8a50d75e026c0"
V034_SYS_SHA="fcfbd79c57ad3af4ba90ff1ffaf51639398aaef36a51bb2538349806003f32d4"
V035_SYS_SHA="7625e4ce1a2eeeba4ca8f549c71e6d843d312d729e81a7703c51a869111f5322"
V036_SYS_SHA="d325e03c528072890c7823c0f5ff5d0b61325d555a11ac23afa1277b8e5db089"

V031_SEXT_SHA="a4a94053833af678652392638f72b38ee09dbe610b8add2d36ef71ac12fc151e"
V032_SEXT_SHA="9c7222f976170a1daef3e42ba659e7426f50914b476c8c07e03adcaf8261cf26"
V033_SEXT_SHA="871bd2ded9b3b6d89a77e34d247a21e33148ff5fa38619f9c8ec3b8bfe275229"
V034_SEXT_SHA="33ca4b57d078bfa89d5e70d62a497b14e4796912e10fda757e0f74c88d75b621"
V035_SEXT_SHA="378e21fc3e47d88d0871eaf5b43b9878e3be71820e77b14e84b5babed7bed5ac"
V036_SEXT_SHA="86c750cfe533ed0f60790c3a1ad102edcf19a19f9ac1bbdc62b5cf5b8dd7992a"

V031_PROD_SHA="0e27b3d101d06ea9db81114edec09821618301d046ba85ee88e370eac6ab0628"
V032_PROD_SHA="79e798432427af99a4085c66fa4da420aa0e19c76b50b8763cc0c8adf001dad8"
V033_PROD_SHA="b0af90f31e4499a3356d806cfd70f2bf03cd0f36e5dd568a485122ee1c26b4fe"
V034_PROD_SHA="43bfb8e3f5b9da97427b875e0cc54064ca682fc092b25bd30f98b968d3e397e1"
V035_PROD_SHA="4b04df2e04bf718195883d38d4e9d9be6560b22983ea9388bd7d3501c42f33a4"
V036_PROD_SHA="814292af7f36122c6ae9a92c9259674959dd1e35248fba17855ac843c647a991"

if [ ! -f "$PATCH_31_36" ] || [ ! -f "$PATCH_32_36" ] || [ ! -f "$PATCH_33_36" ] || \
   [ ! -f "$PATCH_34_36" ] || [ ! -f "$PATCH_35_36" ] || [ ! -f "$APPLIER_SRC" ]; then
    echo "[ERROR] Missing delta files or blkdelta_apply in ${SELF_DIR}" >&2
    exit 1
fi

# 1. Auto-discover existing A.319 v0.3.1..v0.3.6 directory on watch
TARGET_DIR=""
for cand in \
    /sdcard/oww251_a319_stage2_v0.3.6 \
    /sdcard/Download/oww251_a319_stage2_v0.3.6 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.6 \
    /sdcard/oww251_a319_stage2_v0.3.5 \
    /sdcard/Download/oww251_a319_stage2_v0.3.5 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.5 \
    /sdcard/oww251_a319_stage2_v0.3.4 \
    /sdcard/Download/oww251_a319_stage2_v0.3.4 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.4 \
    /sdcard/oww251_a319_stage2_v0.3.3 \
    /sdcard/Download/oww251_a319_stage2_v0.3.3 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.3 \
    /sdcard/oww251_a319_stage2_v0.3.2 \
    /sdcard/Download/oww251_a319_stage2_v0.3.2 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.2 \
    /sdcard/oww251_a319_stage2_v0.3.1 \
    /sdcard/Download/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/Download/oww251_a319_stage2_v0.3.1; do
    if [ -f "${cand}/system.img" ] && [ -f "${cand}/system_ext.img" ] && \
       [ -f "${cand}/product.img" ] && [ -f "${cand}/dsu_install_on_watch.sh" ]; then
        TARGET_DIR="$cand"
        break
    fi
done

if [ -z "$TARGET_DIR" ]; then
    for cand in /sdcard/* /sdcard/Download/* /sdcard/*/*; do
        if [ -f "${cand}/system.img" ] && [ -f "${cand}/dsu_install_on_watch.sh" ] && \
           [ -f "${cand}/MANIFEST.env" ] && \
           grep -qE 'oww251-a319-stage2-v0\.3\.(1|2|3|4|5|6)' "${cand}/MANIFEST.env" 2>/dev/null; then
            TARGET_DIR="$cand"
            break
        fi
    done
fi

if [ -z "$TARGET_DIR" ]; then
    echo "[ERROR] Cannot find existing oww251_a319_stage2_v0.3.1..v0.3.5 folder on /sdcard!" >&2
    echo "        Please keep your extracted A.319 folder on /sdcard." >&2
    exit 1
fi

echo "========================================================================"
echo " OWW251 A.319 5-Base Patcher: v0.3.1..v0.3.5 -> v0.3.6"
echo " Target folder: ${TARGET_DIR}"
echo "========================================================================"

# 2. Validate current images BEFORE wiping active DSU
echo "[INFO] Detecting current system.img version (SHA-256)..."
CUR_SHA="$(sha256sum "${TARGET_DIR}/system.img" | awk '{print $1}')"
echo "[INFO] Current system.img SHA-256: ${CUR_SHA}"

PATCH_TO_APPLY=""
BASE_LABEL=""
if [ "$CUR_SHA" = "$V036_SYS_SHA" ]; then
    echo "[PASS] system.img is already at A.319 v0.3.6; skipping delta apply."
elif [ "$CUR_SHA" = "$V035_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_35_36"
    BASE_LABEL="v0.3.5"
elif [ "$CUR_SHA" = "$V034_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_34_36"
    BASE_LABEL="v0.3.4"
elif [ "$CUR_SHA" = "$V033_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_33_36"
    BASE_LABEL="v0.3.3"
elif [ "$CUR_SHA" = "$V032_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_32_36"
    BASE_LABEL="v0.3.2"
elif [ "$CUR_SHA" = "$V031_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_31_36"
    BASE_LABEL="v0.3.1"
else
    echo "[ERROR] Unsupported system.img SHA-256: ${CUR_SHA}" >&2
    echo "        Expected A.319 v0.3.1: ${V031_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.2: ${V032_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.3: ${V033_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.4: ${V034_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.5: ${V035_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.6: ${V036_SYS_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

SEXT_SHA="$(sha256sum "${TARGET_DIR}/system_ext.img" | awk '{print $1}')"
if [ "$SEXT_SHA" != "$V031_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V032_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V033_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V034_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V035_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V036_SEXT_SHA" ]; then
    echo "[ERROR] Unsupported system_ext.img SHA-256: ${SEXT_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

PROD_SHA="$(sha256sum "${TARGET_DIR}/product.img" | awk '{print $1}')"
if [ "$PROD_SHA" != "$V031_PROD_SHA" ] && [ "$PROD_SHA" != "$V032_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V033_PROD_SHA" ] && [ "$PROD_SHA" != "$V034_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V035_PROD_SHA" ] && [ "$PROD_SHA" != "$V036_PROD_SHA" ]; then
    echo "[ERROR] Unsupported product.img SHA-256: ${PROD_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

# Stage helpers
for helper in reboot_to_dsu.sh skip_oobe.sh grab_hw_touch_logs.sh; do
    if [ -f "${SELF_DIR}/${helper}" ]; then
        cp "${SELF_DIR}/${helper}" "${TARGET_DIR}/${helper}" 2>/dev/null || true
        cp "${SELF_DIR}/${helper}" "/sdcard/${helper}" 2>/dev/null || true
    fi
done

# Free old /data/gsi/dsu images (shares /data with /sdcard, recovers ~2-6 GiB)
echo "[INFO] Clearing prior DSU installation in /data/gsi/dsu to free space..."
gsi_tool cancel 2>/dev/null || true
gsi_tool wipe 2>/dev/null || true

if [ -n "$PATCH_TO_APPLY" ]; then
    AVAIL_KB="$(df -Pk "$TARGET_DIR" 2>/dev/null | awk 'NR==2 {print $4}' || echo 0)"
    case "${AVAIL_KB:-}" in
        ''|*[!0-9]*) AVAIL_KB=0 ;;
    esac
    if [ "$AVAIL_KB" -gt 0 ] && [ "$AVAIL_KB" -lt 1850000 ]; then
        echo "[ERROR] Not enough free space in ${TARGET_DIR}: $((AVAIL_KB / 1024)) MiB free, need >= 1810 MiB." >&2
        echo "        (Delete old .7z/.zip files on /sdcard to free ~1.8 GiB, then re-run.)" >&2
        exit 1
    fi

    cleanup() {
        rm -f "$APPLIER_TMP" 2>/dev/null || true
    }
    trap cleanup EXIT INT TERM

    cp "$APPLIER_SRC" "$APPLIER_TMP"
    chmod 0755 "$APPLIER_TMP"

    echo "[INFO] Applying fast delta (A.319 ${BASE_LABEL} -> v0.3.6)..."
    "$APPLIER_TMP" "${TARGET_DIR}/system.img" "$PATCH_TO_APPLY" "${TARGET_DIR}/system.img"
    rm -f "$APPLIER_TMP" 2>/dev/null || true
fi

# 3. Update SHA256SUMS.txt, MANIFEST.env, and install.sh in target folder
cat > "${TARGET_DIR}/SHA256SUMS.txt" <<EOF
${V036_SYS_SHA}  system.img
${SEXT_SHA}  system_ext.img
${PROD_SHA}  product.img
EOF

cat > "${TARGET_DIR}/MANIFEST.env" <<EOF
DONOR=oppo-watch-x2-cn-oww251-11-a.319
TARGET=sm-l705f-l705fxxs3bzf4
VERSION=oww251-a319-stage2-v0.3.6
MILESTONE=STAGE2_COLOROS17_A319_FULL_HARDWARE_BRIGHTNESS_AUTOLUX_GLOBALBEZEL_SLEEPMODE_POWERSAVERGUARD_WATCHBACK_WATCHBEZEL
STATUS=STAGE2_A319_V036_INCREMENTAL_PATCHED
FORMAT=erofs-lz4hc-9+avb-hashtree-sha256-fec2-rsa4096
SYSTEM_BYTES=1696239616
SYSTEM_EXT_BYTES=63705088
PRODUCT_BYTES=70180864
EOF

if [ -f "${SELF_DIR}/install.sh" ]; then
    cp "${SELF_DIR}/install.sh" "${TARGET_DIR}/install.sh"
fi

echo ""
echo "[PASS] system.img patched to A.319 v0.3.6 (Manual+Auto Brightness + Global Right Bezel + WatchBezelTune + Sleep Mode + Long-Battery Guard)!"
echo "[INFO] Now installing patched A.319 v0.3.6 DSU via ${TARGET_DIR}/install.sh ..."
echo ""

/system/bin/sh "${TARGET_DIR}/install.sh"
