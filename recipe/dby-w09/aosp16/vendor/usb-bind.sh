#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

KMSG=/dev/kmsg
GADGET=/config/usb_gadget/g1
FUNC=$GADGET/functions/ffs.adb
LINK=$GADGET/configs/b.1/f1

log() { echo "strayloaf-usb: $*" >"$KMSG"; }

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

link_function() {
	try_link 绝对目标 ln -s "$FUNC" "$LINK" && return 0
	try_link 绝对目标覆盖 ln -sf "$FUNC" "$LINK" && return 0
	try_link 相对目标 sh -c "cd $GADGET && ln -s functions/ffs.adb configs/b.1/f1" && return 0
	try_link 显式toybox toybox ln -s "$FUNC" "$LINK" && return 0
	return 1
}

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
log "探针：seccomp=$(seccomp_mode) /config=$(config_mount) ffs_seen=$(getprop vendor.strayloaf.ffs_seen) trigger_seen=$(getprop vendor.strayloaf.trigger_seen)"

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
