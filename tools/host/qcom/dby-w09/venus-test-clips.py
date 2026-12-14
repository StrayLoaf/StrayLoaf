#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""生成 Venus 三路 codec 的 drain 判据码流。

产物是裸码流：H.264 与 HEVC 用 Annex-B 起始码分帧，VP9 用 IVF（帧表写明每帧长度），
供 venus-drain 逐帧喂入。三段都是同一段合成画面编码而来，帧数在编码日志里可以核对。

    python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips

依赖宿主机的 ffmpeg（libx264、libx265、libvpx-vp9）。
"""

import argparse
import subprocess
from pathlib import Path

# 统一的源素材参数：720p、30 帧、2 秒。三路用同一组参数，帧数便于互相核对。
WIDTH = 1280
HEIGHT = 720
FPS = 30
FRAMES = 60


def run(argv: list[str]) -> None:
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise SystemExit(f"命令失败 ({' '.join(argv)}): {detail[-1] if detail else '无输出'}")


def main() -> None:
    parser = argparse.ArgumentParser(description="生成 venus-drain 的测试码流")
    parser.add_argument("--output", required=True, help="产物目录")
    args = parser.parse_args()

    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)

    source = [
        "-f",
        "lavfi",
        "-i",
        f"testsrc2=size={WIDTH}x{HEIGHT}:rate={FPS}",
        "-frames:v",
        str(FRAMES),
    ]
    # 关键帧间隔 30，保证中途有 IDR，除分辨率切换之外的解码路径同样被覆盖
    common = ["-pix_fmt", "yuv420p", "-g", "30"]

    run(
        [
            "ffmpeg",
            "-y",
            *source,
            *common,
            "-c:v",
            "libx264",
            "-profile:v",
            "main",
            "-f",
            "h264",
            str(output / "h264.264"),
        ]
    )
    run(
        [
            "ffmpeg",
            "-y",
            *source,
            *common,
            "-c:v",
            "libx265",
            "-x265-params",
            "log-level=error",
            "-f",
            "hevc",
            str(output / "hevc.265"),
        ]
    )
    run(
        [
            "ffmpeg",
            "-y",
            *source,
            *common,
            "-c:v",
            "libvpx-vp9",
            "-b:v",
            "1M",
            "-g",
            "30",
            str(output / "vp9.ivf"),
        ]
    )

    for name in ("h264.264", "hevc.265", "vp9.ivf"):
        path = output / name
        print(f"{name:12} {path.stat().st_size:>9} 字节")


if __name__ == "__main__":
    main()
