#!/usr/bin/env bash
# 主机侧设备操作的公共函数。
#
# 用法：在脚本中 source 本文件，然后按需调用。函数只负责检查与等待，
# 失败时返回非零状态码，由调用方决定如何处理。
#
#   . "$(dirname "$0")/lib.sh"
#   acquire_device_lock
#   wait_fastboot
#   tools/host/boot-linux.sh --wait ...
#
# 可覆盖的环境变量：DEVICE_HOST、CONSOLE_PORT、LOCK_FILE。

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

# 取得设备独占锁。锁文件描述符保持在当前 shell 上，脚本退出时自动释放。
# 取得失败说明其他会话正在实机测试，直接终止，避免并发操作设备。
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

# 等待设备进入 U-Boot fastboot。超时返回 1。
wait_fastboot() {
	local timeout=${1:-120}
	local deadline=$((SECONDS + timeout))
	local devices

	# grep 不使用 -q：调用方开启 pipefail 时，grep 提前退出会让管道返回失败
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

# 等待设备 SSH 可用。超时返回 1。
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

# 等待 boot_id 与旧值不同，确认设备完成了一次新的启动。
# 成功时输出新的 boot_id。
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

# 从 ip 命令输出中提取首个可用的 IPv4 地址，忽略回环与链路本地地址。
# 使用单个 awk 进程，避免 pipefail 下 grep | head 因上游收到 SIGPIPE 而误判失败。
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

# 通过 USB ACM 控制台读取 wlan0 地址。控制台尚未出现时继续等待，
# 超时返回 1。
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
