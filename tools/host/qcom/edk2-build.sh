#!/usr/bin/env bash
# 在 edk2-msm 源码树里准备输入并编译 DBY-W09 的 EDK2 固件。
#
# 配方以 build.script 调用本脚本，工作目录固定为源码树根：
#
#   tools/host/qcom/edk2-build.sh -d dby-w09
#
# 输入由配方的 build.files 摆放：vendor/xbl.img 与
# Platform/<厂商>/<SoC>/FdtBlob_compat/<设备>.dts。厂商、SoC 与设备名从设备 conf 推出，
# 脚本依次做三件事：
#
#   1. 用同目录的 xbl-fv.py 从 xbl.img 提取厂商 DXE 驱动与 depex，覆盖到
#      Platform/EFI_Binaries/Drivers/<soc>/，FDF 里引用的路径因此保持不变；
#   2. 用 dtc 编译设备树，产物既作为 FV 里的 FdtBlob，也作为 boot image 的 dtb 段；
#   3. 调用 build.sh。SimpleInit 的内建 rootfs 留给它自己生成：rootfs_data.o 须用交叉 ld
#      打包，而 build.sh 在导出 CROSS_COMPILE 之后才调用 gen-rootfs-source.sh，工具与顺序
#      都对得上；提前单独生成再传 --skip-rootfs-gen 会跳过它先把 po/ 编成 .mo 的一步。
#
# EXTRA_OPTFLAGS 缺省取 -Wno-error -std=gnu17：宿主 GCC 16 按 C23 处理，
# BaseTools 的旧代码与 Pccts 的 K&R 写法依赖这两项。SOURCE_DATE_EPOCH 由调用方
# （oven 的 crumb.repro_env）注入，脚本不设置时间，产物与执行次数无关。
#
# 产物（相对源码树根）：
#   workspace/Build/<设备>/RELEASE_CLANG38/FV/<SoC>_UEFI.fd
#   tools/BootShim/BootShim.bin
#   Platform/<厂商>/<SoC>/FdtBlob_compat/<设备>.dtb
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TREE=$(pwd)

die() {
	printf '%s\n' "$*" >&2
	exit 1
}

log() { printf '== %s\n' "$*" >&2; }

# 设备名用于定位 conf 与产物目录；-d 与其余参数一并转给 build.sh
DEVICE=
BUILD_ARGS=("$@")
while (($#)); do
	case $1 in
	-d | --device)
		DEVICE=${2:-}
		[[ -n $DEVICE ]] || die "选项 $1 需要设备名"
		shift 2
		;;
	--)
		shift
		break
		;;
	*) shift ;;
	esac
done
[[ -n $DEVICE ]] || die "缺少 -d <设备>，例如 -d dby-w09"

CONF=configs/devices/$DEVICE.conf
[[ -f $CONF ]] || die "源码树里没有 $CONF，先应用配方补丁"
# shellcheck source=/dev/null
. "$CONF"
SOC=${SOC_PLATFORM,,}
# 平台目录按 build.sh 的 SOC_PLATFORM_L 用小写，固件文件名用原始大写
DTS=$TREE/Platform/$VENDOR_NAME/$SOC/FdtBlob_compat/$PLATFORM_NAME.dts
DTB=${DTS%.dts}.dtb
DRIVER_DIR=Platform/EFI_Binaries/Drivers/$SOC

export CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
export EXTRA_OPTFLAGS=${EXTRA_OPTFLAGS:--Wno-error -std=gnu17}

[[ -f $TREE/vendor/xbl.img ]] || die "缺少 vendor/xbl.img，配方应先把它摆进来"
[[ -f $DTS ]] || die "缺少设备树源 $DTS"
command -v python3 >/dev/null || die "缺少 python3"
command -v dtc >/dev/null || die "缺少 dtc"
command -v "${CROSS_COMPILE}gcc" >/dev/null || die "缺少 ${CROSS_COMPILE}gcc"

log "提取厂商 DXE 驱动"
python3 "$HERE/xbl-fv.py" vendor/xbl.img --out-dir "$DRIVER_DIR" --meta-dir .meta

log "编译设备树"
dtc -q -I dts -O dtb -o "$DTB" "$DTS"

# build.sh 把 WORKSPACE 定成 <OUTDIR>/workspace，所以 -O 给源码树根时，
# 固件落在 workspace/Build 下
log "编译固件"
./build.sh -O "$TREE" "${BUILD_ARGS[@]}"

FD=$TREE/workspace/Build/$DEVICE/RELEASE_CLANG38/FV/${SOC_PLATFORM}_UEFI.fd
BOOTSHIM=$TREE/tools/BootShim/BootShim.bin
for artifact in "$FD" "$BOOTSHIM" "$DTB"; do
	[[ -f $artifact ]] || die "缺少产物 $artifact"
done

log "FD $(stat -c %s "$FD") 字节：$FD"
log "BootShim $(stat -c %s "$BOOTSHIM") 字节：$BOOTSHIM"
log "设备树 $(stat -c %s "$DTB") 字节：$DTB"
