#!/bin/bash
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$script_dir/../.." && pwd)
device=${1:-root@10.0.0.2}
staging="$root/.tmp/powerkey-deploy"

mkdir -p "$staging"
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -static \
	-o "$staging/dby-powerkeyd" "$root/tools/device/dby-powerkeyd.c"

scp -q "$staging/dby-powerkeyd" "$device:/usr/local/sbin/dby-powerkeyd.new"
ssh "$device" 'chmod 755 /usr/local/sbin/dby-powerkeyd.new &&
	mv /usr/local/sbin/dby-powerkeyd.new /usr/local/sbin/dby-powerkeyd'
scp -q "$root/tools/sd-rootfs/dby-powerkey.service" \
	"$device:/etc/systemd/system/dby-powerkey.service"

logind_conf="$root/tools/sd-rootfs/10-dby-powerkey-logind.conf"
old_hash=$(ssh "$device" \
	'sha256sum /etc/systemd/logind.conf.d/10-dby-powerkey-logind.conf 2>/dev/null |
	 cut -d" " -f1')
ssh "$device" 'install -d /etc/systemd/logind.conf.d'
scp -q "$logind_conf" \
	"$device:/etc/systemd/logind.conf.d/10-dby-powerkey-logind.conf"
new_hash=$(sha256sum "$logind_conf" | cut -d" " -f1)
if [ "$old_hash" != "$new_hash" ]; then
	echo "logind drop-in 已更新，重启系统后生效" >&2
fi

ssh "$device" 'chmod 755 /usr/local/sbin/dby-powerkeyd &&
	systemctl daemon-reload &&
	systemctl enable dby-powerkey &&
	systemctl restart dby-powerkey'
