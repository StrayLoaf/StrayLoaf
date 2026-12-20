#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""解析 reserved3 中的内核与首阶段日志快照。

内核补丁 95_strayloaf-rawlogdump.patch 周期把 log buffer 快照写入 reserved3，
格式为 16 字节头与日志正文：头内依次为 8 字节 magic、4 字节小端长度与 4 字节
小端快照序号。使用 EDL 回读分区之后，以本脚本输出正文：

    edl r reserved3 .tmp/reserved3.img --lun=0
    uv run python tools/host/qcom/strayloaf_rawlogdump.py .tmp/reserved3.img > .tmp/boot.log
"""

from __future__ import annotations

import argparse
import struct
import sys
from pathlib import Path

MAGIC = b"STRAYLOG"
HEADER = struct.Struct("<8sII")
LIMIT = 2 * 1024 * 1024


def extract(image: bytes) -> tuple[int, bytes]:
    """校验镜像头部并返回快照序号与日志正文。"""
    if len(image) < HEADER.size:
        raise SystemExit("镜像长度低于 16 字节，无法读取日志头")
    magic, length, seq = HEADER.unpack_from(image)
    if magic != MAGIC:
        raise SystemExit(f"日志头魔数校验失败: {magic!r}")
    if length == 0:
        raise SystemExit("快照正文长度为零，设备尚未写入日志")
    if length > LIMIT:
        raise SystemExit(f"快照正文长度超过上限: {length}")
    end = HEADER.size + length
    if end > len(image):
        raise SystemExit(f"镜像长度低于所需值: 需要 {end} 字节，实际 {len(image)} 字节")
    return seq, image[HEADER.size : end]


def main() -> None:
    parser = argparse.ArgumentParser(description="解析 reserved3 中的内核与首阶段日志快照")
    parser.add_argument("image", type=Path, help="EDL 回读的 reserved3 分区镜像")
    parser.add_argument("--output", type=Path, help="日志正文输出文件，缺省写入标准输出")
    args = parser.parse_args()

    try:
        data = args.image.read_bytes()
    except OSError as exc:
        raise SystemExit(f"读取 {args.image} 失败: {exc}") from exc
    seq, text = extract(data)
    if args.output:
        args.output.write_bytes(text)
        print(f"快照序号 {seq}，正文 {len(text)} 字节，输出到 {args.output}", file=sys.stderr)
        return
    sys.stdout.buffer.write(text)
    sys.stdout.buffer.flush()
    print(f"快照序号 {seq}，正文 {len(text)} 字节", file=sys.stderr)


if __name__ == "__main__":
    main()
