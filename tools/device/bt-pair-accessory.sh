#!/bin/sh

set -eu

if [ $# -ne 1 ]; then
	echo "用法: $0 <蓝牙地址>" >&2
	exit 1
fi

target=$1
retries=${RETRIES:-180}

if ! grep -qiE '^[[:space:]]*FilterDiscoverable[[:space:]]*=[[:space:]]*false' \
	/etc/bluetooth/main.conf; then
	echo "请先在 /etc/bluetooth/main.conf 的 [General] 段设置 FilterDiscoverable = false" >&2
	exit 1
fi

btmgmt le on >/dev/null 2>&1 || true
btmgmt bondable on >/dev/null 2>&1 || true

{
	printf 'agent NoInputNoOutput\n'
	printf 'default-agent\n'
	printf 'power on\n'
	printf 'scan on\n'

	i=0
	while [ "$i" -lt "$retries" ]; do
		printf 'pair %s\n' "$target"
		i=$((i + 1))
		sleep 1
	done

	printf 'trust %s\n' "$target"
	printf 'connect %s\n' "$target"
	sleep 5
	printf 'info %s\n' "$target"
	printf 'quit\n'
} | timeout $((retries + 40)) bluetoothctl
