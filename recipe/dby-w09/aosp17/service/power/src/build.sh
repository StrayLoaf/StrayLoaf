#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

TREE=$(pwd)
AOSP="${STRAYLOAF_AOSP_TREE:-/mnt/aosp}"
NDK="${ANDROID_NDK_HOME:-/opt/android-ndk}"
API=36
TRIPLE="aarch64-linux-android$API"
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CXX="$TC/bin/$TRIPLE-clang++"
STRIP="$TC/bin/llvm-strip"
SYSROOT_ARCH_LIB="$TC/sysroot/usr/lib/$TRIPLE/$API"
BUILD="$TREE/build"
OUT="$TREE/out"
AIDL="$AOSP/out/host/linux-x86/bin/aidl"
[[ -e "$AIDL" ]] || { echo "power: 缺少构建输入: $AIDL" >&2; exit 1; }

rm -rf "$BUILD" "$OUT"
mkdir -p "$BUILD/aidl/include" "$BUILD/aidl/src" "$BUILD/aidl/obj" "$BUILD/obj" "$OUT/bin/hw"

H="$AOSP/hardware/interfaces"
AIDL_INCLUDE_DIRS=(
    "$H/power/aidl/aidl_api/android.hardware.power/current"
    "$H/common/aidl/aidl_api/android.hardware.common/current"
    "$H/common/fmq/aidl/aidl_api/android.hardware.common.fmq/1"
)
shopt -s globstar nullglob
aidl_files=()
for dir in "${AIDL_INCLUDE_DIRS[@]}"; do
    aidl_files+=("$dir"/**/*.aidl)
done
aidl_args=()
for dir in "${AIDL_INCLUDE_DIRS[@]}"; do
    aidl_args+=(-I "$dir")
done
"$AIDL" --lang=ndk --structured --stability=vintf -v 1 \
    -h "$BUILD/aidl/include" -o "$BUILD/aidl/src" "${aidl_args[@]}" "${aidl_files[@]}"

INC=(
    -I"$BUILD/aidl/include"
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp"
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_ndk"
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform"
    -I"$AOSP/frameworks/native/libs/binder/include"
    -I"$AOSP/frameworks/native/include"
    -I"$AOSP/system/core/base/include"
    -I"$AOSP/system/core/libcutils/include"
    -I"$AOSP/system/core/liblog/include"
    -I"$AOSP/system/core/libutils/include"
    -I"$AOSP/system/libbase/include"
    -I"$AOSP/system/libfmq/base"
    -I"$AOSP/system/libfmq/include"
    -I"$AOSP/system/logging/liblog/include"
)

mapfile -t aidl_cpp < <(cd "$BUILD/aidl/src" && find . -name '*.cpp' -printf '%P\n' | sort)
for src in "${aidl_cpp[@]}"; do
    obj="$BUILD/aidl/obj/$(printf '%s' "$src" | tr '/' '_').o"
    "$CXX" -std=c++20 -O2 -fPIC -w "${INC[@]}" -c "$BUILD/aidl/src/$src" -o "$obj"
done
"$CXX" -std=c++20 -O2 -fPIC -w "${INC[@]}" -c "$TREE/main.cpp" -o "$BUILD/obj/main.o"

"$CXX" -o "$BUILD/power-service" \
    "$BUILD/obj/main.o" \
    "$BUILD/aidl/obj/"*.o \
    -L"$SYSROOT_ARCH_LIB" -Wl,--no-as-needed -lbinder_ndk -llog \
    -static-libstdc++ -Wl,--unresolved-symbols=ignore-all

"$STRIP" --strip-unneeded -o "$OUT/bin/hw/android.hardware.power-service.strayloaf" \
    "$BUILD/power-service"
chmod 0755 "$OUT/bin/hw/android.hardware.power-service.strayloaf"
