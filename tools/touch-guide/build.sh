#!/usr/bin/env bash
# 手工打包触摸采样引导 APK：aapt2 -> javac -> d8 -> zipalign -> apksigner。
# 不依赖 Gradle 与 AndroidX，只需要 SDK 的 build-tools 与 platform。
set -euo pipefail

cd "$(dirname "$0")"

SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
if [[ ! -d "$SDK/build-tools" ]]; then
    echo "找不到 Android SDK：$SDK" >&2
    exit 1
fi

BUILD_TOOLS="${BUILD_TOOLS:-$(find "$SDK/build-tools" -maxdepth 1 -mindepth 1 -type d | sort -V | tail -1)}"
PLATFORM="${PLATFORM:-$SDK/platforms/android-35/android.jar}"
KEYSTORE="${KEYSTORE:-$HOME/.android/debug.keystore}"

if [[ ! -f "$PLATFORM" ]]; then
    echo "找不到 android.jar：$PLATFORM" >&2
    exit 1
fi
if [[ ! -f "$KEYSTORE" ]]; then
    echo "找不到调试签名密钥：$KEYSTORE" >&2
    exit 1
fi

OUT=out
GEN="$OUT/gen"
CLASSES="$OUT/classes"
DEX="$OUT/dex"
APK="$OUT/touch-guide.apk"

rm -rf "$OUT"
mkdir -p "$GEN" "$CLASSES" "$DEX"

"$BUILD_TOOLS/aapt2" compile --dir res -o "$OUT/res.zip"
"$BUILD_TOOLS/aapt2" link \
    --manifest AndroidManifest.xml \
    -I "$PLATFORM" \
    --java "$GEN" \
    --min-sdk-version 24 \
    --target-sdk-version 34 \
    --version-code 1 \
    --version-name 1.0 \
    -o "$OUT/base.apk" \
    "$OUT/res.zip"

find src "$GEN" -name '*.java' > "$OUT/sources.txt"
javac -encoding UTF-8 --release 17 -classpath "$PLATFORM" -d "$CLASSES" "@$OUT/sources.txt"

find "$CLASSES" -name '*.class' > "$OUT/classes.txt"
"$BUILD_TOOLS/d8" --release --min-api 24 --lib "$PLATFORM" --output "$DEX" "@$OUT/classes.txt"

cp "$OUT/base.apk" "$OUT/unaligned.apk"
(cd "$DEX" && zip -q -X "../unaligned.apk" classes.dex)
"$BUILD_TOOLS/zipalign" -f 4 "$OUT/unaligned.apk" "$OUT/aligned.apk"
"$BUILD_TOOLS/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-pass pass:android \
    --key-pass pass:android \
    --ks-key-alias androiddebugkey \
    --out "$APK" \
    "$OUT/aligned.apk"

echo "APK: $(realpath "$APK")"

for arg in "$@"; do
    case "$arg" in
        --install)
            adb install -r "$APK"
            ;;
        --launch)
            adb shell am start -n dev.strayloaf.touchguide/.GuideActivity
            ;;
    esac
done
