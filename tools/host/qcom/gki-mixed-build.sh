#!/usr/bin/env bash
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TREE=$(pwd)
ROLE=${1:-ack}
JOBS=${JOBS:-$(nproc)}
export LOCALVERSION=""

log() { printf '== %s\n' "$*" >&2; }
die() { printf '%s\n' "$*" >&2; exit 1; }

ACK=
for candidate in "$TREE"/../../../prepare/src/"$ROLE"/*; do
	[[ -d $candidate ]] || continue
	[[ -z $ACK ]] || die "prepare 里 $ROLE 原料存在多个版本: $candidate"
	ACK=$candidate
done
[[ -n $ACK ]] || die "找不到 prepare/src/$ROLE 源码树"
[[ -f $TREE/Image ]] || die "缺少官方 Image"
[[ -f $TREE/vmlinux.symvers ]] || die "缺少官方 vmlinux.symvers"
[[ -f $TREE/System.map ]] || die "缺少官方 System.map"
[[ -f $TREE/board.fragment ]] || die "配方未铺入 board.fragment"
[[ -f $TREE/modules.list ]] || die "配方未铺入 modules.list"
[[ -n ${KERNEL_RELEASE:-} ]] || die "缺少 KERNEL_RELEASE"

for entry in "$TREE"/* "$TREE"/.[!.]*; do
	[[ -e $entry ]] || continue
	case $(basename "$entry") in
	Image | vmlinux.symvers | System.map | modules.builtin | modules.builtin.modinfo | headers | system_dlkm | dts | include | board.fragment | diag-panel.fragment | modules.list)
		continue
		;;
	esac
	rm -rf "$entry"
done
rm -rf "$TREE/include/config" "$TREE/include/generated"

make_ack() {
	make -C "$ACK" O="$TREE" ARCH=arm64 LLVM=1 "$@"
}

log "提取官方配置并叠加板级片段"
bash "$ACK/scripts/extract-ikconfig" "$TREE/Image" >"$TREE/.config"
sed -i -E 's/^(CONFIG_[A-Za-z0-9_]+)=m$/# \1 is not set/' "$TREE/.config"
BASE_VERSION=$(make_ack -s kernelversion)
case $KERNEL_RELEASE in
"$BASE_VERSION"-*) ;;
*) die "KERNEL_RELEASE 与源码版本不一致: $KERNEL_RELEASE ($BASE_VERSION)" ;;
esac
KERNEL_SUFFIX=${KERNEL_RELEASE#"$BASE_VERSION"}
bash "$ACK/scripts/config" --file "$TREE/.config" --set-str LOCALVERSION "$KERNEL_SUFFIX"
bash "$ACK/scripts/config" --file "$TREE/.config" -d LOCALVERSION_AUTO
fragments=("$TREE"/*.fragment)
((${#fragments[@]})) || die "配方未铺入任何 Kconfig 片段"
bash "$ACK/scripts/kconfig/merge_config.sh" -m -O "$TREE" "$TREE/.config" "${fragments[@]}" >/dev/null
make_ack olddefconfig >/dev/null
make_ack syncconfig >/dev/null
make_ack -j"$JOBS" modules_prepare

log "覆盖官方 kernel-headers 并写回发布版本"
cp -a "$TREE/headers/." "$TREE/"
make_ack syncconfig >/dev/null
printf '%s\n' "$KERNEL_RELEASE" >"$TREE/include/config/kernel.release"
printf '#define UTS_RELEASE "%s"\n' "$KERNEL_RELEASE" >"$TREE/include/generated/utsrelease.h"

log "提取官方 system_dlkm 导出符号"
flat_modules=$TREE/system_dlkm/flatten/lib/modules
[[ -d $flat_modules ]] || die "缺少 system_dlkm 扁平模块目录"
find "$flat_modules" -maxdepth 1 -type f -name '*.ko' -printf '%f\n' \
	| sed 's/\.ko$//' | sort >"$TREE/system_dlkm.modules"
[[ -s $TREE/system_dlkm.modules ]] || die "system_dlkm 模块清单为空"
python3 "$HERE/ko-symvers.py" --output "$TREE/system_dlkm.symvers" "$flat_modules"/*.ko
[[ -s $TREE/system_dlkm.symvers ]] || die "system_dlkm 导出符号表为空"
cat "$TREE/vmlinux.symvers" "$TREE/system_dlkm.symvers" >"$TREE/vmlinux.symvers.merged"
mv "$TREE/vmlinux.symvers.merged" "$TREE/vmlinux.symvers"

log "混合构建板级模块"
cp "$HERE/modpost-filter.py" "$TREE/scripts/mod/modpost-filter.py"
chmod +x "$TREE/scripts/mod/modpost-filter.py"
GKI_MODPOST_REAL="$TREE/scripts/mod/modpost" \
	GKI_MODPOST_SKIP_FILE="$TREE/system_dlkm.modules" \
	make_ack -j"$JOBS" KBUILD_MIXED_TREE="$TREE" \
	MODPOST="$TREE/scripts/mod/modpost-filter.py" modules
[[ -f $TREE/modules-only.symvers ]] || die "混合构建没有生成 modules-only.symvers"
cat "$TREE/vmlinux.symvers" "$TREE/modules-only.symvers" >"$TREE/Module.symvers"

log "收集官方 system_dlkm 模块并删除同名本地副本"
{
	cut -f2 "$TREE/vmlinux.symvers"
	sed -n 's/^alias symbol:\([^ ]*\) .*/\1/p' \
		"$TREE/system_dlkm/lib/modules/$KERNEL_RELEASE/modules.symbols"
	cut -f2 "$TREE/modules-only.symvers"
} | sort -u >"$TREE/kmi.exports"
mkdir -p "$TREE/gki-modules"
declare -A official_modules=()
while IFS= read -r name; do
	[[ -n $name ]] || continue
	official_modules["$name"]=1
	cp "$flat_modules/$name.ko" "$TREE/gki-modules/$name.ko"
done <"$TREE/system_dlkm.modules"
while IFS= read -r -d '' path; do
	base=${path##*/}
	name=${base%.ko}
	[[ -n ${official_modules[$name]:-} ]] || continue
	rm -f -- "$path"
done < <(find "$TREE" \( -path "$TREE/gki-modules" -o -path "$TREE/system_dlkm" \) -prune \
	-o -name '*.ko' -type f -print0)
rm -rf "$TREE/system_dlkm"

log "复制官方 KMI 符号表"
mkdir -p "$TREE/gki-kmi"
cp "$ACK/gki/aarch64/symbols/qcom" "$TREE/gki-kmi/qcom"

log "用 ACK 源码编译板级设备树"
mkdir -p "$TREE/dtb"
for dts in "$TREE"/dts/sm8250-huawei-dby-w09*.dts; do
	[[ -f $dts ]] || die "缺少板级设备树源文件"
	base=$(basename "$dts" .dts)
	clang -E -P -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
		-I "$TREE/dts" -I "$TREE/include" -I "$ACK/include" \
		-I "$ACK/arch/arm64/boot/dts/qcom" "$dts" -o "$TREE/dtb/$base.dts.tmp"
	DTC=$TREE/scripts/dtc/dtc
	[[ -x $DTC ]] || DTC=dtc
	"$DTC" -q -I dts -O dtb -o "$TREE/dtb/$base.dtb" "$TREE/dtb/$base.dts.tmp"
	rm -f "$TREE/dtb/$base.dts.tmp"
done
[[ -f $TREE/dtb/sm8250-huawei-dby-w09.dtb ]] || die "板级设备树编译没有产出主 dtb"
log "完成：$(find "$TREE" -name '*.ko' | wc -l) 个模块，$(find "$TREE/dtb" -name '*.dtb' | wc -l) 份 dtb"
