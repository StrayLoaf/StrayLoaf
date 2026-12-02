# SPDX-License-Identifier: GPL-3.0-or-later
"""ninja 分片里的构建目标索引：按模块名取候选目标，结果按分片签名缓存。"""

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
    def __init__(self, tree: Path) -> None:
        self.tree = tree
        self.signature: list[list[object]] = _signature(tree)
        self.entries: dict[str, list[str]] = {}
        self._load()

    def candidates(self, names: Sequence[str]) -> dict[str, list[str]]:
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
    index = _INDEXES.get(tree)
    if index is None:
        index = TargetIndex(tree)
        _INDEXES[tree] = index
    return index.candidates(names)


def _signature(tree: Path) -> list[list[object]]:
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
    for token in line.split():
        if PREFIX in token or token.startswith("./" + PREFIX):
            return token.rstrip(":$")
    return None


def _is_artifact(path: str, name: str) -> bool:
    parts = path.split("/")
    if len(parts) < 4:
        return False
    if parts[-1] not in (name, name + ".so"):
        return False
    return parts[-3] == name


def variant_of(path: str) -> str:
    parts = path.split("/")
    return parts[-2] if len(parts) >= 2 else ""
