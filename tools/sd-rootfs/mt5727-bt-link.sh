#!/bin/sh
set -eu

status=/sys/bus/i2c/devices/3-002b/tx_status

if ! grep -qE '^hall_(keyboard|pen): 1$' "$status" 2>/dev/null; then
	exit 0
fi

i=0
while ! bluetoothctl list 2>/dev/null | grep -q "Controller"; do
	i=$((i + 1))
	if [ "$i" -ge 60 ]; then
		exit 0
	fi
	sleep 0.5
done

/usr/bin/rfkill unblock bluetooth
/usr/bin/bluetoothctl power on
