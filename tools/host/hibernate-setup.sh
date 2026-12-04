#!/usr/bin/env bash
set -euo pipefail

ROOT=${ROOT:?指定仓库根目录}
DEVICE="${DEVICE:-root@10.0.0.2}"
SWAPFILE="${SWAPFILE:-/swapfile}"
SWAPSIZE="${SWAPSIZE:-4G}"
HELPER="$ROOT/.tmp/build-sleep/resume-offset"
HELPER_NAME=loaf-resume-offset

# 调用方负责持有 run/system-hold.lock，脚本不重复检查。
mkdir -p "$(dirname "$HELPER")"
# 静态链接，避免主机交叉工具链的 glibc 版本高于设备时无法运行。
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static -o "$HELPER" "$ROOT/tools/device/resume-offset.c"

echo "== 准备 swapfile $SWAPFILE（$SWAPSIZE）"
ssh "$DEVICE" "SWAPFILE='$SWAPFILE' SWAPSIZE='$SWAPSIZE' bash -s" <<'EOF'
set -euo pipefail

if [ ! -e "$SWAPFILE" ]; then
	fallocate -l "$SWAPSIZE" "$SWAPFILE"
	chmod 600 "$SWAPFILE"
	mkswap "$SWAPFILE"
fi

if ! swapon --show=NAME --noheadings | grep -qx "$SWAPFILE"; then
	swapon "$SWAPFILE"
fi

swapon --show=NAME,SIZE
EOF

echo "== 部署偏移读取工具"
scp -q "$HELPER" "$DEVICE:/usr/local/bin/$HELPER_NAME"
ssh "$DEVICE" "chown root:root /usr/local/bin/$HELPER_NAME && chmod 755 /usr/local/bin/$HELPER_NAME"

OFFSET=$(ssh "$DEVICE" "/usr/local/bin/$HELPER_NAME '$SWAPFILE'")

echo "== 校验 swap 头（偏移 $OFFSET，单位 4096 字节）"
HEADER=$(ssh "$DEVICE" "dd if=\$(findmnt -n -o SOURCE /) bs=4096 skip=$OFFSET count=1 status=none | tail -c 16")
case "$HEADER" in
*SWAPSPACE2* | *SWAP-SPACE*)
	;;
*)
	echo "偏移处的 swap 头不正确：$HEADER" >&2
	exit 1
	;;
esac

echo "== 写入 /etc/fstab"
ssh "$DEVICE" "grep -qxF '$SWAPFILE none swap sw 0 0' /etc/fstab || echo '$SWAPFILE none swap sw 0 0' >> /etc/fstab"

echo
echo "resume_offset=$OFFSET"
