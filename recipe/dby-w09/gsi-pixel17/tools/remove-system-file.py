#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""移除 Android ext4 system 镜像中的指定文件。

在输入镜像的副本上执行移除，其余 inode 与标签保持原样，写入后执行 e2fsck 校验。
路径已缺失时保持镜像内容直接通过，便于重复执行同一构建步骤。

用法：
    remove-system-file.py --image system.img --output system.img.new \
        --path /system/product/etc/vintf/compatibility_matrix.xml \
        --path /system/system_ext/etc/init/init.gs_watchdogd.rc
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath


def fail(message: str) -> None:
    raise SystemExit(f"remove-system-file: {message}")


def debugfs(image: Path, request: str, *, write: bool = False) -> tuple[int, str]:
    argv = ["debugfs"] + (["-w"] if write else []) + ["-R", request, str(image)]
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    return result.returncode, (result.stdout + result.stderr).strip()


def member_state(image: Path, member: str) -> str | None:
    returncode, output = debugfs(image, f"stat {member}")
    if returncode != 0 or "Inode:" not in output:
        return None
    match = re.search(r"Type:\s+(\w+)", output)
    return match.group(1) if match else ""


def copy_image(source: Path, output: Path) -> None:
    output.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        ["cp", "--reflink=auto", "--sparse=always", str(source), str(output)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        fail(f"复制镜像失败：{detail}")


def check_image(image: Path) -> None:
    result = subprocess.run(
        ["e2fsck", "-fn", str(image)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()[-5:]
        fail(f"e2fsck 校验失败：{' '.join(detail)}")


def parse_path(value: str) -> str:
    path = PurePosixPath(value)
    if not path.is_absolute() or ".." in path.parts or str(path) == "/":
        fail(f"--path 须为镜像内绝对文件路径：{value!r}")
    return str(path)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, type=Path, help="输入 ext4 system 镜像")
    parser.add_argument("--output", required=True, type=Path, help="输出镜像")
    parser.add_argument(
        "--path",
        required=True,
        action="append",
        type=parse_path,
        help="待移除的镜像内绝对文件路径，可重复指定",
    )
    args = parser.parse_args()
    if args.image.resolve() == args.output.resolve():
        fail("--output 禁止与 --image 指向同一文件")

    if not args.image.is_file():
        fail(f"输入镜像缺失：{args.image}")
    states: dict[str, str | None] = {}
    for member in args.path:
        state = member_state(args.image, member)
        if state is not None and state != "regular":
            fail(f"{member} 不是普通文件：{state or '未知类型'}")
        states[member] = state

    copy_image(args.image, args.output)
    for member, state in states.items():
        if state is None:
            continue
        returncode, output = debugfs(args.output, f"rm {member}", write=True)
        if returncode != 0:
            fail(f"移除 {member} 失败：{output}")
    for member in args.path:
        if member_state(args.output, member) is not None:
            fail(f"移除后仍存在 {member}")
    check_image(args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
