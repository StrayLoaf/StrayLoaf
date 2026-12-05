#!/usr/bin/env bash
# 手工打包视频解码探针 APK：aapt2 -> javac -> d8 -> zipalign -> apksigner。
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
APK="$OUT/video-probe.apk"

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

# 软解路径：jni/sw_decode.c 链接 ffmpeg 静态库，产出一个 arm64 的 .so 随包分发。
# ffmpeg 的静态库由 ffmpeg/build.sh 生成，这里只负责链接与打包。
FFMPEG="$(cd ../.. && pwd)/.tmp/video-probe/ffmpeg"
if [[ ! -f "$FFMPEG/lib/libavcodec.a" ]]; then
    echo "找不到 ffmpeg 静态库：$FFMPEG/lib。先跑 ./ffmpeg/build.sh" >&2
    exit 1
fi
NDK="${ANDROID_NDK:-$(find "$SDK/ndk" -maxdepth 1 -mindepth 1 -type d | sort -V | tail -1)}"
CLANG="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android24-clang"
if [[ ! -x "$CLANG" ]]; then
    echo "找不到 NDK 编译器：$CLANG" >&2
    exit 1
fi
SO_DIR="$OUT/lib/arm64-v8a"
mkdir -p "$SO_DIR"
"$CLANG" -O2 -Wall -Wextra -fPIC -shared \
    -I"$FFMPEG/include" \
    jni/sw_decode.c -o "$SO_DIR/libvideoprobe_soft.so" \
    -Wl,--start-group \
    "$FFMPEG/lib/libavformat.a" "$FFMPEG/lib/libavcodec.a" \
    "$FFMPEG/lib/libswscale.a" "$FFMPEG/lib/libswresample.a" \
    "$FFMPEG/lib/libavutil.a" \
    -Wl,--end-group \
    -lm -lz -ldl -llog -landroid

cp "$OUT/base.apk" "$OUT/unaligned.apk"
(cd "$DEX" && zip -q -X "../unaligned.apk" classes.dex)
(cd "$OUT" && zip -q -X -r "unaligned.apk" lib)
"$BUILD_TOOLS/zipalign" -f 4 "$OUT/unaligned.apk" "$OUT/aligned.apk"
"$BUILD_TOOLS/apksigner" sign \
    --ks "$KEYSTORE" \
    --ks-pass pass:android \
    --key-pass pass:android \
    --ks-key-alias androiddebugkey \
    --out "$APK" \
    "$OUT/aligned.apk"

echo "APK: $(realpath "$APK")"

if [[ "${1:-}" == "--install" ]]; then
    adb install -r "$APK"
fi
