#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 打包手写笔测试 APK：aapt2 -> javac -> d8 -> zipalign -> apksigner。
# 不依赖 Gradle 与 AndroidX。优先用 AOSP 的 API 36 公共 SDK，
# 缺失时退回 Android SDK 中版本最高的 platform。
set -euo pipefail

cd "$(dirname "$0")"

SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
if [[ ! -d "$SDK/build-tools" ]]; then
    echo "找不到 Android SDK：$SDK" >&2
    exit 1
fi

BUILD_TOOLS="${BUILD_TOOLS:-$(find "$SDK/build-tools" -maxdepth 1 -mindepth 1 -type d | sort -V | tail -1)}"
KEYSTORE="${KEYSTORE:-$HOME/.android/debug.keystore}"

if [[ -n "${PLATFORM:-}" ]]; then
    android_jar="$PLATFORM"
elif [[ -f "${STRAYLOAF_AOSP_TREE:-/mnt/aosp}/prebuilts/sdk/36/public/android.jar" ]]; then
    android_jar="${STRAYLOAF_AOSP_TREE:-/mnt/aosp}/prebuilts/sdk/36/public/android.jar"
else
    platform_dir="$(find "$SDK/platforms" -maxdepth 1 -mindepth 1 -type d -name 'android-*' \
        | sort -V | tail -1)"
    android_jar="$platform_dir/android.jar"
fi

if [[ ! -f "$android_jar" ]]; then
    echo "找不到 android.jar：$android_jar" >&2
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
APK="$OUT/pen-test.apk"

rm -rf "$OUT"
mkdir -p "$GEN" "$CLASSES" "$DEX"

"$BUILD_TOOLS/aapt2" compile --dir res -o "$OUT/res.zip"
"$BUILD_TOOLS/aapt2" link \
    --manifest AndroidManifest.xml \
    -I "$android_jar" \
    --java "$GEN" \
    --min-sdk-version 29 \
    --target-sdk-version 36 \
    --version-code 1 \
    --version-name 1.0 \
    -o "$OUT/base.apk" \
    "$OUT/res.zip"

find src "$GEN" -name '*.java' > "$OUT/sources.txt"
javac -encoding UTF-8 --release 17 -classpath "$android_jar" -d "$CLASSES" "@$OUT/sources.txt"

find "$CLASSES" -name '*.class' > "$OUT/classes.txt"
"$BUILD_TOOLS/d8" --release --min-api 29 --lib "$android_jar" --output "$DEX" "@$OUT/classes.txt"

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
"$BUILD_TOOLS/apksigner" verify "$APK"

echo "APK: $(realpath "$APK")"

for arg in "$@"; do
    case "$arg" in
        --install)
            adb install -r "$APK"
            ;;
        --launch)
            adb shell am start -n dev.strayloaf.pentest/.PenTestActivity
            ;;
    esac
done
