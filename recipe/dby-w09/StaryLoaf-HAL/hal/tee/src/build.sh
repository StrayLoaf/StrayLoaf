#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

TREE=$(pwd)
AOSP="${STRAYLOAF_AOSP_TREE:-/mnt/aosp}"
NDK="${ANDROID_NDK_HOME:-/opt/android-ndk}"
API=36
TRIPLE="aarch64-linux-android$API"
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CC="$TC/bin/$TRIPLE-clang"
CXX="$TC/bin/$TRIPLE-clang++"
STRIP="$TC/bin/llvm-strip"
BUILD="$TREE/build"
OUT="$TREE/out"
HIDL_GEN="$AOSP/out/host/linux-x86/bin/hidl-gen"

die() {
    printf 'tee: %s\n' "$*" >&2
    exit 1
}

log() { printf '== %s\n' "$*" >&2; }

for path in \
    "$HIDL_GEN" \
    "$AOSP/hardware/interfaces/keymaster/4.0/IKeymasterDevice.hal" \
    "$AOSP/hardware/interfaces/keymaster/3.0/types.hal" \
    "$AOSP/system/libhidl/base/include/hidl/HidlSupport.h" \
    "$AOSP/system/libhidl/transport/include/hidl/HidlTransportSupport.h" \
    "$AOSP/system/libfmq/base/fmq/MQDescriptorBase.h" \
    "$AOSP/system/libhwbinder/include/hwbinder/IBinder.h" \
    "$AOSP/external/libcxx/include/vector" \
    "$AOSP/system/core/libutils/include/utils/RefBase.h" \
    "$AOSP/system/core/libcutils/include/cutils/compiler.h" \
    "$AOSP/system/libbase/include/android-base/logging.h" \
    "$NDK/build/cmake/android.toolchain.cmake"; do
    [[ -e "$path" ]] || die "缺少构建输入: $path"
done

for lib in android.hardware.keymaster@4.0.so android.hardware.keymaster@3.0.so; do
    if [[ ! -f "$TREE/libs/$lib" ]]; then
        found=$(find "$AOSP/out/target/product" -path "*/system/lib64/$lib" -print -quit 2>/dev/null)
        [[ -n "$found" ]] || die "缺少链接库: $lib（先完成平台源码树编译或由配方 build.files 提供）"
        cp "$found" "$TREE/libs/$lib"
    fi
done
for lib in \
    libbase.so libc++.so libcutils.so libfmq.so libhidlbase.so libutils.so; do
    [[ -f "$TREE/libs/$lib" ]] || die "缺少链接库: $TREE/libs/$lib（检查配方 build.files）"
done

rm -rf "$BUILD" "$OUT"
mkdir -p "$BUILD/hidl" "$BUILD/obj" "$OUT/bin/hw"

log "生成 HIDL 头"
(
    cd "$AOSP"
    "$HIDL_GEN" -o "$BUILD/hidl" -L c++-headers -p "$AOSP" \
        -r android.hardware:hardware/interfaces \
        -r android.hidl:system/libhidl/transport \
        android.hardware.keymaster@4.0::IKeymasterDevice \
        android.hardware.keymaster@4.0::types \
        android.hardware.keymaster@3.0::types \
        android.hidl.base@1.0::types \
        android.hidl.base@1.0::IBase \
        android.hidl.manager@1.0::IServiceNotification \
        android.hidl.manager@1.0::IServiceManager
)

C_INCLUDES=(
    -I"$TREE/include"
)

log "编译 qtee-daemon"
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror -fPIE "${C_INCLUDES[@]}" \
    -c "$TREE/client.c" -o "$BUILD/obj/client.o"
"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror -fPIE "${C_INCLUDES[@]}" \
    -c "$TREE/daemon.c" -o "$BUILD/obj/daemon.o"
"$CC" -O2 -fPIE -pie "$BUILD/obj/daemon.o" "$BUILD/obj/client.o" -llog \
    -o "$OUT/bin/hw/qtee-daemon"

CXX_INCLUDES=(
    -I"$TREE/include"
    -I"$TREE/keymaster"
    -I"$BUILD/hidl"
    -I"$AOSP/system/libhidl/base/include"
    -I"$AOSP/system/libhidl/transport/include"
    -I"$AOSP/system/core/libutils/include"
    -I"$AOSP/system/core/libcutils/include"
    -I"$AOSP/system/libbase/include"
    -I"$AOSP/system/libfmq/base"
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp"
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform"
    -I"$AOSP/system/libhwbinder/include"
    -I"$AOSP/frameworks/native/libs/binder/include"
)
CXXFLAGS=(
    -std=gnu++17 -O2 -Wall -Wextra -Werror -fPIE
    -nostdinc++ -I"$AOSP/external/libcxx/include"
    -I"$AOSP/external/libcxxabi/include"
    -fno-rtti
)

log "编译 Keymaster 4.0 HAL"
"$CXX" "${CXXFLAGS[@]}" "${CXX_INCLUDES[@]}" \
    -c "$TREE/keymaster/KeymasterDevice.cpp" -o "$BUILD/obj/KeymasterDevice.o"
"$CXX" "${CXXFLAGS[@]}" "${CXX_INCLUDES[@]}" \
    -c "$TREE/keymaster/service.cpp" -o "$BUILD/obj/service.o"
"$CXX" -O2 -fPIE -pie -nostdlib++ \
    "$BUILD/obj/KeymasterDevice.o" "$BUILD/obj/service.o" "$BUILD/obj/client.o" \
    "$TREE/libs/android.hardware.keymaster@4.0.so" \
    "$TREE/libs/android.hardware.keymaster@3.0.so" \
    "$TREE/libs/libhidlbase.so" "$TREE/libs/libutils.so" \
    "$TREE/libs/libcutils.so" "$TREE/libs/libbase.so" \
    "$TREE/libs/libfmq.so" "$TREE/libs/libc++.so" \
    -Wl,--allow-shlib-undefined -llog \
    -o "$OUT/bin/hw/android.hardware.keymaster@4.0-service.strayloaf"

log "整理产物"
mkdir -p "$OUT/lib64"
for lib in android.hardware.keymaster@4.0.so android.hardware.keymaster@3.0.so; do
    cp "$TREE/libs/$lib" "$OUT/lib64/$lib"
done
for bin in qtee-daemon android.hardware.keymaster@4.0-service.strayloaf; do
    "$STRIP" --strip-unneeded "$OUT/bin/hw/$bin"
    chmod 0755 "$OUT/bin/hw/$bin"
done
log "完成"
