# SPDX-License-Identifier: GPL-3.0-or-later
"""阶段之间的文件放置：``cp -a --reflink=auto``，文件系统不支持时完整复制。"""

from __future__ import annotations

import subprocess
from pathlib import Path

from .errors import GlovesError


def tree_argv(source: Path, target: Path) -> list[str]:
    # 末尾的 /. 让 cp 合并目录内容到目标，不生成同名子目录
    return ["cp", "-a", "-f", "--reflink=auto", "--sparse=always", f"{source}/.", str(target)]


def file_argv(source: Path, target: Path) -> list[str]:
    return ["cp", "-a", "-f", "--reflink=auto", "--sparse=always", str(source), str(target)]


def place_tree(source: Path, target: Path) -> None:
    target.mkdir(parents=True, exist_ok=True)
    _run(tree_argv(source, target), f"复制目录失败: {source}")


def place_file(source: Path, target: Path) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    _run(file_argv(source, target), f"复制文件失败: {source}")


def _run(argv: list[str], message: str) -> None:
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise GlovesError(f"{message}: {result.stderr.strip()}")
