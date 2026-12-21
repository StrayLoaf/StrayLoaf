#!/system/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -u

prefix=${1:-run}
shift 2>/dev/null || true
codecs=${*:-"h264 hevc vp9"}
fw_level=${FW_LEVEL:-0x1a}

mount -t debugfs none /sys/kernel/debug 2>/dev/null
echo 'file drivers/media/platform/qcom/venus/* +p' > /sys/kernel/debug/dynamic_debug/control
echo "$fw_level" > /sys/kernel/debug/venus/fw_level 2>/dev/null

for codec in $codecs; do
    case $codec in
        h264) input=/data/local/tmp/clips/h264.264; w=1280; h=720 ;;
        h264-1080p) input=/data/local/tmp/clips/h264-1080p.264; w=1920; h=1080 ;;
        h264-slices) input=/data/local/tmp/clips/h264-slices.264; w=1280; h=720 ;;
        h264-aud) input=/data/local/tmp/clips/h264-aud.264; w=1280; h=720 ;;
        h264-interlaced) input=/data/local/tmp/clips/h264-interlaced.264; w=1280; h=720 ;;
        h264-opengop) input=/data/local/tmp/clips/h264-opengop.264; w=1280; h=720 ;;
        hevc) input=/data/local/tmp/clips/hevc.265; w=1280; h=720 ;;
        hevc-slices) input=/data/local/tmp/clips/hevc-slices.265; w=1280; h=720 ;;
        hevc-opengop) input=/data/local/tmp/clips/hevc-opengop.265; w=1280; h=720 ;;
        vp9) input=/data/local/tmp/clips/vp9.ivf; w=1280; h=720 ;;
        *) echo "跳过未知 codec $codec"; continue ;;
    esac

    tag="$prefix-$codec"
    echo "=== $codec ==="
    dmesg -C
    /data/local/tmp/venus-drain --codec "${codec%%-*}" --input "$input" \
        --width "$w" --height "$h" --loops 1
    echo "drain 退出码 $?"
    dmesg > "/data/local/tmp/dm-$tag.txt"
    echo "dmesg 行数 $(wc -l < "/data/local/tmp/dm-$tag.txt")"
done
