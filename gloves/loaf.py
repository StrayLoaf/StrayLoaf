# SPDX-License-Identifier: GPL-3.0-or-later
"""loaf 与 slice：按 crumb 读取交付包、计算标识、校验内容。

标识按切片名的 UTF-8 字节序排序，每片写成一行 ``切片名:sha256``，以换行连接后取 SHA-256 的前 8 位。
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path

from .digest import sha256_bytes, sha256_file
from .errors import CrumbError

CRUMB_NAME = "crumb.json"
SCHEMA = 1
ID_LENGTH = 8


def compute_loaf_id(payloads: dict[str, str]) -> str:
    # 按 UTF-8 字节排序，结果与区域设置无关
    ordered = sorted(payloads.items(), key=lambda item: item[0].encode())
    lines = [f"{name}:{digest}" for name, digest in ordered]
    return sha256_bytes("\n".join(lines).encode())[:ID_LENGTH]


def read_crumb(path: Path) -> dict:
    try:
        with path.open(encoding="utf-8") as handle:
            crumb = json.load(handle)
    except FileNotFoundError as exc:
        raise CrumbError(f"crumb 缺失: {path}") from exc
    except json.JSONDecodeError as exc:
        raise CrumbError(f"crumb 格式错误: {path}: {exc}") from exc
    if not isinstance(crumb, dict):
        raise CrumbError(f"crumb 顶层须为对象: {path}")
    if crumb.get("schema") != SCHEMA:
        raise CrumbError(f"crumb schema 版本未知: {path}: {crumb.get('schema')!r}")
    return crumb


def allocated_bytes(path: Path) -> int:
    """实占字节：``st_blocks`` 以 512 字节为单位，稀疏镜像的空洞不计入。"""
    return path.stat().st_blocks * 512


@dataclass(frozen=True)
class SliceEntry:
    name: str
    digest: str
    payload: Path
    size: int
    allocated: int
    # crumb 里记录的标称字节数；旧 crumb 缺这个字段时填 -1，跳过尺寸比对
    declared_bytes: int


@dataclass
class Loaf:
    path: Path
    crumb: dict
    slices: list[SliceEntry] = field(default_factory=list)

    @property
    def loaf_id(self) -> str:
        return str(self.crumb.get("loaf_id", ""))

    @property
    def recipe(self) -> str:
        return str(self.crumb.get("recipe", ""))

    @property
    def device(self) -> str:
        return str(self.crumb.get("device", ""))

    @property
    def system(self) -> str:
        return str(self.crumb.get("system", ""))

    @property
    def built_at(self) -> str:
        return str(self.crumb.get("built_at", ""))

    @property
    def size(self) -> int:
        return sum(item.size for item in self.slices)

    @property
    def allocated(self) -> int:
        return sum(item.allocated for item in self.slices)

    def payload_digests(self) -> dict[str, str]:
        return {item.name: item.digest for item in self.slices}


def _slice_payload(slice_dir: Path) -> Path:
    candidates = sorted(p for p in slice_dir.iterdir() if p.is_file() and p.name != CRUMB_NAME)
    if len(candidates) != 1:
        raise CrumbError(f"切片 {slice_dir.name} 的 payload 数量异常: {len(candidates)}")
    return candidates[0]


def load_loaf(path: Path) -> Loaf:
    crumb = read_crumb(path / CRUMB_NAME)
    if not crumb.get("recipe"):
        raise CrumbError(f"crumb 缺少 recipe: {path / CRUMB_NAME}")
    entries: list[SliceEntry] = []
    payloads = crumb.get("payloads")
    if not isinstance(payloads, list) or not payloads:
        raise CrumbError(f"crumb 缺少 payloads: {path / CRUMB_NAME}")
    for item in payloads:
        if not isinstance(item, dict) or "slice" not in item or "sha256" not in item:
            raise CrumbError(f"payloads 条目字段缺失: {item!r}")
        name = str(item["slice"])
        slice_dir = path / name
        if not slice_dir.is_dir():
            raise CrumbError(f"切片目录缺失: {slice_dir}")
        payload = _slice_payload(slice_dir)
        stat = payload.stat()
        digest = str(item["sha256"])
        entries.append(
            SliceEntry(
                name=name,
                digest=digest,
                payload=payload,
                size=stat.st_size,
                allocated=allocated_bytes(payload),
                declared_bytes=int(item.get("bytes", -1)),
            )
        )
    return Loaf(path=path, crumb=crumb, slices=entries)


def verify_loaf(loaf: Loaf, *, payloads: bool = True) -> list[str]:
    """返回问题清单，空清单表示校验通过。

    ``payloads`` 为假时跳过逐片内容哈希，只核对 crumb 一致性、尺寸与 loaf_id，供 ``pack``
    的复用判定使用。
    """
    issues: list[str] = []
    for entry in loaf.slices:
        slice_crumb_path = entry.payload.parent / CRUMB_NAME
        if not slice_crumb_path.is_file():
            issues.append(f"slice {entry.name}: 缺少 {slice_crumb_path.name}")
            continue
        slice_crumb = read_crumb(slice_crumb_path)
        recorded = str(slice_crumb.get("payload", {}).get("sha256", ""))
        if entry.declared_bytes >= 0 and entry.declared_bytes != entry.size:
            issues.append(
                f"slice {entry.name}: payload 尺寸与 crumb 记录不符: "
                f"{entry.size} != {entry.declared_bytes}"
            )
        if recorded != entry.digest:
            issues.append(f"slice {entry.name}: 单片 crumb 与顶层 crumb 记录的哈希不符")
        if payloads:
            actual = sha256_file(entry.payload)
            if recorded != actual:
                issues.append(f"slice {entry.name}: payload 哈希与 crumb 记录不符")
        if str(slice_crumb.get("loaf_id", "")) != loaf.loaf_id:
            issues.append(f"slice {entry.name}: 单片 crumb 的 loaf_id 与顶层不一致")

    recomputed = compute_loaf_id(loaf.payload_digests())
    if recomputed != loaf.loaf_id:
        issues.append(f"loaf_id 不符: crumb 记录 {loaf.loaf_id or '空'}，重算得到 {recomputed}")

    dir_name = loaf.path.name
    expected = f"{loaf.recipe.replace('/', '-')}-{loaf.loaf_id}"
    if dir_name != expected:
        issues.append(f"目录名与 crumb 不一致: {dir_name}，期望 {expected}")
    return issues


def find_loaf(layout, selector: str) -> Loaf:
    direct = Path(selector).expanduser()
    if (direct / CRUMB_NAME).is_file():
        return load_loaf(direct.resolve())
    if not layout.loaves.is_dir():
        raise CrumbError(f"loaf 目录为空: {layout.loaves}")
    matches = [p for p in sorted(layout.loaves.iterdir()) if p.is_dir() and selector in p.name]
    if not matches:
        raise CrumbError(f"未找到匹配 {selector} 的 loaf")
    if len(matches) > 1:
        names = "、".join(p.name for p in matches)
        raise CrumbError(f"匹配 {selector} 的 loaf 有多个: {names}")
    return load_loaf(matches[0])
