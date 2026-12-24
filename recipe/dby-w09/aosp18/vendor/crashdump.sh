#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

KMSG=/dev/kmsg
LINE_LIMIT=900

sleep 25

log() { echo "strayloaf-crashdump: $*" >"$KMSG"; }

dump() {
	local tag=$1
	shift
	log "调用 logcat $*"
	logcat "$@" 2>&1 | while IFS= read -r line; do
		printf '%s: %s\n' "$tag" "$line" | cut -c1-"$LINE_LIMIT" >"$KMSG"
	done
	log "$tag 返回"
}

log '探针开始'
log "id=$(id 2>&1) logd=$(getprop init.svc.logd) log_tag=$(getprop persist.log.tag)"
dump strayloaf-cd-g -g
dump strayloaf-cd-tail -d -b all -t 20
log '探针结束'

log 'crash 缓冲'
dump strayloaf-cd-crash -d -b crash -t 400

log 'events 里的进程记录'
dump strayloaf-cd-events -d -b events -t 400 -s am_crash am_proc_died am_kill am_anr am_proc_start

log '框架关键标签'
dump strayloaf-cd-ss -d -b all -t 600 -s SystemServer SystemServerTiming AndroidRuntime Watchdog ActivityManager SystemServiceManager

log '第一轮结束'

sleep 25

log '第二轮 crash 缓冲'
dump strayloaf-cd-crash2 -d -b crash -t 300

log '第二轮 events'
dump strayloaf-cd-events2 -d -b events -t 300 -s am_crash am_proc_died am_kill am_anr am_proc_start

log '全部结束'
