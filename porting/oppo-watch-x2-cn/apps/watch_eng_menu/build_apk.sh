#!/usr/bin/env bash
# Pure-source reproducible builder for WatchEngMenu.apk ("工程菜单" Wear app).
# Zero prebuilt binary blobs committed to git; compiles directly with Android SDK
# build-tools (aapt2 + d8 + zipalign + apksigner) + android.jar + javac.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_APK=""
KEYSTORE=""
SDK_ROOT="${ANDROID_SDK_ROOT:-/opt/android-sdk}"

while [ $# -gt 0 ]; do
    case "$1" in
        --out)      OUT_APK="$2"; shift 2 ;;
        --keystore) KEYSTORE="$2"; shift 2 ;;
        --sdk)      SDK_ROOT="$2"; shift 2 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ -n "$OUT_APK" ] || { echo "Usage: $0 --out <WatchEngMenu.apk> [--keystore <path.jks>] [--sdk <android-sdk>]" >&2; exit 2; }

BT_DIR="$(ls -d "$SDK_ROOT"/build-tools/* 2>/dev/null | sort -V | tail -n1 || true)"
PLAT_JAR="$(ls "$SDK_ROOT"/platforms/android-30/android.jar "$SDK_ROOT"/platforms/android-*/android.jar 2>/dev/null | head -n1 || true)"
if [ -z "$BT_DIR" ] || [ ! -x "$BT_DIR/aapt2" ] || [ ! -x "$BT_DIR/d8" ] || [ ! -x "$BT_DIR/apksigner" ] || [ ! -f "$PLAT_JAR" ]; then
    echo "[ERROR] Android SDK build-tools / android.jar not found under $SDK_ROOT" >&2
    exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/res/mipmap-xhdpi" "$WORK/res/values" "$WORK/gen" "$WORK/classes" "$WORK/dex"
cp -f "$SCRIPT_DIR/res/values/strings.xml" "$WORK/res/values/"
cp -f "$SCRIPT_DIR/res/values/styles.xml" "$WORK/res/values/"

# Procedurally generate a crisp 192x192 circular amber/cyan engineering gear icon PNG (zero repo blobs)
python3 - "$WORK/res/mipmap-xhdpi/ic_launcher.png" <<'PY'
import math, struct, sys, zlib

out_path = sys.argv[1]
W = H = 192
cx = cy = (W - 1) / 2.0
raw = bytearray()

for y in range(H):
    raw.append(0)  # PNG filter None
    for x in range(W):
        dx = x - cx
        dy = y - cy
        r = math.hypot(dx, dy)
        if r > 91.0:
            raw.extend((0, 0, 0, 0))
            continue
        # Deep slate circular badge with subtle radial sheen
        t = min(1.0, r / 91.0)
        bg_r = int(20 + 18 * (1.0 - t))
        bg_g = int(28 + 26 * (1.0 - t))
        bg_b = int(42 + 34 * (1.0 - t))
        pr, pg, pb, pa = bg_r, bg_g, bg_b, 255

        # Crisp cyan/amber engineering outer ring
        if 82.0 <= r <= 89.0:
            pr, pg, pb = 56, 189, 248

        # 8-tooth precision gear silhouette in center (amber/gold)
        ang = math.atan2(dy, dx)
        tooth = math.cos(8.0 * ang)
        outer_gear = 50.0 + (11.0 if tooth > 0.25 else 0.0)
        if 22.0 <= r <= outer_gear:
            pr, pg, pb = 245, 158, 11
            if r <= 27.0 or (outer_gear - r) <= 3.5:
                pr, pg, pb = 253, 224, 71
        elif r < 14.0:
            # Inner cyan diagnostic core dot
            pr, pg, pb = 56, 189, 248

        if r > 89.0:
            pa = max(0, min(255, int((91.0 - r) * 127.5)))
        raw.extend((pr, pg, pb, pa))

def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

ihdr = struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
with open(out_path, "wb") as fp:
    fp.write(png)
PY

# 1. Compile & link resources with aapt2
"$BT_DIR/aapt2" compile --dir "$WORK/res" -o "$WORK/res.zip"
"$BT_DIR/aapt2" link \
    -o "$WORK/unsigned.apk" \
    -I "$PLAT_JAR" \
    --manifest "$SCRIPT_DIR/AndroidManifest.xml" \
    --java "$WORK/gen" \
    --min-sdk-version 26 \
    --target-sdk-version 30 \
    --auto-add-overlay \
    "$WORK/res.zip"

# 2. Compile Java 8 sources -> classes.dex
javac --release 8 \
    -classpath "$PLAT_JAR" \
    -d "$WORK/classes" \
    "$WORK/gen/com/gwadvanced/engmenu/R.java" \
    "$SCRIPT_DIR/src/com/gwadvanced/engmenu/EngUtils.java" \
    "$SCRIPT_DIR/src/com/gwadvanced/engmenu/HwDiagActivity.java" \
    "$SCRIPT_DIR/src/com/gwadvanced/engmenu/ActivityScannerActivity.java" \
    "$SCRIPT_DIR/src/com/gwadvanced/engmenu/MainActivity.java"

"$BT_DIR/d8" --min-api 26 --lib "$PLAT_JAR" --output "$WORK/dex" \
    $(find "$WORK/classes" -name '*.class')

# 3. Pack classes.dex, zipalign, and sign (v1+v2+v3)
(cd "$WORK/dex" && zip -q -u "$WORK/unsigned.apk" classes.dex)
"$BT_DIR/zipalign" -f -p 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"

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
"$BT_DIR/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-key-alias watchback \
    --ks-pass pass:watchback \
    --key-pass pass:watchback \
    --out "$OUT_APK" \
    "$WORK/aligned.apk"

"$BT_DIR/apksigner" verify "$OUT_APK"
echo "[PASS] Built & verified WatchEngMenu.apk -> $OUT_APK ($(stat -c%s "$OUT_APK") B)"
