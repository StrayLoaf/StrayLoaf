#!/usr/bin/env bash
set -euo pipefail

DEST="${1:?用法: $0 <目标目录>}"
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)

mkdir -p "$REPO/.tmp"
TMP=$(mktemp -d "$REPO/.tmp/sensor-pull.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "== 打包设备侧文件"
adb shell su -c 'tar -cf /data/local/tmp/sensor-files.tar \
	vendor/etc/sensors mnt/vendor/persist/sensors/registry'

echo "== 取回"
adb pull /data/local/tmp/sensor-files.tar "$TMP/" >/dev/null
adb shell su -c 'rm -f /data/local/tmp/sensor-files.tar'

echo "== 摊开到 $DEST"
tar -xf "$TMP/sensor-files.tar" -C "$TMP"
mkdir -p "$DEST/sensors"
cp -rT "$TMP/vendor/etc/sensors/config" "$DEST/sensors/config"
cp "$TMP/vendor/etc/sensors/sns_reg_config" "$DEST/sensors/sns_reg.conf"
cp -rT "$TMP/mnt/vendor/persist/sensors/registry" "$DEST/sensors/persist"

if [ -f "$HERE/dby-w09/t1000_0_platform.placement" ]; then
	cp "$HERE/dby-w09/t1000_0_platform.placement" \
		"$DEST/sensors/persist/registry/t1000_0_platform.placement"
	echo "已覆盖 t1000_0_platform.placement"
fi

echo "完成：$(find "$DEST/sensors" -maxdepth 2 -type d | wc -l) 个目录"
