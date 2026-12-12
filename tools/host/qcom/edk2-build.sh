#!/usr/bin/env bash
# 在 edk2-msm 源码树里准备输入并编译 DBY-W09 的 EDK2 固件。
#
# 配方以 build.script 调用本脚本，工作目录固定为源码树根：
#
#   tools/host/qcom/edk2-build.sh -d dby-w09 \
#       --drop-depex UsbfnDwc3Dxe=76b95dad-1e66-4d98-9ce7-b294d9596895 \
#       --add-depex UsbConfigDxe=6edc8a6d-2663-43cd-90ff-4621ffd10df5
#
# 输入由配方的 build.files 摆放：vendor/xbl.img 与
# Platform/<厂商>/<SoC>/FdtBlob_compat/<设备>.dts。厂商、SoC 与设备名从设备 conf 推出，
# 脚本依次做五件事：
#
#   1. 用同目录的 xbl-fv.py 从 xbl.img 提取厂商 DXE 驱动、depex 与运行时配置档，覆盖到
#      Platform/EFI_Binaries/Drivers/<soc>/ 与 Platform/EFI_Binaries/Configs/<soc>/，
#      FDF 里引用的路径因此保持不变；
#   2. 按 --drop-depex 的清单删掉厂商 depex 里不属于本机的依赖，按 --add-depex 追加
#      厂商 depex 里缺的提供者，见 depex-drop.py；
#   3. 用 dtc 编译设备树，产物既作为 FV 里的 FdtBlob，也作为 boot image 的 dtb 段；
#   4. 调用 build.sh。SimpleInit 的内建 rootfs 留给它自己生成：rootfs_data.o 须用交叉 ld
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

# 设备名用于定位 conf 与产物目录；--drop-depex 与 --add-depex 由本脚本消费，
# 其余参数转给 build.sh
DEVICE=
DROP_DEPEX=()
ADD_DEPEX=()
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
# 平台目录按 build.sh 的 SOC_PLATFORM_L 用小写，固件文件名用原始大写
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

# 厂商 depex 里留着别的平台家族的依赖时，删项让驱动进入待派发状态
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

# 厂商驱动在入口处 LocateProtocol 查询的协议不在 depex 里时，缺提供者会先装出接口、
# 随后卸载，协议条目留下悬空指针。追加这一项让驱动停在待派发，故障因此可判读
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
