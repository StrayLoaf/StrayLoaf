#!/usr/bin/env bash

LIB_SH=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_ROOT=$(cd "$LIB_SH/../.." && pwd)

DEVICE_HOST=${DEVICE_HOST:-root@10.0.0.2}
CONSOLE_PORT=${CONSOLE_PORT:-/dev/ttyACM0}
LOCK_FILE=${LOCK_FILE:-$REPO_ROOT/run/system-hold.lock}
USB_CONSOLE=$LIB_SH/usb-console.py

SSH_OPTS=(-o BatchMode=yes -o StrictHostKeyChecking=no
	-o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=3)

log() { printf '== %s\n' "$*" >&2; }

die() {
	printf '%s\n' "$*" >&2
	exit 1
}

acquire_device_lock() {
	mkdir -p "$(dirname "$LOCK_FILE")"
	exec 9>"$LOCK_FILE"
	if ! flock -n 9; then
		die "设备锁被占用：$LOCK_FILE"
	fi
}

release_device_lock() {
	flock -u 9 2>/dev/null || true
	exec 9>&-
}

wait_fastboot() {
	local timeout=${1:-120}
	local deadline=$((SECONDS + timeout))
	local devices

	while :; do
		devices=$(fastboot devices 2>/dev/null) || devices=
		if [[ $devices == *fastboot* ]]; then
			return 0
		fi
		if ((SECONDS >= deadline)); then
			return 1
		fi
		sleep 1
	done
}

wait_ssh() {
	local host=${1:-$DEVICE_HOST}
	local timeout=${2:-120}
	local deadline=$((SECONDS + timeout))

	until ssh "${SSH_OPTS[@]}" "$host" true 2>/dev/null; do
		if ((SECONDS >= deadline)); then
			return 1
		fi
		sleep 1
	done
}

wait_boot_id_change() {
	local old=$1
	local host=${2:-$DEVICE_HOST}
	local timeout=${3:-180}
	local deadline=$((SECONDS + timeout))
	local current

	while ((SECONDS < deadline)); do
		current=$(ssh "${SSH_OPTS[@]}" "$host" \
			'cat /proc/sys/kernel/random/boot_id' 2>/dev/null) || current=
		if [[ -n $current && $current != "$old" ]]; then
			printf '%s\n' "$current"
			return 0
		fi
		sleep 2
	done
	return 1
}

device_ip_from_text() {
	awk '
		{
			for (i = 1; i <= NF; i++) {
				split($i, part, "/")
				addr = part[1]
				if (addr ~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/ &&
				    addr !~ /^(127\.|169\.254\.)/) {
					print addr
					exit
				}
			}
		}' <<<"$1"
}

device_ip_from_console() {
	local timeout=${1:-120}
	local deadline=$((SECONDS + timeout))
	local out ip

	while ((SECONDS < deadline)); do
		if [[ -c $CONSOLE_PORT ]]; then
			out=$(python3 -I "$USB_CONSOLE" --port "$CONSOLE_PORT" --wait 2 \
				'ip -brief addr show wlan0; echo END' 2>/dev/null) || true
			ip=$(device_ip_from_text "$out") || ip=
			if [[ -n $ip ]]; then
				printf '%s\n' "$ip"
				return 0
			fi
		fi
		sleep 2
	done
	return 1
}
