#!/usr/bin/env bash
# 把 evreader（以及自测用的 evinject）编译为 arm64-v8a 可执行文件，输出 out/。
# 依赖 Android SDK 的 NDK，不依赖 Gradle 与 CMake。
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
	# 本机常有只创建了目录而未安装工具链的 NDK 版本，逐个尝试直到找到可用的一项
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
CFLAGS=(-O2 -Wall -Wextra -Werror -fPIE -pie)

"$CLANG" "${CFLAGS[@]}" -o out/evreader evreader.c
"$CLANG" "${CFLAGS[@]}" -o out/evinject test/evinject.c

echo "evreader: $(realpath out/evreader)"
echo "evinject: $(realpath out/evinject)"
