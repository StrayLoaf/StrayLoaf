#!/usr/bin/env bash
# 从 U-Boot 的 fastboot 启动 FIT 镜像。
#
# U-Boot 的 fastboot 后端只能写 scsi 0 上的分区，且主机端 fastboot boot
# 会把非 Android 镜像重新封装，因此改用：写入暂存分区 -> 读回内存 -> bootm。
#
# 暂存分区必须选 HarmonyOS 不挂载、也不参与 AVB 校验的分区。
# 早期版本使用 cache，FIT 覆盖其 ext4 超级块后，鸿蒙 fs_mgr_mount_all 因
# 挂载 /cache 失败返回 FS_MGR_MNTALL_FAIL，init 跳过 FscryptInstallKeyring，
# 随后 enablefilecrypto 找不到 fscrypt keyring，系统反复重启。
# 现改用 24 MiB 的 reserved3，可用 STAGE_PART 覆盖。
#
# 用法：tools/host/boot-linux.sh [--wait] [fit 文件]
#   --wait  启动后等待设备通过 USB 控制台上报 wlan0 地址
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

# cache 与 log 是鸿蒙的必挂载项，FIT 覆盖其开头会触发 enablefilecrypto 循环。
case "$STAGE_PART" in
cache | log)
	die "暂存分区 $STAGE_PART 由 HarmonyOS 挂载，拒绝使用"
	;;
esac

# U-Boot 的 bootm 不读取 FIT 配置里的 bootargs，必须提前写入环境变量。
# console=tty0 让 fbcon 绘制内核日志；
# root=PARTUUID 指向 SD 卡上的 f2fs 根文件系统，缺少该参数时内核找不到根并 panic；
# clk_ignore_unused / pd_ignore_unused 保住引导阶段点亮的显示时钟与电源域；
# 注意：iommu.passthrough=1 会导致本机启动卡死，暂不加入。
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
# '$cs' 由 U-Boot 环境变量展开，不能在主机侧展开
# shellcheck disable=SC2016
fastboot oem run:scsi read "$FIT_ADDR" '$cs' "$(printf '0x%x' "$BLOCKS")"

echo "== 启动 FIT"
# 内核接管后 USB 会话会断开，这里忽略 fastboot 的返回码
fastboot oem run:bootm "$FIT_ADDR" || true

if ((WAIT)); then
	log "等待设备启动并取得 wlan0 地址"
	ip=$(device_ip_from_console) || die "未取得设备 IP"
	printf '%s\n' "$ip"
fi
