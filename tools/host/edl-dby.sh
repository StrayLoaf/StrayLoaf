#!/usr/bin/env bash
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
