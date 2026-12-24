#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later

set -euo pipefail

cargo ndk -t arm64-v8a --platform 30 build --release -p skyward

cargo build --release -p skyward-pack

mkdir -p out
./target/release/skyward-pack vendor \
  --stock stock/recovery_vendor.img \
  --ramdisk stock/recovery_ramdisk.img \
  --binary target/aarch64-linux-android/release/skyward \
  --config devices/dby-w09.toml \
  --mono resources/fonts/KirkMono-Regular.ttf \
  --mono-license resources/fonts/KirkMono-OFL.txt \
  --out out/recovery_vendor.img
