#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译相机调试应用 APK。使用宿主 JDK、Android SDK 的 d8、aapt2、
# zipalign 与 apksigner，android.jar 取 AOSP 的 system SDK，签名沿用
# AOSP 平台测试密钥。
set -euo pipefail
export TZ=UTC

AOSP_TREE="${STRAYLOAF_AOSP_TREE:-/mnt/aosp}"
SYSTEM_JAR="$AOSP_TREE/prebuilts/sdk/36/system/android.jar"
PLATFORM_KEY="$AOSP_TREE/build/target/product/security/platform.pk8"
PLATFORM_CERT="$AOSP_TREE/build/target/product/security/platform.x509.pem"
for file in "$SYSTEM_JAR" "$PLATFORM_KEY" "$PLATFORM_CERT"; do
    if [[ ! -f "$file" ]]; then
        echo "缺少 AOSP 文件: $file" >&2
        exit 1
    fi
done

WORK=.tmp
OUT=out
rm -rf "$WORK" "$OUT"
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/gen" "$OUT"

mapfile -t sources < <(find src -name '*.java' -print | sort)
if [[ ${#sources[@]} -eq 0 ]]; then
    echo "缺少 Java 源文件" >&2
    exit 1
fi
javac --release 17 -encoding UTF-8 -cp "$SYSTEM_JAR" \
    -d "$WORK/classes" "${sources[@]}"

mapfile -t classes < <(find "$WORK/classes" -name '*.class' -print | sort)
d8 --min-api 36 --lib "$SYSTEM_JAR" --output "$WORK/dex" "${classes[@]}"

aapt2 link -o "$WORK/unsigned.apk" \
    --manifest AndroidManifest.xml \
    -I "$SYSTEM_JAR"

# APK 内条目的时间戳固定，重复构建得到相同字节
touch -d '1980-01-01 00:00:00 UTC' "$WORK/dex/classes.dex"
zip -q -j -X "$WORK/unsigned.apk" "$WORK/dex/classes.dex"
zipalign -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"
apksigner sign \
    --key "$PLATFORM_KEY" \
    --cert "$PLATFORM_CERT" \
    --out "$OUT/StrayLoafCamera.apk" \
    "$WORK/aligned.apk"
apksigner verify "$OUT/StrayLoafCamera.apk"
