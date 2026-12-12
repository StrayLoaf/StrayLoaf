# SPDX-License-Identifier: GPL-3.0-or-later
"""摘要计算入口：阶段 crumb、loaf 校验与 pantry 核对共用同一份实现。"""

from __future__ import annotations

import hashlib
import os
import stat
from pathlib import Path

from . import sandbox
from .errors import GlovesError

# 1 MiB 分块：镜像动辄数 GB，整份读入占内存，块再小则系统调用开销显著
BLOCK = 1 << 20


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hash_file(path: Path, algorithm: str = "sha256") -> str:
    """文件内容哈希。

    发行版 rootfs 里有属主也不可读的文件（``dbus-daemon-launch-helper`` 的
    ``---s--x---``），宿主身份拿不到字节；这类文件交给无特权沙箱，那里的 uid 0 对映射
    范围内的文件持有 CAP_DAC_OVERRIDE，读到的字节与 rootfs 里的一致。
    """
    if path.exists() and not os.access(path, os.R_OK):
        return _hash_sandboxed(path, algorithm)
    digest = hashlib.new(algorithm)
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(BLOCK), b""):
            digest.update(block)
    return digest.hexdigest()


def _hash_sandboxed(path: Path, algorithm: str) -> str:
    """在沙箱里按同一算法算一份哈希。"""
    tool = f"{algorithm}sum"
    output = sandbox.run([tool, str(path)], label=tool)
    digest = output.split(maxsplit=1)[0] if output.strip() else ""
    if len(digest) != hashlib.new(algorithm).digest_size * 2:
        raise GlovesError(f"沙箱内的 {tool} 输出无法解析: {output!r}")
    return digest


def sha256_file(path: Path) -> str:
    return hash_file(path, "sha256")


def tree_digest(root: Path, *, content: bool = False) -> str:
    """结构指纹：相对位置、条目类型、权限位与字节数的排序拼接。

    ``content`` 为真时追加逐文件内容哈希，用于复用判定与交付包核对。权限位为 ``lstat``，
    符号链接记目标文本，``.git`` 目录跳过。

    条目类型只看 ``lstat``，符号链接一律不跟随：跟随会让指纹取决于宿主状态。发行版 rootfs
    里的 ``dev/stdout`` 指向 ``/proc/self/fd/1``，那条 fd 是终端、管道还是重定向到的文件，
    由调用命令的方式决定；同一棵树因此会在两次构建之间算出两个指纹。
    """
    digest = hashlib.sha256()
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if rel.split("/")[0] == ".git":
            continue
        info: os.stat_result = path.lstat()
        mode = stat.S_IFMT(info.st_mode)
        if mode == stat.S_IFDIR:
            continue
        if mode == stat.S_IFLNK:
            kind = "l"
        elif mode == stat.S_IFREG:
            kind = "f"
        else:
            # 设备节点、管道、套接字：记位置与类型，不读内容
            kind = "o"
        line = f"{rel}:{kind}:{info.st_mode & 0o7777:04o}:{info.st_size}"
        if kind == "l":
            line += f":->{path.readlink().as_posix()}"
        elif content and kind == "f":
            line += f":{sha256_file(path)}"
        digest.update(f"{line}\n".encode())
    return digest.hexdigest()
