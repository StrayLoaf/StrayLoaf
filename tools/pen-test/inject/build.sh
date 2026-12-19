#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译 peninject 为 arm64-v8a 可执行文件，用于写入虚拟手写笔事件。
set -euo pipefail

cd "$(dirname "$0")"

SDK="${ANDROID_SDK_ROOT:-${ANDROID_HOME:-/opt/android-sdk}}"
if [[ ! -d "$SDK/ndk" ]]; then
    echo "找不到 Android NDK：$SDK/ndk" >&2
    exit 1
fi

find_clang() {
    find "$1/toolchains/llvm/prebuilt" -maxdepth 3 -name 'aarch64-linux-android24-clang' 2>/dev/null | head -1 || true
}

NDK_VERSION="${NDK_VERSION:-}"
CLANG=""
if [[ -n "$NDK_VERSION" ]]; then
    NDK="$SDK/ndk/$NDK_VERSION"
    CLANG="$(find_clang "$NDK")"
else
    for candidate in $(find -L "$SDK/ndk" -maxdepth 1 -mindepth 1 -type d | sort -Vr); do
        CLANG="$(find_clang "$candidate")"
        if [[ -n "$CLANG" ]]; then
            NDK="$candidate"
            break
        fi
    done
fi
if [[ -z "$CLANG" ]]; then
    echo "在 $SDK/ndk 下找不到 aarch64 的 minSdk 24 clang 包装脚本" >&2
    exit 1
fi

mkdir -p out
"$CLANG" -O2 -Wall -Wextra -Werror -fPIE -pie -o out/peninject peninject.c
echo "peninject: $(realpath out/peninject)"
