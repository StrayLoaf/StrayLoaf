#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""生成 Venus 的 drain 判据码流。

产物是裸码流：H.264 与 HEVC 用 Annex-B 起始码分帧，VP9 用 IVF（帧表写明每帧长度），
供 venus-drain 逐帧喂入。各段都是同一段合成画面编码而来，帧数在编码日志里可以核对；
缺省产出三路 720p（含 B 帧），加 --with-1080p 追加一路 1080p 的 H.264 码流，
加 --with-special 追加多 slice、AUD、隔行 MBAFF 与 HEVC 开放 GOP 码流。

    python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips
    python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips --with-1080p
    python3 tools/host/qcom/dby-w09/venus-test-clips.py --output .tmp/venus-clips --with-special

依赖宿主机的 ffmpeg（libx264、libx265、libvpx-vp9）。
"""

import argparse
import subprocess
from pathlib import Path

# 统一的源素材参数：720p、30 帧、2 秒。三路用同一组参数，帧数便于互相核对。
WIDTH = 1280
HEIGHT = 720
WIDTH_1080P = 1920
HEIGHT_1080P = 1080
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
    parser.add_argument(
        "--with-1080p",
        action="store_true",
        help="追加生成 1080p 的 h264-1080p.264，供 venus-suite.sh 使用",
    )
    parser.add_argument(
        "--with-special",
        action="store_true",
        help="追加多 slice、AUD、隔行 MBAFF 与 HEVC 开放 GOP 码流",
    )
    args = parser.parse_args()

    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)

    def source(width: int, height: int) -> list[str]:
        return [
            "-f",
            "lavfi",
            "-i",
            f"testsrc2=size={width}x{height}:rate={FPS}",
            "-frames:v",
            str(FRAMES),
        ]

    # 关键帧间隔 30，保证中途有 IDR，除分辨率切换之外的解码路径同样被覆盖
    common = ["-pix_fmt", "yuv420p", "-g", "30"]

    def encode_h264(width: int, height: int, name: str) -> None:
        run(
            [
                "ffmpeg",
                "-y",
                *source(width, height),
                *common,
                "-c:v",
                "libx264",
                "-profile:v",
                "main",
                "-f",
                "h264",
                str(output / name),
            ]
        )

    encode_h264(WIDTH, HEIGHT, "h264.264")
    if args.with_1080p:
        encode_h264(WIDTH_1080P, HEIGHT_1080P, "h264-1080p.264")
    run(
        [
            "ffmpeg",
            "-y",
            *source(WIDTH, HEIGHT),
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
            *source(WIDTH, HEIGHT),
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

    if args.with_special:
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx264",
                "-profile:v",
                "main",
                "-x264-params",
                "slices=4",
                "-f",
                "h264",
                str(output / "h264-slices.264"),
            ]
        )
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx264",
                "-profile:v",
                "main",
                "-x264-params",
                "aud=1:bframes=2",
                "-f",
                "h264",
                str(output / "h264-aud.264"),
            ]
        )
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx264",
                "-profile:v",
                "high",
                "-flags",
                "+ildct+ilme",
                "-x264-params",
                "tff=1:bframes=2",
                "-f",
                "h264",
                str(output / "h264-interlaced.264"),
            ]
        )
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx264",
                "-profile:v",
                "main",
                "-x264-params",
                "open-gop=1:keyint=30:min-keyint=30:bframes=3",
                "-f",
                "h264",
                str(output / "h264-opengop.264"),
            ]
        )
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx265",
                "-x265-params",
                "log-level=error:slices=4",
                "-f",
                "hevc",
                str(output / "hevc-slices.265"),
            ]
        )
        run(
            [
                "ffmpeg",
                "-y",
                *source(WIDTH, HEIGHT),
                *common,
                "-c:v",
                "libx265",
                "-x265-params",
                "log-level=error:keyint=30:min-keyint=30:open-gop=1:bframes=4",
                "-f",
                "hevc",
                str(output / "hevc-opengop.265"),
            ]
        )

    names = ["h264.264", "hevc.265", "vp9.ivf"]
    if args.with_1080p:
        names.append("h264-1080p.264")
    if args.with_special:
        names += [
            "h264-slices.264",
            "h264-aud.264",
            "h264-interlaced.264",
            "h264-opengop.264",
            "hevc-slices.265",
            "hevc-opengop.265",
        ]
    for name in names:
        path = output / name
        print(f"{name:16} {path.stat().st_size:>9} 字节")


if __name__ == "__main__":
    main()
