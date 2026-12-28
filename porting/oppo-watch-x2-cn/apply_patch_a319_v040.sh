#!/system/bin/sh
# =============================================================================
# One-Tap Zero-Argument 9-Base ZERO-WIPE Incremental Patcher:
#   OWW251 A.319 v0.3.1 .. v0.3.9 -> v0.4.0
#
# Preserves userdata_gsi (pairing, apps, settings, watchfaces) by default when
# an existing DSU is detected, replacing ONLY system_gsi via
# `gsi_tool create-partition --install-dir /data/gsi/dsu/ --partition-name system`.
# Pass `--wipe` ONLY if you intentionally want a clean userdata wipe.
#
# New in A.319 v0.4.0 (ColorOS 17.0.0 Watch 8.0):
#   - SELinux & Crash Fixes: Stage-2 permissive coverage + explicit dmabuf/wakeup/
#     TSP/vibrator/lmvibrator rules + dynamic ARM32 JNI .so extraction across ALL
#     /system/reserve/*/*.apk (fixes HeySports, HeyEcg, HeyHealthAssessment,
#     HeyResearch, HeyStress, 3rd-party/WebView/permission crashes).
#   - True Screen-Off, S2R & Charging: backlight=0 before DRM ACTIVE=0 + connector
#     DPMS OFF/ON + ZTM730 TSP power-gate + opt-in /cache/.gw_want_boot_logcat.
#   - Vibrator & Samsung Bezel Haptics: HIDL vendor.oppo.hardware.lmvibrator@1.0
#     -> CS40L26 ISehVibrator/IVibrator, lazy gw_bezel_touch only in TOUCH mode,
#     speed-aware CS40L26 bezel detent haptics + WatchBezelTune v4.
#   - Sensors, ECG, PPG, HR, Android BT & NFC: 2-sample ECG batches + virtual OPPO
#     PPG raw (0x110a9/ab/ae), fixed ISemSensorServices arg order, HR state=3,
#     Android BLE 0xaa18 subscribe/handoff, NFC pvdd=3.
#   - Pre-installed WatchEngMenu.apk ("工程菜单") + WatchLogRecorder.apk ("日志录制").
#
# Usage on watch (no arguments needed; run from stock Samsung One UI Watch):
#   sh /sdcard/oww251_a319_patch_v040/apply_patch.sh
# Optional clean wipe:
#   sh /sdcard/oww251_a319_patch_v040/apply_patch.sh --wipe
# =============================================================================
set -eu

export PATH=/system/bin:/vendor/bin:/data/adb/ksu/bin:/data/adb/ap/bin:/data/adb/magisk:/sbin:/usr/bin:/bin
unset LD_LIBRARY_PATH

FORCE_WIPE=0
for arg in "$@"; do
    case "$arg" in
        --wipe) FORCE_WIPE=1 ;;
        -h|--help)
            echo "Usage: sh $0 [--wipe]"
            echo "  Default: preserves existing DSU userdata_gsi (only replaces system_gsi)."
            echo "  --wipe : wipes existing DSU + userdata_gsi and runs fresh install.sh."
            exit 0
            ;;
        *)
            echo "[ERROR] Unknown argument: $arg (use --wipe for a clean wipe)" >&2
            exit 2
            ;;
    esac
done

SELF_DIR="$(cd "$(dirname "$0")" && pwd)"
SELF_ABS="${SELF_DIR}/$(basename "$0")"

if [ "$(id -u)" -ne 0 ]; then
    echo "[INFO] Requesting root via su..."
    if [ "$FORCE_WIPE" -eq 1 ]; then
        exec su -c "/system/bin/sh '${SELF_ABS}' --wipe"
    else
        exec su -c "/system/bin/sh '${SELF_ABS}'"
    fi
fi

# Never run inside an active DSU; user must run from stock SM-L705F One UI Watch.
GSI_STAT="$(gsi_tool status 2>&1 || true)"
echo "[INFO] Current gsi_tool status: ${GSI_STAT}"
if echo "$GSI_STAT" | grep -qi "running"; then
    echo "[ERROR] Currently booted inside DSU! Please reboot back to stock Samsung One UI Watch first." >&2
    exit 1
fi

PATCH_31_40="${SELF_DIR}/system_a319_v031_to_v040.bdp"
PATCH_32_40="${SELF_DIR}/system_a319_v032_to_v040.bdp"
PATCH_33_40="${SELF_DIR}/system_a319_v033_to_v040.bdp"
PATCH_34_40="${SELF_DIR}/system_a319_v034_to_v040.bdp"
PATCH_35_40="${SELF_DIR}/system_a319_v035_to_v040.bdp"
PATCH_36_40="${SELF_DIR}/system_a319_v036_to_v040.bdp"
PATCH_37_40="${SELF_DIR}/system_a319_v037_to_v040.bdp"
PATCH_38_40="${SELF_DIR}/system_a319_v038_to_v040.bdp"
PATCH_39_40="${SELF_DIR}/system_a319_v039_to_v040.bdp"
APPLIER_SRC="${SELF_DIR}/blkdelta_apply"
APPLIER_TMP="/data/local/tmp/oww_blkdelta_apply"

V031_SYS_SHA="32763cb766100a1f1dafe24120d5c685006c0bdff80acab7b1f8dcd7ba0753a7"
V032_SYS_SHA="355a901ed8e59072df2420e398b0b2d837328e41b7f8d1de2cb98a22b24014b6"
V033_SYS_SHA="18a728afcae1bc8b145c59cd0cc8f6efa944ed947fb3e73efcf8a50d75e026c0"
V034_SYS_SHA="fcfbd79c57ad3af4ba90ff1ffaf51639398aaef36a51bb2538349806003f32d4"
V035_SYS_SHA="7625e4ce1a2eeeba4ca8f549c71e6d843d312d729e81a7703c51a869111f5322"
V036_SYS_SHA="d325e03c528072890c7823c0f5ff5d0b61325d555a11ac23afa1277b8e5db089"
V037_SYS_SHA="1c305c1ebb84471bfa0295f0d9fcd649b36bece5fbe489c785bacd1c136833d9"
V038_SYS_SHA="54fe7ea8a7881112f33613a9c3e805e43e63abb6cb84e7d39c96ae0aad025bc1"
V039_SYS_SHA="747061eef1ee49f094e0fc48b309dc144f60288df336257b7712b67ed13cb26e"
V040_SYS_SHA="eaea6ef3c7888ad5b460c5510bcb241a93e7517a29e8bc664eabb4c12712e266"

V031_SEXT_SHA="a4a94053833af678652392638f72b38ee09dbe610b8add2d36ef71ac12fc151e"
V032_SEXT_SHA="9c7222f976170a1daef3e42ba659e7426f50914b476c8c07e03adcaf8261cf26"
V033_SEXT_SHA="871bd2ded9b3b6d89a77e34d247a21e33148ff5fa38619f9c8ec3b8bfe275229"
V034_SEXT_SHA="33ca4b57d078bfa89d5e70d62a497b14e4796912e10fda757e0f74c88d75b621"
V035_SEXT_SHA="378e21fc3e47d88d0871eaf5b43b9878e3be71820e77b14e84b5babed7bed5ac"
V036_SEXT_SHA="86c750cfe533ed0f60790c3a1ad102edcf19a19f9ac1bbdc62b5cf5b8dd7992a"
V037_SEXT_SHA="1a3b208859428a5155e4e1c15db9eabc979e8ef78c5b7ea48d9d4cea4b5fce16"
V038_SEXT_SHA="00c803394a7d441a02ca81440ac0ab642a3debe3a1eca3270d2430643ea16826"
V039_SEXT_SHA="5ea4c32891f2fc8cea79e0ed29933419ac223427d4f249d42c6b0484ff147d1a"
V040_SEXT_SHA="114a843e7b52646465beceb5fc419f1c94d977fc852a4c921884a486d9e95da1"

V031_PROD_SHA="0e27b3d101d06ea9db81114edec09821618301d046ba85ee88e370eac6ab0628"
V032_PROD_SHA="79e798432427af99a4085c66fa4da420aa0e19c76b50b8763cc0c8adf001dad8"
V033_PROD_SHA="b0af90f31e4499a3356d806cfd70f2bf03cd0f36e5dd568a485122ee1c26b4fe"
V034_PROD_SHA="43bfb8e3f5b9da97427b875e0cc54064ca682fc092b25bd30f98b968d3e397e1"
V035_PROD_SHA="4b04df2e04bf718195883d38d4e9d9be6560b22983ea9388bd7d3501c42f33a4"
V036_PROD_SHA="814292af7f36122c6ae9a92c9259674959dd1e35248fba17855ac843c647a991"
V037_PROD_SHA="4324fa4f81ab7c32393a788ec5aa4d97e631b9c026c2ee2568a4b2c08d3b7b3c"
V038_PROD_SHA="680c8d0c36bbdd48f8d3b99174f12ea0707fb662a5bc48fd66600567e9de70f1"
V039_PROD_SHA="2744cde2e8a99872d04145b0293eaa6d6aed88c8b4c47d951412b869fe8268df"
V040_PROD_SHA="49dfd2705fc7d8ead71bfd92dc25e1f431eceb967970d3bc4a93766051151dc4"

V040_SYS_BYTES="1741619200"
V040_SEXT_BYTES="63705088"
V040_PROD_BYTES="70180864"

if [ ! -f "$PATCH_31_40" ] || [ ! -f "$PATCH_32_40" ] || [ ! -f "$PATCH_33_40" ] || \
   [ ! -f "$PATCH_34_40" ] || [ ! -f "$PATCH_35_40" ] || [ ! -f "$PATCH_36_40" ] || \
   [ ! -f "$PATCH_37_40" ] || [ ! -f "$PATCH_38_40" ] || [ ! -f "$PATCH_39_40" ] || \
   [ ! -f "$APPLIER_SRC" ]; then
    echo "[ERROR] Missing delta files or blkdelta_apply in ${SELF_DIR}" >&2
    exit 1
fi

# 1. Auto-discover existing A.319 v0.3.1..v0.4.0 directory on watch
TARGET_DIR=""
for cand in \
    /sdcard/oww251_a319_stage2_v0.4.0 \
    /sdcard/Download/oww251_a319_stage2_v0.4.0 \
    /storage/emulated/0/oww251_a319_stage2_v0.4.0 \
    /sdcard/oww251_a319_stage2_v0.3.9 \
    /sdcard/Download/oww251_a319_stage2_v0.3.9 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.9 \
    /sdcard/oww251_a319_stage2_v0.3.8 \
    /sdcard/Download/oww251_a319_stage2_v0.3.8 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.8 \
    /sdcard/oww251_a319_stage2_v0.3.7 \
    /sdcard/Download/oww251_a319_stage2_v0.3.7 \
    /storage/emulated/0/oww251_a319_stage2_v0.3.7 \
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
           grep -qE 'oww251-a319-stage2-v0\.(3\.[1-9]|4\.0)' "${cand}/MANIFEST.env" 2>/dev/null; then
            TARGET_DIR="$cand"
            break
        fi
    done
fi

if [ -z "$TARGET_DIR" ]; then
    echo "[ERROR] Cannot find existing oww251_a319_stage2_v0.3.1..v0.3.9 folder on /sdcard!" >&2
    echo "        Please keep your extracted A.319 folder on /sdcard." >&2
    exit 1
fi

# Determine whether we can perform a ZERO-WIPE in-place system_gsi update
HAS_EXISTING_DSU=0
if echo "$GSI_STAT" | grep -qiE "installed|enabled|disabled"; then
    HAS_EXISTING_DSU=1
fi
KEEP_USERDATA=0
if [ "$HAS_EXISTING_DSU" -eq 1 ] && [ "$FORCE_WIPE" -eq 0 ]; then
    KEEP_USERDATA=1
fi

echo "========================================================================"
echo " OWW251 A.319 9-Base Patcher: v0.3.1..v0.3.9 -> v0.4.0"
echo " Target folder: ${TARGET_DIR}"
if [ "$KEEP_USERDATA" -eq 1 ]; then
    echo " Install mode : ZERO-WIPE (keeps userdata_gsi: pairing/apps/settings intact!)"
elif [ "$FORCE_WIPE" -eq 1 ]; then
    echo " Install mode : CLEAN WIPE (--wipe requested; recreating userdata_gsi)"
else
    echo " Install mode : FRESH INSTALL (no existing DSU detected)"
fi
echo "========================================================================"

# 2. Validate current images BEFORE modifying anything
echo "[INFO] Detecting current system.img version (SHA-256)..."
CUR_SHA="$(sha256sum "${TARGET_DIR}/system.img" | awk '{print $1}')"
echo "[INFO] Current system.img SHA-256: ${CUR_SHA}"

PATCH_TO_APPLY=""
BASE_LABEL=""
if [ "$CUR_SHA" = "$V040_SYS_SHA" ]; then
    echo "[PASS] system.img is already at A.319 v0.4.0; skipping delta apply."
elif [ "$CUR_SHA" = "$V039_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_39_40"
    BASE_LABEL="v0.3.9"
elif [ "$CUR_SHA" = "$V038_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_38_40"
    BASE_LABEL="v0.3.8"
elif [ "$CUR_SHA" = "$V037_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_37_40"
    BASE_LABEL="v0.3.7"
elif [ "$CUR_SHA" = "$V036_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_36_40"
    BASE_LABEL="v0.3.6"
elif [ "$CUR_SHA" = "$V035_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_35_40"
    BASE_LABEL="v0.3.5"
elif [ "$CUR_SHA" = "$V034_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_34_40"
    BASE_LABEL="v0.3.4"
elif [ "$CUR_SHA" = "$V033_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_33_40"
    BASE_LABEL="v0.3.3"
elif [ "$CUR_SHA" = "$V032_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_32_40"
    BASE_LABEL="v0.3.2"
elif [ "$CUR_SHA" = "$V031_SYS_SHA" ]; then
    PATCH_TO_APPLY="$PATCH_31_40"
    BASE_LABEL="v0.3.1"
else
    echo "[ERROR] Unsupported system.img SHA-256: ${CUR_SHA}" >&2
    echo "        Expected A.319 v0.3.1..v0.4.0 system.img." >&2
    echo "[INFO] Existing DSU installation & userdata were NOT modified." >&2
    exit 1
fi

SEXT_SHA="$(sha256sum "${TARGET_DIR}/system_ext.img" | awk '{print $1}')"
if [ "$SEXT_SHA" != "$V031_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V032_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V033_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V034_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V035_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V036_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V037_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V038_SEXT_SHA" ] && \
   [ "$SEXT_SHA" != "$V039_SEXT_SHA" ] && [ "$SEXT_SHA" != "$V040_SEXT_SHA" ]; then
    echo "[ERROR] Unsupported system_ext.img SHA-256: ${SEXT_SHA}" >&2
    echo "[INFO] Existing DSU installation & userdata were NOT modified." >&2
    exit 1
fi

PROD_SHA="$(sha256sum "${TARGET_DIR}/product.img" | awk '{print $1}')"
if [ "$PROD_SHA" != "$V031_PROD_SHA" ] && [ "$PROD_SHA" != "$V032_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V033_PROD_SHA" ] && [ "$PROD_SHA" != "$V034_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V035_PROD_SHA" ] && [ "$PROD_SHA" != "$V036_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V037_PROD_SHA" ] && [ "$PROD_SHA" != "$V038_PROD_SHA" ] && \
   [ "$PROD_SHA" != "$V039_PROD_SHA" ] && [ "$PROD_SHA" != "$V040_PROD_SHA" ]; then
    echo "[ERROR] Unsupported product.img SHA-256: ${PROD_SHA}" >&2
    echo "[INFO] Existing DSU installation & userdata were NOT modified." >&2
    exit 1
fi

# Stage helpers
for helper in reboot_to_dsu.sh skip_oobe.sh grab_hw_touch_logs.sh; do
    if [ -f "${SELF_DIR}/${helper}" ]; then
        cp "${SELF_DIR}/${helper}" "${TARGET_DIR}/${helper}" 2>/dev/null || true
        cp "${SELF_DIR}/${helper}" "/sdcard/${helper}" 2>/dev/null || true
    fi
done

# Only wipe existing DSU if user explicitly passed --wipe (NEVER silently wipe userdata_gsi!)
gsi_tool cancel 2>/dev/null || true
if [ "$FORCE_WIPE" -eq 1 ]; then
    echo "[INFO] --wipe specified: clearing prior DSU + userdata_gsi..."
    gsi_tool wipe 2>/dev/null || true
fi

ORIG_ENFORCE="$(getenforce 2>/dev/null || echo Unknown)"
cleanup() {
    rm -f "$APPLIER_TMP" 2>/dev/null || true
    if [ "$ORIG_ENFORCE" = "Enforcing" ]; then
        setenforce 1 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

if [ -n "$PATCH_TO_APPLY" ]; then
    AVAIL_KB="$(df -Pk "$TARGET_DIR" 2>/dev/null | awk 'NR==2 {print $4}' || echo 0)"
    case "${AVAIL_KB:-}" in
        ''|*[!0-9]*) AVAIL_KB=0 ;;
    esac
    if [ "$AVAIL_KB" -gt 0 ] && [ "$AVAIL_KB" -lt 1900000 ]; then
        echo "[ERROR] Not enough free space in ${TARGET_DIR}: $((AVAIL_KB / 1024)) MiB free, need >= 1860 MiB." >&2
        echo "        Your existing DSU & userdata_gsi were NOT touched." >&2
        echo "        Free ~1.9 GiB on /sdcard (e.g. delete old .7z/.zip files) and re-run," >&2
        echo "        OR run with --wipe if you want to erase userdata_gsi first." >&2
        exit 1
    fi

    cp "$APPLIER_SRC" "$APPLIER_TMP"
    chmod 0755 "$APPLIER_TMP"

    echo "[INFO] Applying fast delta (A.319 ${BASE_LABEL} -> v0.4.0)..."
    "$APPLIER_TMP" "${TARGET_DIR}/system.img" "$PATCH_TO_APPLY" "${TARGET_DIR}/system.img"
    rm -f "$APPLIER_TMP" 2>/dev/null || true

    NEW_SHA="$(sha256sum "${TARGET_DIR}/system.img" | awk '{print $1}')"
    if [ "$NEW_SHA" != "$V040_SYS_SHA" ]; then
        echo "[ERROR] Patched system.img SHA-256 mismatch: ${NEW_SHA} != ${V040_SYS_SHA}" >&2
        echo "        Your existing DSU & userdata_gsi were NOT modified." >&2
        exit 1
    fi
fi

# 3. Update SHA256SUMS.txt, MANIFEST.env, and install.sh in target folder
cat > "${TARGET_DIR}/SHA256SUMS.txt" <<EOF
${V040_SYS_SHA}  system.img
${SEXT_SHA}  system_ext.img
${PROD_SHA}  product.img
EOF

cat > "${TARGET_DIR}/MANIFEST.env" <<EOF
DONOR=oppo-watch-x2-cn-oww251-11-a.319
TARGET=sm-l705f-l705fxxs3bzf4
VERSION=oww251-a319-stage2-v0.4.0
MILESTONE=STAGE2_COLOROS17_A319_TRUESCREENOFF_S2R_LMVIBRATOR_BEZELHAPTIC_TOUCH_HR_ECG2S_PPG_ANDROIDBT_NFC_LOGRECORDER_ENGMENU
STATUS=STAGE2_A319_V040_INCREMENTAL_PATCHED
FORMAT=erofs-lz4hc-9+avb-hashtree-sha256-fec2-rsa4096
SYSTEM_BYTES=${V040_SYS_BYTES}
SYSTEM_EXT_BYTES=${V040_SEXT_BYTES}
PRODUCT_BYTES=${V040_PROD_BYTES}
EOF

if [ -f "${SELF_DIR}/install.sh" ]; then
    cp "${SELF_DIR}/install.sh" "${TARGET_DIR}/install.sh"
fi

echo ""
echo "[PASS] system.img verified at A.319 v0.4.0!"

# 4. Install into DSU: ZERO-WIPE in-place system_gsi replacement when existing DSU is present!
if [ "$KEEP_USERDATA" -eq 1 ]; then
    SYS_BYTES="$(stat -c%s "${TARGET_DIR}/system.img" | tr -d '[:space:]')"
    echo "[INFO] Performing ZERO-WIPE in-place update of system_gsi (${SYS_BYTES} bytes)..."
    echo "[INFO] userdata_gsi, system_ext_gsi, and product_gsi will NOT be erased!"

    CUR_CTX="$(cat /proc/self/attr/current 2>/dev/null | tr -d '\0' || id -Z 2>/dev/null || echo unknown)"
    CUR_DOM="$(echo "$CUR_CTX" | sed -n 's/^[^:]*:[^:]*:\([^:]*\):.*/\1/p')"
    [ -n "$CUR_DOM" ] || CUR_DOM="su"
    echo "[INFO] SELinux=${ORIG_ENFORCE} domain=${CUR_DOM}"

    if [ "$ORIG_ENFORCE" = "Enforcing" ]; then
        echo "[INFO] Setting SELinux Permissive temporarily for gsid Binder FD..."
        setenforce 0 2>/dev/null || true
    fi
    NOW_ENFORCE="$(getenforce 2>/dev/null || echo Unknown)"
    if [ "$NOW_ENFORCE" = "Enforcing" ]; then
        echo "[INFO] SELinux stayed Enforcing; injecting live gsid Binder-FD policy..."
        RULES="allow gsid $CUR_DOM fd use; allow gsid $CUR_DOM fifo_file { read getattr ioctl }; allow gsid fuse file { read getattr ioctl }; allow gsid media_rw_data_file file { read getattr ioctl }; allow gsid shell_data_file file { read getattr ioctl }; allow gsid sdcardfs file { read getattr ioctl }; allow gsid vfat file { read getattr ioctl }; allow gsid tmpfs file { read getattr ioctl }; allow $CUR_DOM gsid binder { call transfer }; allow gsid $CUR_DOM binder { call transfer }"
        for tool in /data/adb/ksud /data/adb/ksu/bin/ksud /data/adb/apd /data/adb/ap/bin/magiskpolicy /system/bin/ksud /vendor/bin/ksud; do
            if [ -x "$tool" ]; then
                case "$(basename "$tool")" in
                    ksud|apd) "$tool" sepolicy patch "$RULES" && break || true ;;
                    magiskpolicy) "$tool" --live "$RULES" && break || true ;;
                esac
            fi
        done
    fi

    if ! gsi_tool create-partition \
            --install-dir /data/gsi/dsu/ \
            --partition-name system \
            --size "$SYS_BYTES" < "${TARGET_DIR}/system.img"; then
        echo "" >&2
        echo "[ERROR] Zero-wipe system_gsi replacement failed (likely insufficient free /data space for gsid precheck)!" >&2
        echo "[SAFE]  Your userdata_gsi was NOT wiped! system.img on /sdcard is already patched to v0.4.0." >&2
        echo "[HINT]  Option A (keep all data): free ~1.9 GiB on /sdcard (delete old .zip/.7z) and re-run this script." >&2
        echo "[HINT]  Option B (clean wipe)   : run 'sh ${SELF_ABS} --wipe'." >&2
        exit 1
    fi

    echo "[INFO] Confirming single-boot (one-shot) safety mode..."
    gsi_tool enable --single-boot 2>/dev/null || true
    echo ""
    echo "========================================================================"
    echo "[SUCCESS] ZERO-WIPE update to A.319 v0.4.0 complete!"
    echo "          userdata_gsi (pairing, apps, watchfaces, settings) PRESERVED!"
    echo "Final gsi_tool status:"
    gsi_tool status || true
    echo ""
    echo "NEXT STEPS:"
    echo "  1. Keep watch on charger (>= 50% battery) and run: reboot"
    echo "  2. If anything goes wrong, hold Home+Back (~10s) to return to stock."
    echo "========================================================================"
    exit 0
fi

echo "[INFO] Running full DSU install via ${TARGET_DIR}/install.sh ..."
/system/bin/sh "${TARGET_DIR}/install.sh"
