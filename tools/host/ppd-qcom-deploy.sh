#!/bin/bash
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$script_dir/../.." && pwd)
device=${1:-root@10.0.0.2}
remote_dir=/root/ppd-qcom-install
staging="$root/.tmp/ppd-qcom-deploy"

mkdir -p "$staging"
cp -a "$root/tools/device/ppd-qcom/." "$staging/"
install -m644 \
	"$root/tools/upstream/power-profiles-daemon/ppd-driver-qcom.c" \
	"$root/tools/upstream/power-profiles-daemon/ppd-driver-qcom.h" \
	"$root/tools/upstream/power-profiles-daemon/integration.patch" \
	"$staging/"

tar -C "$staging" -cf - . |
	ssh "$device" "mkdir -p $remote_dir && tar -C $remote_dir -xf -"
ssh "$device" "$remote_dir/install.sh"
