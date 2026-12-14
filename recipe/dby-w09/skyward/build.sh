#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Skyward 的构建：设备侧二进制与宿主打包器各编一遍，再由打包器把用户态叠进原厂
# recovery_vendor。mix 铺好源码树、铺进 stock/ 与 devices/ 之后执行本脚本，产物
# 写在 out/ 下，由配方的 outputs 收集。
#
# 打包交给上游自带的 skyward-pack：叠加层的内容（恢复入口的同名符号链接、prop.default
# 里 adb 的取值、adbd 的 override、USB 与 MTP 的 init 规则、等宽字体与许可）都由它按
# devices/dby-w09.toml 决定，配方不另写一份。

set -euo pipefail

# 1. 设备侧二进制。目标三元组与平台级别取自 NDK，cargo ndk 按 ANDROID_NDK_HOME 找工具链。
cargo ndk -t arm64-v8a --platform 30 build --release -p skyward

# 2. 宿主打包器：叠加层在原厂镜像上追加条目并按分区尺寸收尾，只在宿主上跑。
cargo build --release -p skyward-pack

# 3. 叠加层。--ramdisk 给出首段 ramdisk，用于核对字体与 prop.default 的取值来源。
mkdir -p out
./target/release/skyward-pack vendor \
  --stock stock/recovery_vendor.img \
  --ramdisk stock/recovery_ramdisk.img \
  --binary target/aarch64-linux-android/release/skyward \
  --config devices/dby-w09.toml \
  --mono resources/fonts/KirkMono-Regular.ttf \
  --mono-license resources/fonts/KirkMono-OFL.txt \
  --out out/recovery_vendor.img
