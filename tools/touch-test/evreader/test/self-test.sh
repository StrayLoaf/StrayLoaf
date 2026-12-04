#!/usr/bin/env bash
# evreader 的自测：在设备上用 uinput 建虚拟多点触摸屏，注入固定序列，
# 再核对 evreader 写出的 CSV 是否逐项对上注入值与帧结构。
#
# 注入走 uinput -> evdev -> evreader，与物理触摸共享内核输入链路，
# 只有坐标与压力是预先写定的常量。设备需要 adbd 以 root 运行才能开 /dev/uinput。
set -euo pipefail

cd "$(dirname "$0")/.."

TMP=/data/local/tmp
CSV=evreader-self.csv
REMOTE="$TMP/$CSV"
DEV_NAME=loaf-test-touch

./build.sh

adb push out/evreader out/evinject "$TMP/" >/dev/null
adb shell "chmod 755 $TMP/evreader $TMP/evinject; rm -f $REMOTE"

adb shell "cd $TMP && ./evreader -n $DEV_NAME -W 10 -d 10 -o $CSV" &
reader=$!

# 等读取端打开节点，evinject 建节点后会自己等待 2 秒再注入
sleep 0.5
adb shell "cd $TMP && ./evinject -n $DEV_NAME -a 2000"
wait "$reader"

if ! adb shell "test -f $REMOTE"; then
	echo "evreader 没有写出 $REMOTE" >&2
	exit 1
fi

mkdir -p .tmp
adb pull "$REMOTE" .tmp/evreader-self.csv >/dev/null
python3 test/check.py .tmp/evreader-self.csv
