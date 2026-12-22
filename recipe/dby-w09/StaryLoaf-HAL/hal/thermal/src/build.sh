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
AR="$TC/bin/llvm-ar"
STRIP="$TC/bin/llvm-strip"
SYSROOT_ARCH_LIB="$TC/sysroot/usr/lib/$TRIPLE/$API"
JOBS=${JOBS:-$(nproc)}
BUILD="$TREE/build"
OUT="$TREE/out"
AIDL_BIN="$AOSP/out/host/linux-x86/bin/aidl"
AIDL_API="$AOSP/hardware/interfaces/thermal/aidl/aidl_api/android.hardware.thermal/3"
AIDL_INC="$BUILD/aidl/include"
AIDL_SRC="$BUILD/aidl/src"
AIDL_OBJ="$BUILD/aidl/obj"

die() {
    printf 'thermal: %s\n' "$*" >&2
    exit 1
}

log() { printf '== %s\n' "$*" >&2; }

for path in \
    "$AIDL_BIN" \
    "$AIDL_API/android/hardware/thermal/IThermal.aidl" \
    "$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
    "$AOSP/frameworks/native/libs/binder/ndk/include_ndk" \
    "$AOSP/frameworks/native/libs/binder/ndk/include_platform"; do
    [[ -e "$path" ]] || die "缺少构建输入: $path"
done
for tool in "$CXX" "$AR" "$STRIP"; do
    [[ -x "$tool" ]] || die "缺少工具链: $tool"
done

rm -rf "$BUILD" "$OUT"
mkdir -p "$AIDL_INC" "$AIDL_SRC" "$AIDL_OBJ" "$OUT/bin/hw"

log "生成 AIDL NDK 源码"
shopt -s globstar nullglob
aidl_files=("$AIDL_API"/**/*.aidl)
[[ ${#aidl_files[@]} -gt 0 ]] || die "AIDL 源码为空"
"$AIDL_BIN" --lang=ndk --structured --stability=vintf -v 1 \
    -h "$AIDL_INC" -o "$AIDL_SRC" -I "$AIDL_API" "${aidl_files[@]}"

mapfile -t aidl_sources < <(cd "$AIDL_SRC" && printf '%s\n' android/**/*.cpp | sort)
[[ ${#aidl_sources[@]} -gt 0 ]] || die "AIDL 生成源码为空"
export CXX AIDL_INC AIDL_SRC AIDL_OBJ AOSP
printf '%s\0' "${aidl_sources[@]}" | xargs -0 -P"$JOBS" -I{} bash -c '
    set -e
    src="$1"
    obj="$AIDL_OBJ/$(printf "%s" "$src" | tr "/" "_").o"
    "$CXX" -std=c++20 -O2 -fPIC -w \
        -I"$AIDL_INC" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_ndk" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform" \
        -c "$AIDL_SRC/$src" -o "$obj"
' _ {}
"$AR" rcsD "$BUILD/aidl/libthermal_aidl.a" "$AIDL_OBJ/"*.o

log "编译 thermal service"
"$CXX" -std=c++20 -O2 -Wall -Wextra -Werror -fPIE \
    -I"$AIDL_INC" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_ndk" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform" \
    "$TREE/Thermal.cpp" "$TREE/main.cpp" \
    "$BUILD/aidl/libthermal_aidl.a" \
    -L"$SYSROOT_ARCH_LIB" -Wl,--no-as-needed -lbinder_ndk -llog \
    -static-libstdc++ -Wl,--unresolved-symbols=ignore-all -pie \
    -o "$BUILD/thermal-service"

log "整理产物"
cp "$BUILD/thermal-service" "$OUT/bin/hw/android.hardware.thermal-service.strayloaf"
"$STRIP" --strip-unneeded "$OUT/bin/hw/android.hardware.thermal-service.strayloaf"
chmod 0755 "$OUT/bin/hw/android.hardware.thermal-service.strayloaf"

log "完成"
