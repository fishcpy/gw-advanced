#!/system/bin/sh
# =============================================================================
# One-Tap Zero-Argument Dual-Base Incremental Patcher:
#   OWW251 A.319 v0.3.1 / v0.3.2 -> v0.3.3
#
# Fixes A.319 (ColorOS 17.0.0 Watch 8.0) Bluetooth / HeyTap Health pairing:
#   - Restores A.125's exact connectable 0000bb15 BLE advertising directly via
#     AOSP 11 BleAdvertiserInterface::StartAdvertisingSet in libbluetooth_shim.c
#     (A.319 deleted both HeySetupWizard's setup_wizard_state writes AND
#     HeyAccessory BluetoothAdvertiser.startAdvertising()'s startAdvertising()
#     call, leaving zero connectable BLE advertising without a BES2700 MCU).
#   - Fixes A.319 TouchTransferWFHandler cmdId from 140 (UnpairSecondaryDevice)
#     to 166 (0xA6) in both dccservice_stub.cpp and libbluetooth_shim.c.
#   - Retains all v0.3.2 fixes (android.hardware.wifi.direct.xml, DM_WORK_MODE
#     swallow on 0000bb15, 5B Multi-Link mChannel bridge on 0000aa15).
#
# Usage on watch (no arguments needed):
#   sh /sdcard/oww251_a319_patch_v033/apply_patch.sh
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

PATCH_31_33="${SELF_DIR}/system_a319_v031_to_v033.bdp"
PATCH_32_33="${SELF_DIR}/system_a319_v032_to_v033.bdp"
APPLIER_SRC="${SELF_DIR}/blkdelta_apply"
APPLIER_TMP="/data/local/tmp/oww_blkdelta_apply"

V031_SYS_SHA="32763cb766100a1f1dafe24120d5c685006c0bdff80acab7b1f8dcd7ba0753a7"
V032_SYS_SHA="355a901ed8e59072df2420e398b0b2d837328e41b7f8d1de2cb98a22b24014b6"
V033_SYS_SHA="18a728afcae1bc8b145c59cd0cc8f6efa944ed947fb3e73efcf8a50d75e026c0"
V031_SEXT_SHA="a4a94053833af678652392638f72b38ee09dbe610b8add2d36ef71ac12fc151e"
V032_SEXT_SHA="9c7222f976170a1daef3e42ba659e7426f50914b476c8c07e03adcaf8261cf26"
V033_SEXT_SHA="871bd2ded9b3b6d89a77e34d247a21e33148ff5fa38619f9c8ec3b8bfe275229"
V031_PROD_SHA="0e27b3d101d06ea9db81114edec09821618301d046ba85ee88e370eac6ab0628"
V032_PROD_SHA="79e798432427af99a4085c66fa4da420aa0e19c76b50b8763cc0c8adf001dad8"
V033_PROD_SHA="b0af90f31e4499a3356d806cfd70f2bf03cd0f36e5dd568a485122ee1c26b4fe"

if [ ! -f "$PATCH_31_33" ] || [ ! -f "$PATCH_32_33" ] || [ ! -f "$APPLIER_SRC" ]; then
    echo "[ERROR] Missing delta files or blkdelta_apply in ${SELF_DIR}" >&2
    exit 1
fi

# 1. Auto-discover existing A.319 v0.3.1 / v0.3.2 / v0.3.3 directory on watch
TARGET_DIR=""
for cand in \
    /sdcard/oww251_a319_stage2_v0.3.1 \
    /sdcard/Download/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/Download/oww251_a319_stage2_v0.3.1 \
    /sdcard/oww251_a319_stage2_v0.3.2 \
    /sdcard/Download/oww251_a319_stage2_v0.3.2 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.2 \
    /sdcard/oww251_a319_stage2_v0.3.3 \
    /sdcard/Download/oww251_a319_stage2_v0.3.3; do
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
           grep -qE 'oww251-a319-stage2-v0\.3\.(1|2|3)' "${cand}/MANIFEST.env" 2>/dev/null; then
            TARGET_DIR="$cand"
            break
        fi
    done
fi

if [ -z "$TARGET_DIR" ]; then
    echo "[ERROR] Cannot find existing oww251_a319_stage2_v0.3.1/v0.3.2 folder on /sdcard!" >&2
    echo "        Please keep your extracted A.319 folder on /sdcard." >&2
    exit 1
fi

echo "========================================================================"
echo " OWW251 A.319 Dual-Base Patcher: v0.3.1 / v0.3.2 -> v0.3.3"
echo " Target folder: ${TARGET_DIR}"
echo "========================================================================"

# 2. Validate current images BEFORE wiping active DSU
echo "[INFO] Detecting current system.img version (SHA-256)..."
CUR_SHA="$(sha256sum "${TARGET_DIR}/system.img" | awk '{print $1}')"
echo "[INFO] Current system.img SHA-256: ${CUR_SHA}"

PATCH_TO_APPLY=""
BASE_LABEL=""
if [ "$CUR_SHA" = "$V033_SYS_SHA" ]; then
    echo "[PASS] system.img is already at A.319 v0.3.3; skipping delta apply."
elif [ "$CUR_SHA" = "$V032_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_32_33"
    BASE_LABEL="v0.3.2"
elif [ "$CUR_SHA" = "$V031_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_31_33"
    BASE_LABEL="v0.3.1"
else
    echo "[ERROR] Unsupported system.img SHA-256: ${CUR_SHA}" >&2
    echo "        Expected A.319 v0.3.1: ${V031_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.2: ${V032_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.3: ${V033_SYS_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

SEXT_SHA="$(sha256sum "${TARGET_DIR}/system_ext.img" | awk '{print $1}')"
if [ "$SEXT_SHA" != "$V031_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V032_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V033_SEXT_SHA" ]; then
    echo "[ERROR] Unsupported system_ext.img SHA-256: ${SEXT_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

PROD_SHA="$(sha256sum "${TARGET_DIR}/product.img" | awk '{print $1}')"
if [ "$PROD_SHA" != "$V031_PROD_SHA" ] && [ "$PROD_SHA" != "$V032_PROD_SHA" ] && [ "$PROD_SHA" != "$V033_PROD_SHA" ]; then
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

    echo "[INFO] Applying fast delta (A.319 ${BASE_LABEL} -> v0.3.3)..."
    "$APPLIER_TMP" "${TARGET_DIR}/system.img" "$PATCH_TO_APPLY" "${TARGET_DIR}/system.img"
    rm -f "$APPLIER_TMP" 2>/dev/null || true
fi

# 3. Update SHA256SUMS.txt, MANIFEST.env, and install.sh in target folder
cat > "${TARGET_DIR}/SHA256SUMS.txt" <<EOF
${V033_SYS_SHA}  system.img
${SEXT_SHA}  system_ext.img
${PROD_SHA}  product.img
EOF

cat > "${TARGET_DIR}/MANIFEST.env" <<EOF
DONOR=oppo-watch-x2-cn-oww251-11-a.319
TARGET=sm-l705f-l705fxxs3bzf4
VERSION=oww251-a319-stage2-v0.3.3
MILESTONE=STAGE2_COLOROS17_A319_FULL_HARDWARE_BEZEL_OTA_BAKASU_MTMANAGER_AUTOHWLOG_SENSORHUB_FUSIONLIGHT_WIFIP2P_MULTILINK_DM_CONNECTABLE_BB15_ADV
STATUS=STAGE2_A319_V033_INCREMENTAL_PATCHED
FORMAT=erofs-lz4hc-9+avb-hashtree-sha256-fec2-rsa4096
SYSTEM_BYTES=1696124928
SYSTEM_EXT_BYTES=63705088
PRODUCT_BYTES=70180864
EOF

if [ -f "${SELF_DIR}/install.sh" ]; then
    cp "${SELF_DIR}/install.sh" "${TARGET_DIR}/install.sh"
fi

echo ""
echo "[PASS] system.img patched to A.319 v0.3.3 (Connectable 0000bb15 BLE adv + TouchTransferWF cmd=166 fix)!"
echo "[INFO] Now installing patched A.319 v0.3.3 DSU via ${TARGET_DIR}/install.sh ..."
echo ""

/system/bin/sh "${TARGET_DIR}/install.sh"
