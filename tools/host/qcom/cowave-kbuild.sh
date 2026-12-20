#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

TREE=$(pwd)
JOBS=${JOBS:-$(nproc)}
PROFILE=${BUILD_PROFILE:-dev}
KERNEL_LOCALVERSION=${KERNEL_LOCALVERSION:-}
KERNEL_RELEASE=${KERNEL_RELEASE:-}
SIGNING_KEY=${KBUILD_SIGNING_KEY:-}
SIGNING_CERT=${KBUILD_SIGNING_CERT:-}
BUILD_USER=${KBUILD_BUILD_USER:-}
BUILD_HOST=${KBUILD_BUILD_HOST:-}
export LOCALVERSION=""

log() { printf '== %s\n' "$*" >&2; }
die() { printf '%s\n' "$*" >&2; exit 1; }

[[ -n $KERNEL_LOCALVERSION && -n $KERNEL_RELEASE ]] || die "缺少 KERNEL_LOCALVERSION 或 KERNEL_RELEASE"
[[ -n $SIGNING_KEY ]] || die "缺少 KBUILD_SIGNING_KEY"
[[ -n $SIGNING_CERT ]] || die "缺少 KBUILD_SIGNING_CERT"
[[ -n $BUILD_USER && -n $BUILD_HOST ]] || die "缺少 KBUILD_BUILD_USER 或 KBUILD_BUILD_HOST"
[[ -f $SIGNING_KEY ]] || die "签名私钥缺失: $SIGNING_KEY"
[[ -f $SIGNING_CERT ]] || die "签名证书缺失: $SIGNING_CERT"
[[ $(stat -c '%a' "$SIGNING_KEY") == "600" ]] || die "签名私钥权限须为 0600: $SIGNING_KEY"
[[ -f $TREE/Makefile ]] || die "工作目录缺少 ACK 源码: $TREE"

make_ack() {
	make -C "$TREE" ARCH=arm64 LLVM=1 "$@"
}

assert_config() {
	local key=$1 expected=$2 line
	if [[ $expected == "not set" ]]; then
		line="# $key is not set"
	else
		line="$key=$expected"
	fi
	grep -Fxq "$line" "$TREE/.config" || die "配置断言失败: 期望 $line"
}

assert_fragment() {
	local fragment=$1 line key value
	[[ -f $fragment ]] || die "Kconfig 片段缺失: $fragment"
	while IFS= read -r line || [[ -n $line ]]; do
		line=${line%$'\r'}
		case $line in
		"# CONFIG_"*" is not set")
			key=${line#\# }
			key=${key% is not set}
			assert_config "$key" "not set"
			;;
		CONFIG_*=*)
			key=${line%%=*}
			value=${line#*=}
			assert_config "$key" "$value"
			;;
		esac
	done <"$fragment"
}

PREPARE_SRC=$(cd "$TREE/../../.." && pwd)/prepare/src
shopt -s nullglob
sukisu_dirs=("$PREPARE_SRC"/sukisu/*/kernel)
shopt -u nullglob
if ((${#sukisu_dirs[@]} > 1)); then
	die "prepare 里 sukisu 原料存在多个版本: ${sukisu_dirs[*]}"
fi
if ((${#sukisu_dirs[@]} == 1)); then
	log "接入 SukiSU-Nova builtin"
	rm -rf "$TREE/drivers/kernelsu"
	cp -a "${sukisu_dirs[0]}" "$TREE/drivers/kernelsu"
	if ! grep -q 'kernelsu' "$TREE/drivers/Makefile"; then
		printf '%s\n' '' "obj-\$(CONFIG_KSU) += kernelsu/" >>"$TREE/drivers/Makefile"
	fi
	if ! grep -q 'drivers/kernelsu/Kconfig' "$TREE/drivers/Kconfig"; then
		sed -i '/^endmenu/i source "drivers/kernelsu/Kconfig"' "$TREE/drivers/Kconfig"
	fi
fi

log "准备签名密钥与基础配置"
mkdir -p "$TREE/certs"
cat "$SIGNING_CERT" >"$TREE/certs/cowave-signing-key.pem"
cat "$SIGNING_KEY" >>"$TREE/certs/cowave-signing-key.pem"
chmod 600 "$TREE/certs/cowave-signing-key.pem"
make_ack gki_defconfig >/dev/null
bash "$TREE/scripts/config" --file "$TREE/.config" \
	--set-str LOCALVERSION "$KERNEL_LOCALVERSION" \
	--disable LOCALVERSION_AUTO \
	--enable MODULE_SIG \
	--enable MODULE_SIG_ALL \
	--enable MODULE_SIG_FORCE \
	--disable MODULE_SIG_SHA1 \
	--enable MODULE_SIG_SHA256 \
	--disable MODULE_SIG_SHA384 \
	--disable MODULE_SIG_SHA512 \
	--disable MODULE_SIG_SHA3_256 \
	--disable MODULE_SIG_SHA3_384 \
	--disable MODULE_SIG_SHA3_512 \
	--set-str MODULE_SIG_KEY certs/cowave-signing-key.pem \
	--set-str MODULE_SIG_PROTECT_LIST ""

read -r -a PROFILE_FRAGMENTS <<<"${BUILD_PROFILE_FRAGMENTS:-}"
[[ ${#PROFILE_FRAGMENTS[@]} -gt 0 ]] || die "profile $PROFILE 未选中任何 Kconfig 片段"
FRAGMENT_PATHS=()
for fragment in "${PROFILE_FRAGMENTS[@]}"; do
	[[ -n $fragment ]] || continue
	[[ -f $TREE/$fragment ]] || die "profile 片段未铺入构建目录: $fragment"
	FRAGMENT_PATHS+=("$TREE/$fragment")
done
((${#FRAGMENT_PATHS[@]})) || die "profile $PROFILE 的片段列表为空"
log "合并 $PROFILE 的 ${#FRAGMENT_PATHS[@]} 份 Kconfig 片段"
bash "$TREE/scripts/kconfig/merge_config.sh" -m -O "$TREE" \
	"$TREE/.config" "${FRAGMENT_PATHS[@]}" >/dev/null
make_ack olddefconfig >/dev/null
make_ack syncconfig >/dev/null

log "核对配置断言"
assert_config CONFIG_LOCALVERSION "\"$KERNEL_LOCALVERSION\""
assert_config CONFIG_LOCALVERSION_AUTO "not set"
assert_config CONFIG_MODULE_SIG y
assert_config CONFIG_MODULE_SIG_ALL y
assert_config CONFIG_MODULE_SIG_FORCE y
assert_config CONFIG_MODULE_SIG_SHA256 y
assert_config CONFIG_MODULE_SIG_SHA1 "not set"
assert_config CONFIG_MODULE_SIG_SHA512 "not set"
assert_config CONFIG_MODULE_SIG_HASH '"sha256"'
assert_config CONFIG_MODULE_SIG_KEY '"certs/cowave-signing-key.pem"'
if grep -Fq 'CONFIG_MODULE_SIG_PROTECT=y' "$TREE/.config"; then
	die "模块签名保护符号名单未关闭"
fi
for fragment in "${FRAGMENT_PATHS[@]}"; do
	assert_fragment "$fragment"
done

log "编译 Image 与树内模块"
make_ack -j"$JOBS" Image modules

BASE_VERSION=$(make_ack -s kernelversion)
[[ $KERNEL_RELEASE == "$BASE_VERSION$KERNEL_LOCALVERSION" ]] ||
	die "KERNEL_RELEASE 与版本常量不一致: $KERNEL_RELEASE"
read -r version patchlevel sublevel < <(
	awk -F' = ' '/^VERSION = /{v=$2} /^PATCHLEVEL = /{p=$2} /^SUBLEVEL = /{s=$2} END{print v, p, s}' "$TREE/Makefile"
)
expected_code=$((version * 65536 + patchlevel * 256 + sublevel))
grep -Eq "^#define LINUX_VERSION_CODE ${expected_code}$" \
	"$TREE/include/generated/uapi/linux/version.h" ||
	die "LINUX_VERSION_CODE 与上游常量不一致: 期望 $expected_code"
grep -Eq "^#define LINUX_COMPILE_BY[[:space:]]+\"${BUILD_USER}\"$" "$TREE/include/generated/compile.h" ||
	die "编译身份用户不匹配: $BUILD_USER"
grep -Eq "^#define LINUX_COMPILE_HOST[[:space:]]+\"${BUILD_HOST}\"$" "$TREE/include/generated/compile.h" ||
	die "编译身份主机不匹配: $BUILD_HOST"
IMAGE=$TREE/arch/arm64/boot/Image
[[ -f $IMAGE ]] || die "缺少编译产物 Image"
grep -a -q "Linux version ${KERNEL_RELEASE} (" "$IMAGE" ||
	die "Image 缺少版本串 ${KERNEL_RELEASE}"
grep -a -q "${BUILD_USER}@${BUILD_HOST}" "$IMAGE" ||
	die "Image 缺少编译身份 ${BUILD_USER}@${BUILD_HOST}"

log "安装并签名树内模块"
rm -rf "$TREE/modules-install"
make_ack modules_install INSTALL_MOD_PATH="$TREE/modules-install"
MODULE_DIR=$TREE/modules-install/lib/modules/$KERNEL_RELEASE
[[ -d $MODULE_DIR ]] || die "模块安装树缺失: $MODULE_DIR"
CERT_SUBJECT=$(openssl x509 -in "$SIGNING_CERT" -noout -subject -nameopt RFC2253)
while IFS= read -r -d '' ko; do
	grep -a -q '~Module signature appended~' "$ko" || die "模块未签名: $ko"
	vermagic=$(modinfo -F vermagic "$ko")
	case $vermagic in
	"$KERNEL_RELEASE" | "$KERNEL_RELEASE "*) ;;
	*) die "模块 vermagic 与 ${KERNEL_RELEASE} 不一致: $ko: $vermagic" ;;
	esac
	signer=$(modinfo -F signer "$ko" || true)
	[[ -n $signer ]] || die "模块缺少签名者信息: $ko"
	case $CERT_SUBJECT in
	*"$signer"*) ;;
	*) die "模块签名者与证书不符: $ko: $signer" ;;
	esac
done < <(find "$MODULE_DIR" -type f -name '*.ko' -print0)
MODULE_COUNT=$(find "$MODULE_DIR" -type f -name '*.ko' | wc -l)
((MODULE_COUNT > 0)) || die "模块安装树为空"

log "编译板级设备树"
mkdir -p "$TREE/dtb"
for dts in "$TREE"/dts/sm8250-huawei-dby-w09*.dts; do
	[[ -f $dts ]] || die "缺少板级设备树源文件"
	base=$(basename "$dts" .dts)
	clang -E -P -nostdinc -undef -D__DTS__ -x assembler-with-cpp \
		-I "$TREE/dts" -I "$TREE/include" -I "$TREE/include/uapi" \
		-I "$TREE/arch/arm64/boot/dts/qcom" "$dts" -o "$TREE/dtb/$base.dts.tmp"
	DTC=$TREE/scripts/dtc/dtc
	[[ -x $DTC ]] || DTC=dtc
	"$DTC" -q -I dts -O dtb -o "$TREE/dtb/$base.dtb" "$TREE/dtb/$base.dts.tmp"
	rm -f "$TREE/dtb/$base.dts.tmp"
done
[[ -f $TREE/dtb/sm8250-huawei-dby-w09.dtb ]] || die "板级设备树编译没有产出主 dtb"

cp "$IMAGE" "$TREE/Image"
log "完成：profile $PROFILE，身份 ${BUILD_USER}@${BUILD_HOST}，版本 ${KERNEL_RELEASE}，模块 ${MODULE_COUNT} 个"
