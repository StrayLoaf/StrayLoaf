#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# system_server 崩溃证据采集。adb 未连通时，把 logd 里与崩溃有关的日志写进内核日志，
# adb 启动之后用 dmesg 读取。内核侧没有落盘通道（0011 的 rawdump_log 已归档，命令行里
# 也不再写 rawdump_log.partuuid），环形缓冲随复位一起消失，这条通道只对同一轮开机的诊断
# 有用；连续复位的现场靠 EDK2 的串口 Shell 在下一轮引导开始时观察。
#
# 时机：本服务在 on boot 起，此时 zygote 已重启一到两次，崩溃前的日志都在 logd
# 的环形缓冲里。等 25 秒让 system_server 再崩溃一轮，缓冲区里就有完整的现场。
# 第二轮在 50 秒时只采集 events 与 crash，赶在 bootchecker 的救援重启（约 120 秒）之前。
#
# 逐行写 /dev/kmsg：整段重定向会得到 `fwrite failed: Invalid argument`，内核的
# /dev/kmsg 只接受逐条消息。超长行按 900 字节截断，留出前缀的位置。
#
# 2026-11-29 那轮只有四个小节标题，一条数据行都没有：logcat 一次都没有输出。这一版
# 每次调用都先写一行「调用 <参数>」，调用完再写一行「返回」，两行都在而中间没有数据
# 就说明 logcat 成功退出但没有输出；探针里的 `logcat -g` 与最近 20 行用于分辨
# 「读不到 logd」与「缓冲本来为空」。

KMSG=/dev/kmsg
# 单行上限。整份 dump 控制在两千行以内，2 MiB 的内核环形缓冲留足余量。
LINE_LIMIT=900

sleep 25

log() { echo "dby-crashdump: $*" >"$KMSG"; }

# dump <前缀> <logcat 参数...>：把 logcat 的每一行写进内核日志，前后各留一条边界行。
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
dump dby-cd-g -g
dump dby-cd-tail -d -b all -t 20
log '探针结束'

log 'crash 缓冲'
dump dby-cd-crash -d -b crash -t 400

log 'events 里的进程记录'
dump dby-cd-events -d -b events -t 400 -s am_crash am_proc_died am_kill am_anr am_proc_start

log '框架关键标签'
dump dby-cd-ss -d -b all -t 600 -s SystemServer SystemServerTiming AndroidRuntime Watchdog ActivityManager SystemServiceManager

log '第一轮结束'

# 第二轮：第一轮之后又过了一个崩溃周期，只留最相关的两个来源。
sleep 25

log '第二轮 crash 缓冲'
dump dby-cd-crash2 -d -b crash -t 300

log '第二轮 events'
dump dby-cd-events2 -d -b events -t 300 -s am_crash am_proc_died am_kill am_anr am_proc_start

log '全部结束'
