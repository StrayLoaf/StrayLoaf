#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""把设备侧解码落盘的 Y 平面与 ffmpeg 软件解码结果逐帧比对。

设备侧产物有两种：venus-drain 的 ``--dump`` 是完整 NV12 帧（宽度不变、高度按 16
对齐），codec2-probe 的 ``--dump`` 是每帧一份 Y 平面。软件解码产物是
width*height 的 yuv420p。两张 Y 平面的前 width*height 字节逐行对应，直接比较
即可；UV 平面起点不同，跳过。

用法：
    python3 tools/host/qcom/dby-w09/venus-compare-nv12.py \
        --device frames.nv12 --reference sw.yuv \
        --width 1280 --height 720 --aligned-height 736
    python3 tools/host/qcom/dby-w09/venus-compare-nv12.py \
        --device frames.y --reference sw.yuv \
        --width 1920 --height 1080 --layout y

参考帧由 ffmpeg 解码同一份码流得到：
    ffmpeg -i clip.264 -pix_fmt yuv420p -f rawvideo sw.yuv

固件按显示顺序归还解码帧，带 B 帧时设备侧落盘顺序与解码顺序不同，与 ffmpeg 的
显示顺序输出仍逐帧对应；码流含多 slice 时访问单元由 tools/device 下的两个工具
按首个 slice 合并后再送入。
"""

import argparse
from pathlib import Path


def y_planes(path: Path, frame_size: int, plane_size: int) -> list[bytes]:
    data = path.read_bytes()
    if len(data) % frame_size:
        raise SystemExit(f"{path}: 长度 {len(data)} 不是帧长 {frame_size} 的整数倍")
    return [data[offset : offset + plane_size] for offset in range(0, len(data), frame_size)]


def main() -> None:
    parser = argparse.ArgumentParser(description="比对解码后的 Y 平面")
    parser.add_argument("--device", required=True, help="设备侧落盘的帧")
    parser.add_argument("--reference", required=True, help="ffmpeg 的 yuv420p 原始帧")
    parser.add_argument("--width", type=int, required=True)
    parser.add_argument("--height", type=int, required=True)
    parser.add_argument(
        "--aligned-height",
        type=int,
        default=None,
        help="设备侧帧的高度按多少对齐（--layout nv12 时必填）",
    )
    parser.add_argument(
        "--layout",
        choices=["nv12", "y"],
        default="nv12",
        help="nv12 为完整帧（venus-drain），y 为每帧只有 Y 平面（codec2-probe）",
    )
    args = parser.parse_args()

    width, height = args.width, args.height
    plane = width * height
    if args.layout == "y":
        device_frame_size = plane
    else:
        if args.aligned_height is None:
            raise SystemExit("--layout nv12 需要 --aligned-height")
        device_frame_size = width * args.aligned_height * 3 // 2
    device_frames = y_planes(Path(args.device), device_frame_size, plane)
    reference_frames = y_planes(Path(args.reference), plane * 3 // 2, plane)

    if len(device_frames) != len(reference_frames):
        raise SystemExit(f"帧数不同：设备侧 {len(device_frames)}，参考 {len(reference_frames)}")

    worst = 0.0
    worst_frame = -1
    mismatched = 0

    for index, (device, reference) in enumerate(zip(device_frames, reference_frames, strict=True)):
        mean = sum(abs(a - b) for a, b in zip(device, reference, strict=True)) / plane
        if mean > worst:
            worst, worst_frame = mean, index
        if mean > 0:
            mismatched += 1

    print(
        f"比对帧数 {len(device_frames)}，Y 平面平均绝对差最大 {worst:.3f}（帧 {worst_frame}），"
        f"有差异的帧 {mismatched}"
    )
    if mismatched:
        raise SystemExit("逐帧不完全一致")
    print("全部帧 Y 平面完全一致")


if __name__ == "__main__":
    main()
