#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# 编译配件伴随应用 APK。依赖宿主 JDK 的 javac、Android SDK 的 aapt2、d8、
# zipalign 与 apksigner；android.jar 取 AOSP 的 system SDK，签名使用与
# GSI framework-res 相同的平台测试密钥。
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

WORK=build
OUT=out
rm -rf "$WORK" "$OUT"
mkdir -p "$WORK/classes" "$WORK/dex" "$WORK/gen" "$OUT"

aapt2 compile --dir res -o "$WORK/res.zip"
aapt2 link \
    --manifest AndroidManifest.xml \
    -I "$SYSTEM_JAR" \
    --java "$WORK/gen" \
    -o "$WORK/unsigned.apk" \
    "$WORK/res.zip"

mapfile -t sources < <(find src "$WORK/gen" -name '*.java' -print | sort)
javac --release 17 -encoding UTF-8 -cp "$SYSTEM_JAR" -d "$WORK/classes" "${sources[@]}"

mapfile -t classes < <(find "$WORK/classes" -name '*.class' -print | sort)
d8 --min-api 36 --lib "$SYSTEM_JAR" --output "$WORK/dex" "${classes[@]}"

# APK 内条目的时间戳固定，重复构建得到相同的字节
touch -d '1980-01-01 00:00:00 UTC' "$WORK/dex/classes.dex"
zip -q -j -X "$WORK/unsigned.apk" "$WORK/dex/classes.dex"
zipalign -f 4 "$WORK/unsigned.apk" "$WORK/aligned.apk"
apksigner sign \
    --key "$PLATFORM_KEY" \
    --cert "$PLATFORM_CERT" \
    --out "$OUT/StrayLoafAccessory.apk" \
    "$WORK/aligned.apk"
apksigner verify "$OUT/StrayLoafAccessory.apk"
