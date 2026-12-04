#!/usr/bin/env bash
# 以设备配套的 Firehose programmer 调用 edl。
#
# edl 未指定 --loader 时会到自身安装目录的 Loaders 子目录查找与设备匹配的
# programmer，本项目安装时略过了体积很大的官方 Loaders 子模块，因此统一显式
# 传入 artifacts/programmer/Huawei865870_devprg.elf。
#
# 用法：tools/host/edl-dby.sh <edl 子命令> [参数...]
#   tools/host/edl-dby.sh printgpt
#   tools/host/edl-dby.sh rs 0 0x2000 dumps/lba0-hdr.img
#
# 实机操作前按项目约定取得设备独占锁。
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$HERE/../.." && pwd)
LOADER=$REPO_ROOT/artifacts/programmer/Huawei865870_devprg.elf

command -v edl >/dev/null || {
	printf '未找到 edl 命令，先运行 uv tool install --python 3.12 .tmp/edl-src\n' >&2
	exit 1
}
[[ -f $LOADER ]] || {
	printf '缺少 programmer：%s\n' "$LOADER" >&2
	exit 1
}

exec edl --loader="$LOADER" "$@"
