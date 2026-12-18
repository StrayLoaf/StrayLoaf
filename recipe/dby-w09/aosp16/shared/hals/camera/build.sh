#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 独立构建相机后端：先交叉编译 libcamera 与辅助库，再用 NDK 编译 AIDL
# provider，整套构建不经过 Soong。调用方是配方里的 build.script，工作目录
# 为铺好的 camera 单元源码树。
set -euo pipefail

TREE=$(pwd)
AOSP="${STRAYLOAF_AOSP_TREE:-/mnt/aosp}"
NDK="${ANDROID_NDK_HOME:-/opt/android-ndk}"
API=36
TRIPLE="aarch64-linux-android$API"
TC="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
CC="$TC/bin/$TRIPLE-clang"
CXX="$TC/bin/$TRIPLE-clang++"
AR="$TC/bin/llvm-ar"
STRIP="$TC/bin/llvm-strip"
SYSROOT_ARCH_LIB="$TC/sysroot/usr/lib/$TRIPLE/$API"
JOBS=${JOBS:-$(nproc)}
BUILD="$TREE/build"
OUT="$TREE/out"
STAGE="$BUILD/stage"
LIB="$TREE/libcamera"

die() {
    printf 'camera: %s\n' "$*" >&2
    exit 1
}

log() { printf '== %s\n' "$*" >&2; }

for path in \
    "$AOSP/external/libyaml/CMakeLists.txt" \
    "$AOSP/external/libyuv/CMakeLists.txt" \
    "$AOSP/external/libexif/libexif/exif-data.c" \
    "$AOSP/external/libjpeg-turbo/jpeglib.h" \
    "$AOSP/hardware/libhardware/hardware.c" \
    "$AOSP/out/host/linux-x86/bin/aidl" \
    "$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
    "$AOSP/frameworks/native/libs/binder/ndk/include_platform" \
    "$NDK/build/cmake/android.toolchain.cmake"; do
    [[ -e "$path" ]] || die "缺少构建输入: $path"
done
for tool in cmake meson ninja pkg-config python3 openssl; do
    command -v "$tool" >/dev/null || die "缺少宿主工具: $tool"
done
python3 -c 'import jinja2, ply, yaml' >/dev/null 2>&1 ||
    die "缺少 Python 模块: 需要 jinja2、ply、yaml（Arch 包 python-jinja、python-ply、python-yaml）"

rm -rf "$BUILD" "$OUT"
mkdir -p "$STAGE/include/log" "$STAGE/lib/pkgconfig" "$BUILD/lib" "$OUT"

# NDK 的 liblog 只导出公开接口，AOSP 的 log/log.h 还会引用 __android_log_error_write。
cat >"$STAGE/include/log/log.h" <<'EOF'
#pragma once
#include <android/log.h>
#ifndef LOG_TAG
#define LOG_TAG "camera"
#endif
#ifndef ALOGE
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define ALOGV(...) __android_log_print(ANDROID_LOG_VERBOSE, LOG_TAG, __VA_ARGS__)
#endif
#define android_errorWriteLog(tag, msg) ((void)0)
EOF

CMAKE_COMMON=(
    -G Ninja
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake"
    -DANDROID_ABI=arm64-v8a
    -DANDROID_PLATFORM="android-$API"
    -DANDROID_STL=c++_shared
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_PREFIX="$STAGE"
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
)

log "编译 libyaml"
cmake -S "$AOSP/external/libyaml" -B "$BUILD/libyaml" "${CMAKE_COMMON[@]}" \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DINSTALL_LIB_DIR=lib \
    -DINSTALL_INCLUDE_DIR=include >/dev/null
cmake --build "$BUILD/libyaml" >/dev/null
cmake --install "$BUILD/libyaml" >/dev/null

log "编译 libyuv"
cmake -S "$AOSP/external/libyuv" -B "$BUILD/libyuv" "${CMAKE_COMMON[@]}" \
    -DUNIT_TEST=OFF >/dev/null
cmake --build "$BUILD/libyuv" --target yuv >/dev/null
cp "$BUILD/libyuv/libyuv.a" "$STAGE/lib/libyuv.a"
cp -R "$AOSP/external/libyuv/include/libyuv" "$STAGE/include/"

log "编译 libexif"
mkdir -p "$BUILD/libexif"
mapfile -t exif_srcs < <(cd "$AOSP/external/libexif" && printf '%s\n' \
    libexif/exif-byte-order.c libexif/exif-content.c libexif/exif-data.c \
    libexif/exif-entry.c libexif/exif-format.c libexif/exif-ifd.c \
    libexif/exif-loader.c libexif/exif-log.c libexif/exif-mem.c \
    libexif/exif-mnote-data.c libexif/exif-tag.c libexif/exif-utils.c)
for src in "${exif_srcs[@]}"; do
    obj="$BUILD/libexif/$(basename "${src%.c}").o"
    "$CC" -w -O2 -fPIC -ffile-prefix-map="$TREE"=. -DHAVE_CONFIG_H \
        -I"$STAGE/include" -I"$AOSP/external/libexif" \
        -I"$AOSP/external/libexif/libexif" \
        -c "$AOSP/external/libexif/$src" -o "$obj"
done
"$AR" rcsD "$STAGE/lib/libexif.a" "$BUILD/libexif/"*.o
mkdir -p "$STAGE/include/libexif"
cp "$AOSP/external/libexif/libexif/"*.h "$STAGE/include/libexif/"

log "编译 libjpeg"
mkdir -p "$BUILD/libjpeg"
mapfile -t jpeg_srcs < <(cd "$AOSP/external/libjpeg-turbo" && printf '%s\n' \
    jaricom.c jcapimin.c jcapistd.c jcarith.c jccoefct.c jccolor.c jcdctmgr.c \
    jchuff.c jcicc.c jcinit.c jcmainct.c jcmarker.c jcmaster.c jcomapi.c \
    jcparam.c jcphuff.c jcprepct.c jcsample.c jctrans.c jdapimin.c jdapistd.c \
    jdarith.c jdatadst.c jdatasrc.c jdcoefct.c jdcolor.c jddctmgr.c jdhuff.c \
    jdicc.c jdinput.c jdmainct.c jdmarker.c jdmaster.c jdmerge.c jdphuff.c \
    jdpostct.c jdsample.c jdtrans.c jerror.c jfdctflt.c jfdctfst.c jfdctint.c \
    jidctflt.c jidctfst.c jidctint.c jidctred.c jmemmgr.c jmemnobs.c \
    jpeg_nbits_table.c jquant1.c jquant2.c jutils.c \
    simd/arm/aarch64/jchuff-neon.c simd/arm/aarch64/jsimd.c \
    simd/arm/jccolor-neon.c simd/arm/jcgray-neon.c simd/arm/jcphuff-neon.c \
    simd/arm/jcsample-neon.c simd/arm/jdcolor-neon.c simd/arm/jdmerge-neon.c \
    simd/arm/jdsample-neon.c simd/arm/jfdctfst-neon.c simd/arm/jfdctint-neon.c \
    simd/arm/jidctfst-neon.c simd/arm/jidctint-neon.c simd/arm/jidctred-neon.c \
    simd/arm/jquanti-neon.c)
for src in "${jpeg_srcs[@]}"; do
    obj="$BUILD/libjpeg/$(basename "${src%.c}").o"
    "$CC" -w -O2 -fPIC -ffile-prefix-map="$TREE"=. -DWITH_SIMD -DNO_GETENV \
        -DNEON_INTRINSICS -I"$AOSP/external/libjpeg-turbo" \
        -I"$AOSP/external/libjpeg-turbo/simd/arm" \
        -c "$AOSP/external/libjpeg-turbo/$src" -o "$obj"
done
"$AR" rcsD "$STAGE/lib/libjpeg.a" "$BUILD/libjpeg/"*.o
cp "$AOSP/external/libjpeg-turbo/"*.h "$STAGE/include/"

log "编译 libhardware"
mkdir -p "$BUILD/libhardware"
cat >"$BUILD/libhardware/shim.c" <<'EOF'
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/system_properties.h>

int property_get(const char *key, char *value, const char *default_value)
{
    int len = __system_property_get(key, value);
    if (len == 0 && default_value) {
        snprintf(value, PROP_VALUE_MAX, "%s", default_value);
        return (int)strlen(value);
    }
    return len;
}

void *android_load_sphal_library(const char *filename, int flag)
{
    return dlopen(filename, flag);
}

int android_unload_sphal_library(void *handle)
{
    return dlclose(handle);
}
EOF
"$CC" -O2 -fPIC -ffile-prefix-map="$TREE"=. -D__ANDROID_VNDK__ \
    -I"$STAGE/include" \
    -I"$AOSP/hardware/libhardware/include" \
    -I"$AOSP/hardware/libhardware/include_all" \
    -I"$AOSP/hardware/libhardware/include_vendor" \
    -I"$AOSP/system/core/libcutils/include" \
    -I"$AOSP/system/core/libsystem/include" \
    -I"$AOSP/system/core/libvndksupport/include" \
    -c "$AOSP/hardware/libhardware/hardware.c" \
    -o "$BUILD/libhardware/hardware.o"
"$CC" -O2 -fPIC -ffile-prefix-map="$TREE"=. -c \
    "$BUILD/libhardware/shim.c" -o "$BUILD/libhardware/shim.o"
"$AR" rcsD "$STAGE/lib/libhardware.a" \
    "$BUILD/libhardware/hardware.o" "$BUILD/libhardware/shim.o"
mkdir -p "$STAGE/include/hardware"
cp "$AOSP/hardware/libhardware/include/hardware/"*.h "$STAGE/include/hardware/"

cat >"$STAGE/lib/pkgconfig/yaml-0.1.pc" <<EOF
prefix=$STAGE
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: LibYAML
Description: Library to parse and emit YAML
Version: 0.2.5
Cflags: -I\${includedir}
Libs: -L\${libdir} -lyaml
EOF
cat >"$STAGE/lib/pkgconfig/libexif.pc" <<EOF
prefix=$STAGE
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: libexif
Description: EXIF library
Version: 0.6.24
Cflags: -I\${includedir}
Libs: -L\${libdir} -lexif -llog
EOF
cat >"$STAGE/lib/pkgconfig/libjpeg.pc" <<EOF
prefix=$STAGE
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: libjpeg
Description: JPEG library
Version: 3.1
Cflags: -I\${includedir}
Libs: -L\${libdir} -ljpeg
EOF
cat >"$STAGE/lib/pkgconfig/libyuv.pc" <<EOF
prefix=$STAGE
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: libyuv
Description: YUV conversion library
Version: 0.0.1
Cflags: -I\${includedir}
Libs: -L\${libdir} -lyuv
EOF
cat >"$STAGE/lib/pkgconfig/libhardware.pc" <<EOF
prefix=$STAGE
includedir=\${prefix}/include
libdir=\${prefix}/lib

Name: libhardware
Description: Android HAL module loader
Version: 1.0
Cflags: -I\${includedir}
Libs: -L\${libdir} -lhardware -llog
EOF
cat >"$STAGE/lib/pkgconfig/egl.pc" <<EOF
prefix=$TC/sysroot/usr
includedir=\${prefix}/include
libdir=$SYSROOT_ARCH_LIB

Name: egl
Description: Android EGL
Version: 1.5
Cflags: -I\${includedir}
Libs: -L\${libdir} -lEGL
EOF
cat >"$STAGE/lib/pkgconfig/glesv2.pc" <<EOF
prefix=$TC/sysroot/usr
includedir=\${prefix}/include
libdir=$SYSROOT_ARCH_LIB

Name: glesv2
Description: Android GLESv2
Version: 3.2
Cflags: -I\${includedir}
Libs: -L\${libdir} -lGLESv2
EOF

cat >"$BUILD/cross.ini" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
strip = '$STRIP'
pkg-config = 'pkg-config'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[properties]
pkg_config_libdir = '$STAGE/lib/pkgconfig'
needs_exe_wrapper = true
EOF

log "编译 libcamera"
meson setup "$BUILD/libcamera" "$LIB" \
    --cross-file "$BUILD/cross.ini" --buildtype=release --wrap-mode=nodownload \
    -Dwerror=false -Dprefix=/vendor -Dlibdir=lib64 -Ddatadir=etc/camera \
    -Dsysconfdir=etc/camera -Dlibexecdir=libexec \
    -Dpipelines=simple -Dipas=softisp -Dsoftisp-gpu=enabled \
    -Dandroid=enabled -Dandroid_platform=generic -Dudev=disabled \
    -Dtest=false -Ddocumentation=disabled -Dcam=disabled -Dqcam=disabled \
    -Dpycamera=disabled -Dgstreamer=disabled -Dlc-compliance=disabled \
    -Dv4l2=disabled -Dlibunwind=disabled -Dlibdw=disabled -Dtracing=disabled \
    -Dcpp_link_args=-llog >/dev/null
ninja -C "$BUILD/libcamera" -j"$JOBS"
DESTDIR="$BUILD/libcamera-install" meson install -C "$BUILD/libcamera" --no-rebuild >/dev/null

log "生成 AIDL NDK 头与静态库"
AIDL_BIN="$AOSP/out/host/linux-x86/bin/aidl"
H="$AOSP/hardware/interfaces"
AIDL_INC="$BUILD/aidl/include"
AIDL_SRC="$BUILD/aidl/src"
mkdir -p "$AIDL_INC" "$AIDL_SRC" "$BUILD/aidl/obj"
AIDL_INCLUDE_DIRS=(
    "$H/camera/provider/aidl/aidl_api/android.hardware.camera.provider/1"
    "$H/camera/device/aidl/aidl_api/android.hardware.camera.device/1"
    "$H/camera/common/aidl/aidl_api/android.hardware.camera.common/1"
    "$H/camera/metadata/aidl/aidl_api/android.hardware.camera.metadata/1"
    "$H/common/aidl/aidl_api/android.hardware.common/2"
    "$H/common/fmq/aidl/aidl_api/android.hardware.common.fmq/1"
    "$H/graphics/common/aidl/aidl_api/android.hardware.graphics.common/current"
)
shopt -s globstar nullglob
aidl_files=()
for dir in "${AIDL_INCLUDE_DIRS[@]}"; do
    aidl_files+=("$dir"/**/*.aidl)
done
[[ ${#aidl_files[@]} -gt 0 ]] || die "AIDL 源码为空"
aidl_args=()
for dir in "${AIDL_INCLUDE_DIRS[@]}"; do
    aidl_args+=(-I "$dir")
done
"$AIDL_BIN" --lang=ndk --structured --stability=vintf -v 1 \
    -h "$AIDL_INC" -o "$AIDL_SRC" "${aidl_args[@]}" "${aidl_files[@]}"

mapfile -t aidl_sources < <(cd "$AIDL_SRC" && printf '%s\n' android/**/*.cpp | sort)
export AIDL_CXX="$CXX" AIDL_INC AIDL_SRC AIDL_OBJ="$BUILD/aidl/obj" AOSP
printf '%s\0' "${aidl_sources[@]}" | xargs -0 -P"$JOBS" -I{} bash -c '
    set -e
    src="$1"
    obj="$AIDL_OBJ/$(printf "%s" "$src" | tr "/" "_").o"
    "$AIDL_CXX" -std=c++20 -O2 -fPIC -w -ffile-prefix-map="$(pwd)"=. \
        -I"$AIDL_INC" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_ndk" \
        -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform" \
        -c "$AIDL_SRC/$src" -o "$obj"
' _ {}
"$AR" rcsD "$BUILD/aidl/libcamera_aidl.a" "$BUILD/aidl/obj/"*.o

log "编译 camera_metadata 与 provider"
"$CC" -O2 -fPIC -ffile-prefix-map="$TREE"=. \
    -I"$STAGE/include" \
    -I"$LIB/include/android/metadata" \
    -I"$LIB/include/android/system/core/include" \
    -c "$LIB/src/android/metadata/camera_metadata.c" \
    -o "$BUILD/camera_metadata.o"

"$CXX" -std=c++20 -O2 -fPIC -ffile-prefix-map="$TREE"=. \
    -I"$TREE/provider" \
    -I"$AIDL_INC" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_cpp" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_ndk" \
    -I"$AOSP/frameworks/native/libs/binder/ndk/include_platform" \
    -I"$STAGE/include" \
    -I"$LIB/include/android/hardware/libhardware/include" \
    -I"$LIB/include/android/metadata" \
    -I"$LIB/include/android/system/core/include" \
    "$TREE/provider/main.cpp" \
    "$TREE/provider/CameraProvider.cpp" \
    "$TREE/provider/CameraDevice.cpp" \
    "$TREE/provider/CameraSession.cpp" \
    -Wl,--start-group "$BUILD/aidl/libcamera_aidl.a" \
        "$BUILD/camera_metadata.o" "$STAGE/lib/libhardware.a" -Wl,--end-group \
    -L"$SYSROOT_ARCH_LIB" -Wl,--no-as-needed -lbinder_ndk -llog \
    -Wl,--unresolved-symbols=ignore-all -o "$BUILD/camera-provider"

log "整理产物"
mkdir -p "$OUT/bin/hw" "$OUT/lib64/hw" "$OUT/lib64/libcamera/ipa" \
    "$OUT/etc/camera/libcamera/ipa/softisp"
PROVIDER_BIN="$OUT/bin/hw/android.hardware.camera.provider-V1-service"
cp "$BUILD/camera-provider" "$PROVIDER_BIN"
"$STRIP" --strip-unneeded "$PROVIDER_BIN"
chmod 0755 "$PROVIDER_BIN"
cp "$BUILD/libcamera-install/vendor/lib64/libcamera-hal.so" \
    "$OUT/lib64/hw/camera.default.so"
cp "$BUILD/libcamera-install/vendor/lib64/libcamera.so" \
    "$BUILD/libcamera-install/vendor/lib64/libcamera-base.so" "$OUT/lib64/"
cp "$BUILD/libcamera-install/vendor/lib64/libcamera/ipa/ipa_softisp.so" \
    "$OUT/lib64/libcamera/ipa/"
"$STRIP" --strip-unneeded -o "$OUT/lib64/libc++_shared.so" \
    "$TC/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
cp "$TREE/config/camera_hal.yaml" "$OUT/etc/camera/libcamera/camera_hal.yaml"
cp "$BUILD/libcamera-install/vendor/etc/camera/libcamera/ipa/softisp/uncalibrated.yaml" \
    "$OUT/etc/camera/libcamera/ipa/softisp/"

log "完成"
