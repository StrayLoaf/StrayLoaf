# SPDX-License-Identifier: GPL-3.0-or-later
"""摘要计算入口：阶段 crumb、loaf 校验与 pantry 核对共用同一份实现。"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path

# 1 MiB 分块：镜像动辄数 GB，整份读入占内存，块再小则系统调用开销显著
BLOCK = 1 << 20


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hash_file(path: Path, algorithm: str = "sha256") -> str:
    digest = hashlib.new(algorithm)
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(BLOCK), b""):
            digest.update(block)
    return digest.hexdigest()


def sha256_file(path: Path) -> str:
    return hash_file(path, "sha256")


def tree_digest(root: Path, *, content: bool = False) -> str:
    """结构指纹：相对位置、条目类型、权限位与字节数的排序拼接。

    ``content`` 为真时追加逐文件内容哈希，用于复用判定与交付包核对。权限位为 ``lstat``，
    符号链接记目标文本，``.git`` 目录跳过。
    """
    digest = hashlib.sha256()
    for path in sorted(p for p in root.rglob("*") if p.is_file()):
        rel = path.relative_to(root).as_posix()
        if rel.split("/")[0] == ".git":
            continue
        info: os.stat_result = path.lstat()
        kind = "l" if path.is_symlink() else "f"
        line = f"{rel}:{kind}:{info.st_mode & 0o7777:04o}:{info.st_size}"
        if kind == "l":
            line += f":->{path.readlink().as_posix()}"
        elif content:
            line += f":{sha256_file(path)}"
        digest.update(f"{line}\n".encode())
    return digest.hexdigest()
