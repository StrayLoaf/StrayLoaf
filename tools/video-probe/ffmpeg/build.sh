#!/usr/bin/env bash
# 为 video-probe 编译 aarch64 Android 的 ffmpeg 静态库。
#
# 只保留软解要用的解码、解析与解封装，关闭网络、编码器与命令行工具，产物落在
# out/ffmpeg/。源码取自 .tmp/ffmpeg/src（不入库），首次运行按下面的提示克隆：
#   git clone --depth 1 --branch release/7.1 \
#       https://github.com/FFmpeg/FFmpeg.git .tmp/ffmpeg/src
set -euo pipefail

cd "$(dirname "$0")"

SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
if [[ -z "${ANDROID_NDK:-}" ]]; then
    ANDROID_NDK="$(find "$SDK/ndk" -maxdepth 1 -mindepth 1 -type d | sort -V | tail -1)"
fi
API="${API:-24}"
TOOLCHAIN="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64"
PREFIX="$(cd ../../.. && pwd)/.tmp/video-probe/ffmpeg"
SRC="${FFMPEG_SRC:-$(cd ../../.. && pwd)/.tmp/ffmpeg/src}"

if [[ ! -x "$TOOLCHAIN/bin/aarch64-linux-android${API}-clang" ]]; then
    echo "找不到 NDK 交叉编译器：$TOOLCHAIN" >&2
    exit 1
fi
if [[ ! -f "$SRC/configure" ]]; then
    echo "找不到 ffmpeg 源码：$SRC" >&2
    echo "先取一份：git clone --depth 1 --branch release/7.1 https://github.com/FFmpeg/FFmpeg.git $SRC" >&2
    exit 1
fi

CROSS="$TOOLCHAIN/bin/llvm-"

mkdir -p "$SRC/build-aarch64"
cd "$SRC/build-aarch64"

if [[ ! -f config.h || "${FORCE:-0}" == "1" || "$(grep -c "^prefix=$PREFIX$" config.mak 2>/dev/null || true)" != "1" ]]; then
    "$SRC/configure" \
        --prefix="$PREFIX" \
        --target-os=android \
        --arch=aarch64 \
        --cpu=armv8-a \
        --enable-cross-compile \
        --sysroot="$TOOLCHAIN/sysroot" \
        --cc="$TOOLCHAIN/bin/aarch64-linux-android${API}-clang" \
        --cxx="$TOOLCHAIN/bin/aarch64-linux-android${API}-clang++" \
        --ar="${CROSS}ar" \
        --ranlib="${CROSS}ranlib" \
        --strip="${CROSS}strip" \
        --nm="${CROSS}nm" \
        --enable-static \
        --disable-shared \
        --disable-programs \
        --disable-doc \
        --disable-network \
        --disable-avdevice \
        --disable-avfilter \
        --disable-postproc \
        --disable-everything \
        --enable-avformat \
        --enable-avcodec \
        --enable-avutil \
        --enable-swscale \
        --enable-decoder=h264,hevc,vp8,vp9,mpeg2video,mpeg4 \
        --enable-parser=h264,hevc,vp8,vp9,mpeg4video,mpegvideo \
        --enable-demuxer=mov,matroska,mpegts,avi,flv \
        --enable-protocol=file \
        --disable-debug
fi

make -j"$(nproc)" >/dev/null
make install >/dev/null

echo "ffmpeg 静态库: $PREFIX/lib"
ls -1 "$PREFIX"/lib/libav*.a
