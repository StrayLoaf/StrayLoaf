#!/usr/bin/env bash
# 从 HarmonyOS 取回传感器配置与注册表，按 hexagonrpcd 的目录布局展开。
#
# 用法：tools/device/sensor-files-pull.sh <目标目录>
#
# 目标目录即 hexagonrpcd 的 -R 根目录，例如 SD 根文件系统上的
# /usr/share/qcom/sm8250/HUAWEI/dby-w09。生成的结构：
#
#   sensors/config/     原厂 /vendor/etc/sensors/config
#   sensors/sns_reg.conf 原厂 /vendor/etc/sensors/sns_reg_config
#   sensors/persist/    原厂 /mnt/vendor/persist/sensors/registry
#
# 设备需要处于 HarmonyOS 且已取得 root。
set -euo pipefail

DEST="${1:?用法: $0 <目标目录>}"
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)

# 中间数据放在仓库的 .tmp/，退出时清理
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
# -T 把源目录内容合并到目标目录，重复执行不会生成 config/config 或
# persist/registry 这类嵌套目录。
cp -rT "$TMP/vendor/etc/sensors/config" "$DEST/sensors/config"
cp "$TMP/vendor/etc/sensors/sns_reg_config" "$DEST/sensors/sns_reg.conf"
cp -rT "$TMP/mnt/vendor/persist/sensors/registry" "$DEST/sensors/persist"

# 原厂 placement 全为零，桌面自动旋转会相差 180°；用仓库里按 orient 修正过的版本覆盖
if [ -f "$HERE/dby-w09/t1000_0_platform.placement" ]; then
	cp "$HERE/dby-w09/t1000_0_platform.placement" \
		"$DEST/sensors/persist/registry/t1000_0_platform.placement"
	echo "已覆盖 t1000_0_platform.placement"
fi

echo "完成：$(find "$DEST/sensors" -maxdepth 2 -type d | wc -l) 个目录"
