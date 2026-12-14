# SPDX-License-Identifier: GPL-3.0-or-later
"""摘要计算入口：阶段 crumb、loaf 校验与 pantry 核对共用同一份实现。"""

from __future__ import annotations

import hashlib
import os
import sqlite3
import stat
from pathlib import Path
from typing import NamedTuple

import xxhash

from . import sandbox
from .errors import GlovesError

# 1 MiB 分块：镜像动辄数 GB，整份读入占内存，块再小则系统调用开销显著
BLOCK = 1 << 20
# 逐文件内容摘要的算法。树里的文件平均只有几十 KB，耗时集中在 open/read/close，
# sha256 的算力优势发挥不出来：1.9 GB / 92k 文件上 sha256 2.2 秒、blake3 2.6 秒、
# xxh3-128 1.0 秒。128 位对逐文件摘要足够，树指纹外层仍是 sha256。
CONTENT_ALGORITHM = "xxh3_128"
# 沙箱里按算法找同名工具；xxh3-128 的工具叫 xxh128sum
SANDBOX_TOOLS = {"xxh3_128": "xxh128sum"}
# 文件摘要缓存的表结构：键是逐文件摘要的全部依据
CACHE_NAME = "digest.sqlite3"
CACHE_SCHEMA = (
    "CREATE TABLE IF NOT EXISTS files ("
    "path TEXT PRIMARY KEY, size INTEGER NOT NULL,"
    " mtime_ns INTEGER NOT NULL, digest TEXT NOT NULL) WITHOUT ROWID"
)
# 查表按 400 条一批：参数与结果都留在页缓存里，批再大也快不了
LOOKUP_CHUNK = 400


class Entry(NamedTuple):
    """排序后的一条树内条目，字段与指纹行一一对应。

    这里用 ``NamedTuple`` 而不用 ``dataclass``：九万个条目的构造与属性访问都在内层循环里，
    tuple 子类的开销比普通对象小一个量级。
    """

    rel: str
    kind: str
    perm: int
    size: int
    target: str
    path: str
    mtime_ns: int


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hash_file(path: Path, algorithm: str = "sha256") -> str:
    """文件内容哈希。

    发行版 rootfs 里有属主也不可读的文件（``dbus-daemon-launch-helper`` 的
    ``---s--x---``），宿主身份无法读取字节；这类文件交给无特权沙箱，那里的 uid 0 对映射
    范围内的文件持有 CAP_DAC_OVERRIDE，读到的字节与 rootfs 里的一致。
    """
    try:
        handle = path.open("rb")
    except PermissionError:
        return _hash_sandboxed(path, algorithm)
    digest = hashlib.new(algorithm)
    with handle:
        for block in iter(lambda: handle.read(BLOCK), b""):
            digest.update(block)
    return digest.hexdigest()


def _hash_sandboxed(path: Path, algorithm: str) -> str:
    """在沙箱里按同一算法算一份哈希。"""
    tool = SANDBOX_TOOLS.get(algorithm, f"{algorithm}sum")
    output = sandbox.run([tool, str(path)], label=tool)
    digest = output.split(maxsplit=1)[0] if output.strip() else ""
    width = 16 if algorithm == CONTENT_ALGORITHM else hashlib.new(algorithm).digest_size
    if len(digest) != width * 2:
        raise GlovesError(f"沙箱内的 {tool} 输出无法解析: {output!r}")
    return digest


def sha256_file(path: Path) -> str:
    return hash_file(path, "sha256")


# --------------------------------------------------------------- 逐文件摘要缓存


# 缓存的落点由入口按仓库布局设定；库调用与用例默认不写缓存，临时目录里的树不值得记账
_cache_file: Path | None = None
_connection: sqlite3.Connection | None = None


def use_cache(path: Path | None) -> None:
    """设定逐文件摘要的缓存文件；传 ``None`` 关闭缓存。"""
    global _cache_file, _connection
    if _connection is not None:
        _connection.close()
    _cache_file, _connection = path, None


def _cache() -> sqlite3.Connection | None:
    """取缓存连接；未设定落点时返回 ``None``，摘要照常现算。"""
    global _connection
    if _cache_file is None:
        return None
    if _connection is None:
        _cache_file.parent.mkdir(parents=True, exist_ok=True)
        try:
            connection = sqlite3.connect(_cache_file, timeout=10)
            connection.execute("PRAGMA journal_mode=WAL")
            connection.execute("PRAGMA synchronous=NORMAL")
            connection.execute(CACHE_SCHEMA)
        except sqlite3.DatabaseError as exc:
            raise GlovesError(f"摘要缓存无法使用: {_cache_file}: {exc}") from exc
        _connection = connection
    return _connection


def _known(connection: sqlite3.Connection, files: list[Entry]) -> dict[str, tuple[int, int, str]]:
    """按路径批量取回上一次记录：字节数与 mtime 也读回来，调用方逐条比对。"""
    known: dict[str, tuple[int, int, str]] = {}
    for start in range(0, len(files), LOOKUP_CHUNK):
        chunk = files[start : start + LOOKUP_CHUNK]
        marks = ",".join("?" * len(chunk))
        query = f"SELECT path, size, mtime_ns, digest FROM files WHERE path IN ({marks})"
        for path, size, mtime_ns, digest in connection.execute(query, [row.path for row in chunk]):
            known[path] = (size, mtime_ns, digest)
    return known


def _remember(connection: sqlite3.Connection, fresh: list[tuple[str, int, int, str]]) -> None:
    connection.executemany(
        "INSERT OR REPLACE INTO files (path, size, mtime_ns, digest) VALUES (?, ?, ?, ?)",
        fresh,
    )
    connection.commit()


# ------------------------------------------------------------------ 树指纹


def tree_digest(root: Path, *, content: bool = False, cache: bool = True) -> str:
    """结构指纹：相对位置、条目类型、权限位与字节数的排序拼接。

    ``content`` 为真时追加逐文件内容摘要，用于复用判定与交付包核对。权限位取 ``lstat``，
    符号链接记目标文本，``.git`` 目录跳过。

    条目类型只看 ``lstat``，符号链接始终不跟随：跟随会让指纹取决于宿主状态。发行版 rootfs
    里的 ``dev/stdout`` 指向 ``/proc/self/fd/1``，那条 fd 是终端、管道还是重定向到的文件，
    由调用命令的方式决定；同一棵树因此会在两次构建之间算出两个指纹。

    ``cache`` 为真且入口设定了缓存落点时，逐文件摘要按 ``(路径, 字节数, mtime_ns)`` 复用
    上一轮的记录。reflink 复制保留 mtime，prepare 每轮重建的源码副本因此照常命中；代价是
    内容变过而这三项都没变时读回旧值，``pantry`` 的声明校验为此关掉缓存。
    """
    rows = _walk(Path(root))
    digests = _file_digests(rows, cache=cache) if content else {}
    digest = hashlib.sha256()
    for entry in rows:
        line = f"{entry.rel}:{entry.kind}:{entry.perm:04o}:{entry.size}"
        if entry.kind == "l":
            line += f":->{entry.target}"
        elif entry.kind == "f" and content:
            line += f":{digests[entry.path]}"
        digest.update(f"{line}\n".encode())
    return digest.hexdigest()


def _walk(root: Path) -> list[Entry]:
    """一次 ``scandir`` 加一次 ``lstat`` 走完，返回按相对路径排序的条目。

    ``Path.rglob`` 会对每个条目额外调一次 ``is_dir``，92k 个文件上这一项就是 1.4 秒：
    目录类型由 ``d_type`` 直接给出，只有文件需要一个 ``lstat`` 拿尺寸与权限位。
    """
    rows: list[Entry] = []
    prefix = str(root).rstrip("/") + "/"
    stack = [str(root)]
    while stack:
        with os.scandir(stack.pop()) as entries:
            for entry in entries:
                if entry.is_dir(follow_symlinks=False):
                    stack.append(entry.path)
                    continue
                path = entry.path
                rel = path[len(prefix) :] if path.startswith(prefix) else path
                if rel.partition("/")[0] == ".git":
                    continue
                info = entry.stat(follow_symlinks=False)
                perm = info.st_mode & 0o7777
                mode = stat.S_IFMT(info.st_mode)
                if mode == stat.S_IFLNK:
                    rows.append(Entry(rel, "l", perm, info.st_size, os.readlink(path), path, 0))
                elif mode == stat.S_IFREG:
                    rows.append(Entry(rel, "f", perm, info.st_size, "", path, info.st_mtime_ns))
                else:
                    # 设备节点、管道、套接字：记位置与类型，不读内容
                    rows.append(Entry(rel, "o", perm, info.st_size, "", path, 0))
    # 排序按路径分段比较，与逐级列目录的顺序一致：``.hidden/x`` 在 ``.hidden-y`` 之前
    rows.sort(key=lambda entry: entry.rel.split("/"))
    return rows


def _file_digests(rows: list[Entry], *, cache: bool) -> dict[str, str]:
    """逐文件内容摘要：命中缓存则免去读取，未命中的算完写回。"""
    files = [entry for entry in rows if entry.kind == "f"]
    connection = _cache() if cache and files else None
    known = _known(connection, files) if connection is not None else {}
    digests: dict[str, str] = {}
    fresh: list[tuple[str, int, int, str]] = []
    for entry in files:
        hit = known.get(entry.path)
        if hit is not None and hit[0] == entry.size and hit[1] == entry.mtime_ns:
            digests[entry.path] = hit[2]
            continue
        digests[entry.path] = content_digest(Path(entry.path))
        fresh.append((entry.path, entry.size, entry.mtime_ns, digests[entry.path]))
    if connection is not None and fresh:
        _remember(connection, fresh)
    return digests


def content_digest(path: Path) -> str:
    """单个文件的内容摘要；属主读不到字节时交给沙箱里的 ``xxh128sum``。"""
    try:
        handle = path.open("rb")
    except PermissionError:
        return _hash_sandboxed(path, CONTENT_ALGORITHM)
    digest = xxhash.xxh3_128()
    with handle:
        for block in iter(lambda: handle.read(BLOCK), b""):
            digest.update(block)
    return digest.hexdigest()
