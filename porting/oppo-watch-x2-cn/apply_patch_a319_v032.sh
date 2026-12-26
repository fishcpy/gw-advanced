#!/system/bin/sh
# =============================================================================
# One-Tap Zero-Argument Incremental Patcher: OWW251 A.319 v0.3.1 -> v0.3.2
#
# Fixes A.319 (ColorOS 17.0.0 Watch 8.0) Bluetooth / HeyTap Health pairing:
#   - Adds /system/etc/permissions/android.hardware.wifi.direct.xml so
#     SystemServer publishes wifip2p (SM-L705F vendor only declares
#     sem.hardware.wifi.direct), fixing the 3-second HeyAccessory
#     WifiP2pDisableState -> WearP2PManager.enableP2p(false) NPE crash loop.
#   - Swallows pre-handoff 0000bb15 DM_WORK_MODE(35) in libbluetooth_shim.c
#     so it never leaks into A.319 HeyDeviceCompanion PeerDeviceInfoHandler.
#   - Bridges A.319 ColorOS 17 Multi-Link 5-byte mChannel framing on 0000aa15
#     wear:devicemanager cmd=7/8/35/140 (RX inject in libbluetooth_shim.c +
#     TX strip & 1105->35 / 1118->140 mapping in dccservice_stub.cpp).
#
# Usage on watch (no arguments needed):
#   sh /sdcard/oww251_a319_patch_v032/apply_patch.sh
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

PATCH_31_32="${SELF_DIR}/system_a319_v031_to_v032.bdp"
APPLIER_SRC="${SELF_DIR}/blkdelta_apply"
APPLIER_TMP="/data/local/tmp/oww_blkdelta_apply"

V031_SYS_SHA="32763cb766100a1f1dafe24120d5c685006c0bdff80acab7b1f8dcd7ba0753a7"
V032_SYS_SHA="355a901ed8e59072df2420e398b0b2d837328e41b7f8d1de2cb98a22b24014b6"
V031_SEXT_SHA="a4a94053833af678652392638f72b38ee09dbe610b8add2d36ef71ac12fc151e"
V032_SEXT_SHA="9c7222f976170a1daef3e42ba659e7426f50914b476c8c07e03adcaf8261cf26"
V031_PROD_SHA="0e27b3d101d06ea9db81114edec09821618301d046ba85ee88e370eac6ab0628"
V032_PROD_SHA="79e798432427af99a4085c66fa4da420aa0e19c76b50b8763cc0c8adf001dad8"

if [ ! -f "$PATCH_31_32" ] || [ ! -f "$APPLIER_SRC" ]; then
    echo "[ERROR] Missing system_a319_v031_to_v032.bdp or blkdelta_apply in ${SELF_DIR}" >&2
    exit 1
fi

# 1. Auto-discover existing A.319 v0.3.1 / v0.3.2 directory on watch
TARGET_DIR=""
for cand in \
    /sdcard/oww251_a319_stage2_v0.3.1 \
    /sdcard/Download/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.1 \
    /storage/emulated/0/Download/oww251_a319_stage2_v0.3.1 \
    /sdcard/oww251_a319_stage2_v0.3.2 \
    /sdcard/Download/oww251_a319_stage2_v0.3.2; do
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
           grep -qE 'oww251-a319-stage2-v0\.3\.(1|2)' "${cand}/MANIFEST.env" 2>/dev/null; then
            TARGET_DIR="$cand"
            break
        fi
    done
fi

if [ -z "$TARGET_DIR" ]; then
    echo "[ERROR] Cannot find existing oww251_a319_stage2_v0.3.1 folder on /sdcard!" >&2
    echo "        Please keep your extracted A.319 v0.3.1 folder on /sdcard." >&2
    exit 1
fi

echo "========================================================================"
echo " OWW251 A.319 Incremental Patcher: v0.3.1 -> v0.3.2 (BT Pairing Fix)"
echo " Target folder: ${TARGET_DIR}"
echo "========================================================================"

# 2. Validate current images BEFORE wiping active DSU
echo "[INFO] Detecting current system.img version (SHA-256)..."
CUR_SHA="$(sha256sum "${TARGET_DIR}/system.img" | awk '{print $1}')"
echo "[INFO] Current system.img SHA-256: ${CUR_SHA}"

PATCH_TO_APPLY=""
if [ "$CUR_SHA" = "$V032_SYS_SHA" ]; then
    echo "[PASS] system.img is already at A.319 v0.3.2; skipping delta apply."
elif [ "$CUR_SHA" = "$V031_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_31_32"
else
    echo "[ERROR] Unsupported system.img SHA-256: ${CUR_SHA}" >&2
    echo "        Expected A.319 v0.3.1: ${V031_SYS_SHA}" >&2
    echo "        Or       A.319 v0.3.2: ${V032_SYS_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

SEXT_SHA="$(sha256sum "${TARGET_DIR}/system_ext.img" | awk '{print $1}')"
if [ "$SEXT_SHA" != "$V031_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V032_SEXT_SHA" ]; then
    echo "[ERROR] Unsupported system_ext.img SHA-256: ${SEXT_SHA}" >&2
    echo "[INFO] Existing DSU installation was NOT modified." >&2
    exit 1
fi

PROD_SHA="$(sha256sum "${TARGET_DIR}/product.img" | awk '{print $1}')"
if [ "$PROD_SHA" != "$V031_PROD_SHA" ] && [ "$PROD_SHA" != "$V032_PROD_SHA" ]; then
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

    echo "[INFO] Applying fast delta (A.319 v0.3.1 -> v0.3.2)..."
    "$APPLIER_TMP" "${TARGET_DIR}/system.img" "$PATCH_TO_APPLY" "${TARGET_DIR}/system.img"
    rm -f "$APPLIER_TMP" 2>/dev/null || true
fi

# 3. Update SHA256SUMS.txt, MANIFEST.env, and install.sh in target folder
cat > "${TARGET_DIR}/SHA256SUMS.txt" <<EOF
${V032_SYS_SHA}  system.img
${SEXT_SHA}  system_ext.img
${PROD_SHA}  product.img
EOF

cat > "${TARGET_DIR}/MANIFEST.env" <<EOF
DONOR=oppo-watch-x2-cn-oww251-11-a.319
TARGET=sm-l705f-l705fxxs3bzf4
VERSION=oww251-a319-stage2-v0.3.2
MILESTONE=STAGE2_COLOROS17_A319_FULL_HARDWARE_BEZEL_OTA_BAKASU_MTMANAGER_AUTOHWLOG_SENSORHUB_FUSIONLIGHT_WIFIP2P_MULTILINK_DM
STATUS=STAGE2_A319_V032_INCREMENTAL_PATCHED
FORMAT=erofs-lz4hc-9+avb-hashtree-sha256-fec2-rsa4096
SYSTEM_BYTES=1696116736
SYSTEM_EXT_BYTES=63705088
PRODUCT_BYTES=70180864
EOF

if [ -f "${SELF_DIR}/install.sh" ]; then
    cp "${SELF_DIR}/install.sh" "${TARGET_DIR}/install.sh"
fi

echo ""
echo "[PASS] system.img patched to A.319 v0.3.2 (android.hardware.wifi.direct + A.319 DM_WORK_MODE swallow + 5B Multi-Link mChannel bridge)!"
echo "[INFO] Now installing patched A.319 v0.3.2 DSU via ${TARGET_DIR}/install.sh ..."
echo ""

/system/bin/sh "${TARGET_DIR}/install.sh"
