# SPDX-License-Identifier: GPL-3.0-or-later
"""ninja 分片里的构建目标索引：按模块名获取候选目标，结果按分片签名缓存。

soong 的图由十几个分片组成（``out/soong/build.aosp_arm64*.ninja``，本机合计
5.35 GiB），kati 的增量分片还把目标折行写在 ``build $`` 的下一行。原来按模块名
逐次全文扫描：一次烘焙要查几十个模块，每个模块两三秒，仅寻找目标就要几分钟。

这里改为按模块名获取候选：

- 扫描用 ``rg -F``，模式是 ``/模块名/`` 这样的字面量，多个模块名一次交给
  Aho-Corasick 扫描完全部分片；正则引擎不参与，页缓存命中时 5.35 GiB 一遍约 1.2 秒。
  正则只在候选表上做过滤，规模从「整个 ninja」降到「几十条」。
- 只保留 ``…/.intermediates/…/<模块名>/<变体>/<模块名>[.so]`` 形状的行，这正是
  soong 的产物落点，候选表因此很小。
- 候选表按分片的 mtime+size 签名缓存在 ``out/soong/strayloaf.ninja-index.json``，
  签名不符时整份丢弃。同一棵树重复烘焙时，第二次开始直接命中缓存，省去分片扫描。
"""

from __future__ import annotations

import json
import subprocess
from collections.abc import Sequence
from pathlib import Path

from gloves.errors import GlovesError

SHARDS = "out/soong/build.aosp_arm64*.ninja"
CACHE = Path("out/soong/strayloaf.ninja-index.json")
PREFIX = "out/soong/.intermediates/"


class TargetIndex:
    """一棵树的候选目标表：模块名 → 产物路径（写法与分片一致）。"""

    def __init__(self, tree: Path) -> None:
        self.tree = tree
        self.signature: list[list[object]] = _signature(tree)
        self.entries: dict[str, list[str]] = {}
        self._load()

    def candidates(self, names: Sequence[str]) -> dict[str, list[str]]:
        """获取若干模块名的候选目标；未登记的模块一起扫描一遍分片，结果写入缓存。"""
        if not self._fresh():
            self.entries = {}
            self._save()
        unknown = [name for name in dict.fromkeys(names) if name not in self.entries]
        if unknown:
            found = _scan(self.tree, unknown)
            for name in unknown:
                self.entries[name] = found.get(name, [])
            self._save()
        return {name: self.entries.get(name, []) for name in names}

    def _fresh(self) -> bool:
        """缓存是否还能用：分片签名一致即可。"""
        signature = _signature(self.tree)
        if signature == self.signature:
            return True
        self.signature = signature
        return False

    def _load(self) -> None:
        path = self.tree / CACHE
        if not path.is_file():
            return
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except OSError, ValueError:
            return
        if data.get("signature") != self.signature:
            return
        entries = data.get("entries")
        if not isinstance(entries, dict):
            return
        self.entries = {
            str(name): [str(path) for path in paths if isinstance(path, str)]
            for name, paths in entries.items()
            if isinstance(paths, list)
        }

    def _save(self) -> None:
        path = self.tree / CACHE
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(
                json.dumps(
                    {"signature": self.signature, "entries": self.entries}, ensure_ascii=False
                ),
                encoding="utf-8",
            )
        except OSError as error:
            raise GlovesError(f"写 ninja 目标缓存失败: {path}: {error}") from error


_INDEXES: dict[Path, TargetIndex] = {}


def candidates(tree: Path, names: Sequence[str]) -> dict[str, list[str]]:
    """一棵树里若干模块名的候选产物路径。"""
    index = _INDEXES.get(tree)
    if index is None:
        index = TargetIndex(tree)
        _INDEXES[tree] = index
    return index.candidates(names)


def _signature(tree: Path) -> list[list[object]]:
    """分片的签名：文件名、mtime 与大小。任何一片被重写都会让缓存失效。"""
    signature: list[list[object]] = []
    for shard in _shards(tree):
        stat = shard.stat()
        signature.append([shard.name, stat.st_mtime_ns, stat.st_size])
    return signature


def _shards(tree: Path) -> list[Path]:
    shards = sorted(tree.glob(SHARDS))
    if not shards:
        raise GlovesError(f"soong 的 ninja 分片缺失: {tree / 'out/soong'}")
    return shards


def _scan(tree: Path, names: list[str]) -> dict[str, list[str]]:
    """一次扫描取出若干模块名的候选目标。

    ``rg -F`` 的字面量模式由 Aho-Corasick 处理，多个模块名一起给只扫一遍分片；
    输出里既有规则的产物行，也有依赖行（路径出现在输入一侧），两者都收，后续按
    产物形状过滤。
    """
    if not names:
        return {}
    argv = ["rg", "--no-filename", "--no-line-number", "--no-messages", "-F"]
    for name in names:
        argv += ["-e", f"/{name}/"]
    argv += [str(shard) for shard in _shards(tree)]
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    if result.returncode not in (0, 1):
        raise GlovesError(f"扫描 ninja 分片失败: {result.stderr.strip()}")

    found: dict[str, list[str]] = {name: [] for name in names}
    seen: dict[str, set[str]] = {name: set() for name in names}
    for line in result.stdout.splitlines():
        path = _path_of(line)
        if path is None:
            continue
        for name in names:
            if not _is_artifact(path, name):
                continue
            if path in seen[name]:
                continue
            seen[name].add(path)
            found[name].append(path)
    return found


def _path_of(line: str) -> str | None:
    """从一行 ninja 里取出产物路径。

    目标的写法有两种：一条 ``build <目标>: <规则>`` 的整行，以及 soong 折行时的
    ``build $`` 加下一行的 ``<目标>: $``。两种都在行里找一个指向 ``.intermediates``
    的路径即可，末尾的 ``:`` 与续行符 ``$`` 去掉。
    """
    for token in line.split():
        if PREFIX in token or token.startswith("./" + PREFIX):
            return token.rstrip(":$")
    return None


def _is_artifact(path: str, name: str) -> bool:
    """路径是不是 ``…/<模块名>/<变体>/<模块名>[.so]`` 这个产物位置。"""
    parts = path.split("/")
    if len(parts) < 4:
        return False
    if parts[-1] not in (name, name + ".so"):
        return False
    return parts[-3] == name


def variant_of(path: str) -> str:
    """产物路径里的变体目录名（``android_vendor_arm64_armv8-a_shared`` 一类）。"""
    parts = path.split("/")
    return parts[-2] if len(parts) >= 2 else ""
