#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 adbd 打开 FunctionFS 并写入描述符之后，把 ffs.adb 链进配置并绑定 UDC。
#
# init.usb.configfs.rc 用属性触发器做同样三步。触发器在部分轮次里没有执行，因此这份
# 脚本兼作后备与探针：触发器未运行时自行完成绑定，否则只报告状态。结论写进内核日志，
# adb 不可用时也能经 rawdump 读到。
#
# 绑定按秒重试：configfs 的 gadget 只认已注册且空闲的 UDC，UDC 列表变化时记一行。
#
# 2026-11-29 那轮（system 换成 OneUI 的 X710 镜像，快照序号 410）里，三条件触发器一行
# 日志都没有，脚本自己绑时 `ln -sf` 返回 1，b.1 下始终没有 f1，写 UDC 于是每次都被
# `Config b/1 of g1 needs at least one function` 拒绝（-EINVAL）。只记返回码分不清是
# configfs 拒了链接、还是 toybox 的 ln 自身报错，这一版把每条写法的返回码与 stderr
# 原文都写进内核日志，并依次试绝对目标、相对目标与显式 toybox 三种写法。

KMSG=/dev/kmsg
GADGET=/config/usb_gadget/g1
FUNC=$GADGET/functions/ffs.adb
LINK=$GADGET/configs/b.1/f1

log() { echo "dby-usb: $*" >"$KMSG"; }

udc_list() {
	local entry
	for entry in /sys/class/udc/*; do
		[ -e "$entry" ] || continue
		printf '%s ' "${entry##*/}"
	done
}
bound_udc() { cat "$GADGET/UDC" 2>/dev/null; }
link_exists() { [ -e "$LINK" ]; }
seccomp_mode() { sed -n 's/^Seccomp:[[:space:]]*//p' /proc/self/status; }
config_mount() { sed -n 's#^[^ ]* /config \([^ ]*\).*#\1#p' /proc/mounts; }

# try_link <说明> <命令...>：执行一次创建链接，返回码与 stderr 原文写进内核日志。
# f1 出现即算成功。
try_link() {
	local desc=$1 out rc
	shift
	out=$("$@" 2>&1)
	rc=$?
	if link_exists; then
		log "链接（$desc）rc=$rc 已就位 err=[$out]"
		return 0
	fi
	log "链接（$desc）rc=$rc f1 仍缺 err=[$out]"
	return 1
}

# 四种写法各有理由：绝对目标是最常见的写法；configfs 的 symlink 实现用 kern_path
# 解析目标，相对目标按调用者的 cwd 展开，所以第三种先 cd 到 gadget 根；第四种绕开
# ln 的封装直接叫 toybox，用来区分「ln 自身的问题」与「内核拒绝链接」。
link_function() {
	try_link 绝对目标 ln -s "$FUNC" "$LINK" && return 0
	try_link 绝对目标覆盖 ln -sf "$FUNC" "$LINK" && return 0
	try_link 相对目标 sh -c "cd $GADGET && ln -s functions/ffs.adb configs/b.1/f1" && return 0
	try_link 显式toybox toybox ln -s "$FUNC" "$LINK" && return 0
	return 1
}

# 写 UDC 同样把 stderr 原文留下来：内核在这里的报错（-EINVAL、-ENODEV、-EBUSY）
# 指向完全不同的原因。
bind_udc() {
	local controller out rc
	controller=$(getprop sys.usb.controller)
	out=$( { echo "$controller" >"$GADGET/UDC"; } 2>&1 )
	rc=$?
	log "写 UDC（$controller）rc=$rc 已绑定=[$(bound_udc)] state=$(getprop sys.usb.state) err=[$out]"
	return "$rc"
}

log "启动：adbd=$(getprop init.svc.adbd) config=$(getprop sys.usb.config) configfs=$(getprop sys.usb.configfs) controller=$(getprop sys.usb.controller) udc=[$(udc_list)]"

tries=0
while [ "$(getprop sys.usb.ffs.ready)" != "1" ]; do
	tries=$((tries + 1))
	if [ "$tries" -ge 30 ]; then
		log "sys.usb.ffs.ready 30 秒内没有置位，放弃绑定，adbd=$(getprop init.svc.adbd)"
		exit 1
	fi
	sleep 1
done
log "sys.usb.ffs.ready=1，等待 $tries 秒"
# 后两个属性由 dby-w09.rc 的触发器探针置位，用来分辨「属性没同时成立」与「动作没执行」。
log "探针：seccomp=$(seccomp_mode) /config=$(config_mount) ffs_seen=$(getprop vendor.dby.ffs_seen) trigger_seen=$(getprop vendor.dby.trigger_seen)"

last=
n=0
while [ "$n" -lt 60 ]; do
	n=$((n + 1))
	bound=$(bound_udc)
	if [ -n "$bound" ]; then
		log "第 $n 次：UDC 已绑定为 $bound，state=$(getprop sys.usb.state)"
		exit 0
	fi
	udcs=$(udc_list)
	if [ "$udcs" != "$last" ]; then
		log "第 $n 次：udc=[$udcs] 尚未绑定"
		last=$udcs
	fi

	echo adb >"$GADGET/configs/b.1/strings/0x409/configuration" 2>/dev/null
	if ! link_exists; then
		link_function
	fi
	bind_udc && exit 0
	sleep 1
done

log "60 秒内没能绑定 UDC，udc=[$(udc_list)] 已绑定=[$(bound_udc)] adbd=$(getprop init.svc.adbd)"
exit 1
