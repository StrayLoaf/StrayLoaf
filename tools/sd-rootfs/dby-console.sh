#!/bin/sh

g=/sys/kernel/config/usb_gadget/dby

udc_bound() {
	[ -n "$(cat "$g/UDC" 2>/dev/null)" ]
}

link_function() {
	[ -L "$g/configs/c.1/$1" ] || ln -s "$g/functions/$1" "$g/configs/c.1/$1"
}

setup_gadget() {
	mkdir -p "$g"
	echo 0x18d1 > "$g/idVendor"
	echo 0x4ee7 > "$g/idProduct"
	mkdir -p "$g/strings/0x409"
	echo "DBY-W09" > "$g/strings/0x409/serialnumber"
	echo "Huawei" > "$g/strings/0x409/manufacturer"
	echo "DBY-W09 Linux console" > "$g/strings/0x409/product"
	mkdir -p "$g/configs/c.1/strings/0x409"
	echo "ACM+ECM" > "$g/configs/c.1/strings/0x409/configuration"

	mkdir -p "$g/functions/acm.usb0"
	link_function acm.usb0

	mkdir -p "$g/functions/ecm.usb0"
	echo 02:11:22:33:44:55 > "$g/functions/ecm.usb0/dev_addr"
	echo 02:11:22:33:44:56 > "$g/functions/ecm.usb0/host_addr"
	link_function ecm.usb0

	if ! udc_bound; then
		udc=
		for entry in /sys/class/udc/*; do
			[ -e "$entry" ] || continue
			udc=${entry##*/}
			break
		done
		[ -n "$udc" ] || return 1
		echo "$udc" > "$g/UDC" || return 1
	fi
}

if udc_bound && [ ! -d "$g/functions/ecm.usb0" ]; then
	echo "" > "$g/UDC"
fi

setup_gadget || exit 1

i=0
while [ ! -c /dev/ttyGS0 ] && [ "$i" -lt 40 ]; do
	sleep 0.5
	i=$((i + 1))
done
[ -c /dev/ttyGS0 ] || exit 1

stty -hupcl -echo < /dev/ttyGS0 2>/dev/null

while true; do
	if read -r cmd < /dev/ttyGS0; then
		printf '=> %s\n' "$cmd" > /dev/ttyGS0
		/bin/sh -c "$cmd" < /dev/null > /dev/ttyGS0 2>&1
	else
		sleep 1
	fi
done
