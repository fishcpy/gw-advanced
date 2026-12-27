#!/usr/bin/env bash
# Reproducible source-only builder for WatchBezelTune.apk ("表圈调节" Wear app).
# Zero binaries are committed to git; generates crisp 192x192 circular right-arc icon +
# compiles Java/DEX + aligns + signs v1/v2 APK on demand.
#
# Usage:
#   ./build_apk.sh --out /path/to/WatchBezelTune.apk [--keystore /path/to/watchback.jks]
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
    echo "Usage: $0 --out <WatchBezelTune.apk> [--keystore <keystore.jks>]" >&2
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

WORK="$(mktemp -d /tmp/watchbezel_build.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/res/mipmap-xxxhdpi" "$WORK/compiled" "$WORK/gen" "$WORK/classes" "$WORK/dex"
cp -r "$SCRIPT_DIR/res/"* "$WORK/res/"

# Generate crisp 192x192 circular launcher icon: dark dial + bright cyan right-semicircle arc + slider dots
python3 - "$WORK/res/mipmap-xxxhdpi/ic_launcher.png" <<'PY'
import math, struct, sys, zlib

W = H = 192
cx = cy = W / 2.0
raw = bytearray()

def dist_seg(px, py, ax, ay, bx, by):
    vx, vy = bx - ax, by - ay
    wx, wy = px - ax, py - ay
    c1 = vx * wx + vy * wy
    if c1 <= 0:
        return math.hypot(px - ax, py - ay)
    c2 = vx * vx + vy * vy
    if c2 <= c1:
        return math.hypot(px - bx, py - by)
    t = c1 / c2
    return math.hypot(px - (ax + t * vx), py - (ay + t * vy))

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
        # Deep slate circular dial background
        t = y / float(H)
        br = 18.0 + 10.0 * (1.0 - t)
        bg = 26.0 + 16.0 * (1.0 - t)
        bb = 40.0 + 24.0 * (1.0 - t)

        # Subtle full outer bezel track (r=74)
        track = max(0.0, min(1.0, (5.5 - abs(r - 74.0)) / 1.8))
        br = br * (1 - 0.35 * track) + 71 * 0.35 * track
        bg = bg * (1 - 0.35 * track) + 85 * 0.35 * track
        bb = bb * (1 - 0.35 * track) + 105 * 0.35 * track

        # Bright cyan right-semicircle active bezel arc (dx >= 0, r=74, thickness ~14px)
        ang = math.atan2(dy, dx)  # -pi/2 (12h) .. 0 (3h) .. +pi/2 (6h)
        if -math.pi * 0.46 <= ang <= math.pi * 0.46:
            arc_d = abs(r - 74.0)
            arc = max(0.0, min(1.0, (7.5 - arc_d) / 1.8))
            br = br * (1 - arc) + 56 * arc
            bg = bg * (1 - arc) + 189 * arc
            bb = bb * (1 - arc) + 248 * arc

        # Two crisp vertical up/down scroll chevrons in center (representing global smooth scroll)
        d_chev = min(
            dist_seg(px, py, 74.0, 84.0, 92.0, 66.0),
            dist_seg(px, py, 92.0, 66.0, 110.0, 84.0),
            dist_seg(px, py, 74.0, 108.0, 92.0, 126.0),
            dist_seg(px, py, 92.0, 126.0, 110.0, 108.0),
        )
        chev = max(0.0, min(1.0, (5.2 - d_chev) / 1.5))
        br = br * (1 - chev) + 248 * chev
        bg = bg * (1 - chev) + 250 * chev
        bb = bb * (1 - chev) + 252 * chev

        # Glowing emerald thumb dot at 3 o'clock on the right arc
        dot_d = math.hypot(px - (cx + 74.0), py - cy)
        dot = max(0.0, min(1.0, (10.5 - dot_d) / 1.6))
        br = br * (1 - dot) + 16 * dot
        bg = bg * (1 - dot) + 215 * dot
        bb = bb * (1 - dot) + 150 * dot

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
    -o "$WORK/unsigned.apk" \
    -I "$ANDROID_JAR" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    --java "$WORK/gen" \
    "$WORK/compiled/res.zip"

javac --release 8 \
    -classpath "$ANDROID_JAR" \
    -d "$WORK/classes" \
    "$SCRIPT_DIR/src/com/gwadvanced/bezeltune/"*.java \
    "$WORK/gen/com/gwadvanced/bezeltune/R.java"

"$D8_BIN" --min-api 26 --lib "$ANDROID_JAR" --output "$WORK/dex" \
    "$WORK/classes/com/gwadvanced/bezeltune/"*.class

(cd "$WORK/dex" && zip -q -j "$WORK/unsigned.apk" classes.dex)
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
echo "[PASS] Built & verified signed APK: $OUT_APK ($(stat -c '%s' "$OUT_APK") B, sha256=$(sha256sum "$OUT_APK" | awk '{print $1}'))"
