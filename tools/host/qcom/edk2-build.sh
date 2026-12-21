#!/usr/bin/env bash
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TREE=$(pwd)

die() {
	printf '%s\n' "$*" >&2
	exit 1
}

log() { printf '== %s\n' "$*" >&2; }

DEVICE=
DROP_DEPEX=()
ADD_DEPEX=()
EFIFS_ROOT=
BUILD_ARGS=()
while (($#)); do
	case $1 in
	-d | --device)
		DEVICE=${2:-}
		[[ -n $DEVICE ]] || die "选项 $1 需要设备名"
		BUILD_ARGS+=("$1" "$2")
		shift 2
		;;
	--drop-depex)
		[[ -n ${2:-} ]] || die "选项 $1 需要 <驱动>=<GUID>"
		DROP_DEPEX+=("$2")
		shift 2
		;;
	--add-depex)
		[[ -n ${2:-} ]] || die "选项 $1 需要 <驱动>=<GUID>"
		ADD_DEPEX+=("$2")
		shift 2
		;;
	--efifs-root)
		[[ -n ${2:-} ]] || die "选项 $1 需要路径"
		EFIFS_ROOT=$2
		shift 2
		;;
	--)
		shift
		BUILD_ARGS+=("$@")
		break
		;;
	*)
		BUILD_ARGS+=("$1")
		shift
		;;
	esac
done
[[ -n $DEVICE ]] || die "缺少 -d <设备>，例如 -d dby-w09"

CONF=configs/devices/$DEVICE.conf
[[ -f $CONF ]] || die "源码树里没有 $CONF，先应用配方补丁"
# shellcheck source=/dev/null
. "$CONF"
SOC=${SOC_PLATFORM,,}
DTS=$TREE/Platform/$VENDOR_NAME/$SOC/FdtBlob_compat/$PLATFORM_NAME.dts
DTB=${DTS%.dts}.dtb
DRIVER_DIR=Platform/EFI_Binaries/Drivers/$SOC
CONFIG_DIR=Platform/EFI_Binaries/Configs/$SOC

export CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
export EXTRA_OPTFLAGS=${EXTRA_OPTFLAGS:--Wno-error -std=gnu17}

[[ -f $TREE/vendor/xbl.img ]] || die "缺少 vendor/xbl.img，配方应先把它摆进来"
[[ -f $DTS ]] || die "缺少设备树源 $DTS"
command -v python3 >/dev/null || die "缺少 python3"
command -v dtc >/dev/null || die "缺少 dtc"
command -v "${CROSS_COMPILE}gcc" >/dev/null || die "缺少 ${CROSS_COMPILE}gcc"

log "提取厂商 DXE 驱动与配置档"
python3 "$HERE/xbl-fv.py" vendor/xbl.img \
	--out-dir "$DRIVER_DIR" --config-dir "$CONFIG_DIR" --meta-dir .meta

if ((${#DROP_DEPEX[@]})); then
	log "修正厂商依赖表达式"
	for drop in "${DROP_DEPEX[@]}"; do
		[[ $drop == *=* ]] || die "选项 --drop-depex 的值应是 <驱动>=<GUID>，收到 $drop"
		ui=${drop%%=*}
		guid=${drop#*=}
		depex=$DRIVER_DIR/$ui/$ui.depex
		[[ -f $depex ]] || die "提取结果里没有 $depex"
		python3 "$HERE/depex-drop.py" "$depex" "$guid"
	done
fi

if ((${#ADD_DEPEX[@]})); then
	log "追加厂商依赖项"
	for add in "${ADD_DEPEX[@]}"; do
		[[ $add == *=* ]] || die "选项 --add-depex 的值应是 <驱动>=<GUID>，收到 $add"
		ui=${add%%=*}
		guid=${add#*=}
		depex=$DRIVER_DIR/$ui/$ui.depex
		[[ -f $depex ]] || die "提取结果里没有 $depex"
		python3 "$HERE/depex-drop.py" "$depex" --add "$guid"
	done
fi

log "编译设备树"
dtc -q -I dts -O dtb -o "$DTB" "$DTS"

if [[ -z $EFIFS_ROOT ]]; then
	for candidate in "$TREE"/../../../prepare/src/efifs/*; do
		[[ -d $candidate ]] && EFIFS_ROOT=$candidate
	done
fi
[[ -n $EFIFS_ROOT && -d $EFIFS_ROOT ]] || die "找不到 efifs 原料目录，用 --efifs-root 指定"
[[ -f $EFIFS_ROOT/EfiFsPkg/F2fs.inf ]] || die "efifs 原料里缺少 EfiFsPkg/F2fs.inf"
log "铺设 EfiFs 的 f2fs 驱动"
rm -rf "$TREE/EfiFsPkg"
cp -a "$EFIFS_ROOT" "$TREE/EfiFsPkg"

log "应用 EfiFs 附带的 GRUB 补丁并定位 GRUB 的头文件"
git -C "$TREE/EfiFsPkg" apply --directory=grub -p1 "$TREE/EfiFsPkg/0001-GRUB-fixes.patch"
"$TREE/EfiFsPkg/set_grub_cpu.sh" aarch64
cp "$TREE/EfiFsPkg/config.h" "$TREE/EfiFsPkg/grub/config.h"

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
