#!/usr/bin/env bash
# Reproducible source-only builder for WatchLogRecorder.apk ("日志录制" Wear app).
# Zero binaries are committed to git; generates crisp 192x192 circular REC/telemetry icon +
# compiles Java/DEX + aligns + signs v1/v2 APK on demand.
#
# Usage:
#   ./build_apk.sh --out /path/to/WatchLogRecorder.apk [--keystore /path/to/watchback.jks]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_APK=""
KEYSTORE=""

while [ $# -gt 0 ]; do
    case "$1" in
        --out)      OUT_APK="$2"; shift 2 ;;
        --keystore) KEYSTORE="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

if [ -z "$OUT_APK" ]; then
    echo "Usage: $0 --out <WatchLogRecorder.apk> [--keystore <keystore.jks>]" >&2
    exit 2
fi

SDK_BT=""
for cand in \
    /opt/android-sdk/build-tools/34.0.0 \
    /opt/android-sdk/build-tools/33.0.2 \
    /opt/android-sdk/build-tools/35.0.0; do
    if [ -x "$cand/aapt2" ] && [ -x "$cand/apksigner" ] && [ -x "$cand/zipalign" ]; then
        SDK_BT="$cand"
        break
    fi
done
if [ -z "$SDK_BT" ]; then
    echo "[ERROR] Missing Android SDK build-tools (aapt2/zipalign/apksigner)" >&2
    exit 1
fi

D8_BIN=""
for cand in \
    /opt/android-sdk/cmdline-tools/latest/bin/d8 \
    "$SDK_BT/d8" \
    /home/antigravity/twrp_build/src/prebuilts/sdk/tools/linux/bin/d8; do
    if [ -x "$cand" ]; then
        D8_BIN="$cand"
        break
    fi
done

ANDROID_JAR=""
for cand in \
    /opt/android-sdk/platforms/android-34/android.jar \
    /opt/android-sdk/platforms/android-35/android.jar \
    /home/antigravity/twrp_build/src/prebuilts/sdk/29/public/android.jar; do
    if [ -f "$cand" ]; then
        ANDROID_JAR="$cand"
        break
    fi
done
if [ -z "$ANDROID_JAR" ] || [ -z "$D8_BIN" ]; then
    echo "[ERROR] Missing android.jar or d8" >&2
    exit 1
fi

WORK="$(mktemp -d /tmp/watchlogrec_build.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/res/mipmap-xxxhdpi" "$WORK/compiled" "$WORK/gen" "$WORK/classes" "$WORK/dex"
cp -r "$SCRIPT_DIR/res/"* "$WORK/res/"

# Generate crisp 192x192 circular launcher icon: dark dial + crimson REC ring & center dot + log bars
python3 - "$WORK/res/mipmap-xxxhdpi/ic_launcher.png" <<'PY'
import math, struct, sys, zlib

W = H = 192
cx = cy = W / 2.0
raw = bytearray()

for y in range(H):
    raw.append(0)
    for x in range(W):
        px, py = x + 0.5, y + 0.5
        dx, dy = px - cx, py - cy
        r = math.hypot(dx, dy)
        if r > 94.0:
            raw.extend((0, 0, 0, 0))
            continue
        alpha = max(0.0, min(1.0, 94.0 - r))
        t = y / float(H)
        br = 15.0 + 12.0 * (1.0 - t)
        bg = 20.0 + 16.0 * (1.0 - t)
        bb = 30.0 + 22.0 * (1.0 - t)

        # Outer crimson recording ring (r=74, thickness=11)
        ring = max(0.0, min(1.0, (5.8 - abs(r - 74.0)) / 1.8))
        br = br * (1 - ring) + 239 * ring
        bg = bg * (1 - ring) + 68 * ring
        bb = bb * (1 - ring) + 68 * ring

        # Bright crimson REC dot in upper center (cx, cy - 22, r=20)
        dot_r = math.hypot(px - cx, py - (cy - 22.0))
        dot = max(0.0, min(1.0, (20.5 - dot_r) / 1.8))
        br = br * (1 - dot) + 248 * dot
        bg = bg * (1 - dot) + 70 * dot
        bb = bb * (1 - dot) + 70 * dot

        # Three crisp cyan/white log lines in lower center
        for idx, (ly, half_w) in enumerate(((112.0, 36.0), (128.0, 28.0), (144.0, 20.0))):
            if abs(px - cx) <= half_w and abs(py - ly) <= 4.2:
                bar = max(0.0, min(1.0, (4.2 - abs(py - ly)) / 1.4))
                c_r, c_g, c_b = (56, 189, 248) if idx == 0 else (226, 232, 240)
                br = br * (1 - bar) + c_r * bar
                bg = bg * (1 - bar) + c_g * bar
                bb = bb * (1 - bar) + c_b * bar

        raw.extend((int(br), int(bg), int(bb), int(round(alpha * 255))))

def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

ihdr = struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
with open(sys.argv[1], "wb") as fp:
    fp.write(png)
PY

"$SDK_BT/aapt2" compile --dir "$WORK/res" -o "$WORK/compiled/res.zip"
"$SDK_BT/aapt2" link \
    -I "$ANDROID_JAR" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    --java "$WORK/gen" \
    --min-sdk-version 26 \
    --target-sdk-version 30 \
    -o "$WORK/base.apk" \
    "$WORK/compiled/res.zip"

javac -source 8 -target 8 -encoding UTF-8 \
    -bootclasspath "$ANDROID_JAR" \
    -d "$WORK/classes" \
    "$WORK/gen/com/gwadvanced/logrecorder/R.java" \
    "$SCRIPT_DIR/src/com/gwadvanced/logrecorder/"*.java

CLASS_FILES=()
while IFS= read -r -d '' f; do
    CLASS_FILES+=("$f")
done < <(find "$WORK/classes" -name '*.class' -print0)

"$D8_BIN" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" "${CLASS_FILES[@]}"

cp "$WORK/base.apk" "$WORK/unsigned.apk"
(cd "$WORK/dex" && zip -q "$WORK/unsigned.apk" classes.dex)
"$SDK_BT/zipalign" -f -p 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"

if [ -z "$KEYSTORE" ]; then
    KEYSTORE="$WORK/watchback.jks"
fi
if [ ! -f "$KEYSTORE" ]; then
    mkdir -p "$(dirname "$KEYSTORE")"
    keytool -genkeypair -noprompt \
        -keystore "$KEYSTORE" \
        -alias watchback \
        -keyalg RSA -keysize 2048 -validity 10000 \
        -storepass watchback -keypass watchback \
        -dname "CN=WatchBackKey, O=GWAdvanced, C=CN" >/dev/null 2>&1
fi

mkdir -p "$(dirname "$OUT_APK")"
"$SDK_BT/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias watchback \
    --ks-pass pass:watchback \
    --key-pass pass:watchback \
    --v1-signing-enabled true \
    --v2-signing-enabled true \
    --out "$OUT_APK" \
    "$WORK/aligned.apk"

"$SDK_BT/apksigner" verify --verbose "$OUT_APK" >/dev/null
echo "[PASS] Built & verified signed APK: $OUT_APK ($(stat -c%s "$OUT_APK") B, sha256=$(sha256sum "$OUT_APK" | awk '{print $1}'))"
