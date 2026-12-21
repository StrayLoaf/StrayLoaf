#!/usr/bin/env bash
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=lib.sh
# shellcheck disable=SC1091
. "$HERE/lib.sh"

WAIT=0
while (($#)); do
	case $1 in
	--wait)
		WAIT=1
		shift
		;;
	--)
		shift
		break
		;;
	-*) die "未知选项：$1" ;;
	*) break ;;
	esac
done

FIT="${1:-.tmp/build/dby-w09.itb}"
FIT_ADDR=0x98000000
STAGE_PART="${STAGE_PART:-reserved3}"

case "$STAGE_PART" in
cache | log)
	die "暂存分区 $STAGE_PART 由 HarmonyOS 挂载，拒绝使用"
	;;
esac

BOOTARGS="${BOOTARGS:-console=tty0 loglevel=7 panic=10 clk_ignore_unused pd_ignore_unused root=PARTUUID=bc2bb445-3790-4126-8d1d-60b56aaa53ae rw rootwait rootfstype=f2fs}"

[ -f "$FIT" ] || {
	echo "找不到镜像：$FIT" >&2
	exit 1
}

SIZE=$(stat -c '%s' "$FIT")
BLOCKS=$(((SIZE + 511) / 512))

echo "== 刷入暂存分区 $STAGE_PART：$FIT（$SIZE 字节，$BLOCKS 块）"
fastboot flash "$STAGE_PART" "$FIT"

echo "== 设置 bootargs"
fastboot oem run:"setenv bootargs '$BOOTARGS'"

echo "== 查询 $STAGE_PART 起始块"
fastboot oem run:part start scsi 0 "$STAGE_PART" cs

echo "== 读入内存 $FIT_ADDR"
# shellcheck disable=SC2016
fastboot oem run:scsi read "$FIT_ADDR" '$cs' "$(printf '0x%x' "$BLOCKS")"

echo "== 启动 FIT"
fastboot oem run:bootm "$FIT_ADDR" || true

if ((WAIT)); then
	log "等待设备启动并取得 wlan0 地址"
	ip=$(device_ip_from_console) || die "未取得设备 IP"
	printf '%s\n' "$ip"
fi
