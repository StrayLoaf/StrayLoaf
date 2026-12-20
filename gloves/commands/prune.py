# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves prune：按构建序号清理旧的 loaf，可选清空编译缓存。

每组配方保留最新若干份，连同同名归档一起删除；阶段目录保持原样。``--cache`` 另行
清空 ``cache/ccache``，下一次用时会重新生成配置与目录。
"""

from __future__ import annotations

import shutil
from dataclasses import dataclass
from pathlib import Path

from .. import digest
from ..errors import CrumbError, UsageError
from ..layout import Layout
from ..loaf import CRUMB_NAME, read_crumb
from ..progress import human_size
from ..space import allocated_bytes
from ..ui import Ui

BUILD_NUMBER = ".build-number"


@dataclass(frozen=True)
class Item:
    path: Path
    archive: Path
    recipe: str
    build_number: int

    @property
    def bytes(self) -> int:
        archive = self.archive.stat().st_size if self.archive.is_file() else 0
        return allocated_bytes(self.path) + archive


def run(layout: Layout, ui: Ui, args) -> int:
    if args.keep < 1:
        raise UsageError(f"--keep 至少为 1，收到 {args.keep}")
    if args.cache:
        _prune_cache(layout, ui, args.dry_run)
    if not layout.loaves.is_dir():
        if not args.cache:
            ui.step(f"loaf 目录尚不存在: {layout.loaves}")
        return 0

    items = _collect(layout, ui)
    doomed = _plan(items, args.keep)
    if not doomed:
        ui.task(f"没有需要清理的 loaf：{len(items)} 份都在保留范围内")
        return 0

    total = sum(item.bytes for item in doomed)
    for item in doomed:
        ui.info(f"{item.path.name}  构建号 {item.build_number}  {human_size(item.bytes)}")
    if args.dry_run:
        ui.step(f"dry-run: 将删除 {len(doomed)} 份，释放约 {human_size(total)}")
        return 0

    for item in doomed:
        _remove(item, ui)
    ui.task(f"prune: 删除 {len(doomed)} 份 loaf，释放约 {human_size(total)}")
    return 0


def _collect(layout: Layout, ui: Ui) -> list[Item]:
    items: list[Item] = []
    for path in sorted(layout.loaves.iterdir()):
        if not path.is_dir():
            continue
        if not (path / CRUMB_NAME).is_file():
            ui.warn(f"跳过 {path.name}: 缺少 {CRUMB_NAME}")
            continue
        try:
            crumb = read_crumb(path / CRUMB_NAME)
        except CrumbError as exc:
            ui.warn(f"跳过 {path.name}: {exc}")
            continue
        recipe = str(crumb.get("recipe", ""))
        if not recipe:
            ui.warn(f"跳过 {path.name}: crumb 未记录配方")
            continue
        build_number = _build_number(path)
        if build_number is None:
            ui.warn(f"跳过 {path.name}: {BUILD_NUMBER} 缺失或损坏，留在原地")
            continue
        items.append(
            Item(
                path=path,
                archive=path.parent / f"{path.name}.tar.zst",
                recipe=recipe,
                build_number=build_number,
            )
        )
    return items


def _build_number(path: Path) -> int | None:
    try:
        return int((path / BUILD_NUMBER).read_text(encoding="utf-8").strip())
    except OSError, ValueError:
        return None


def _plan(items: list[Item], keep: int) -> list[Item]:
    groups: dict[str, list[Item]] = {}
    for item in items:
        groups.setdefault(item.recipe, []).append(item)

    doomed: list[Item] = []
    for group in groups.values():
        ordered = sorted(group, key=lambda item: (item.build_number, item.path.name))
        doomed.extend(ordered[:-keep] if len(ordered) > keep else [])
    return doomed


def _remove(item: Item, ui: Ui) -> None:
    ui.info(f"删除 {item.path.name}")
    shutil.rmtree(item.path)
    if item.archive.is_file():
        item.archive.unlink()


def _prune_cache(layout: Layout, ui: Ui, dry_run: bool) -> None:
    """清空缓存：ccache 自己只按上限淘汰，这里给一个明确的回收入口。

    逐文件摘要缓存一并清掉：它按路径、字节数与 mtime 记账，清空后只是下一轮多读一遍
    字节，判定结果不变。
    """
    _clear_tree(layout.cache / "ccache", "编译缓存", ui, dry_run)
    cache = layout.cache / digest.CACHE_NAME
    _clear_files(_cache_parts(cache), "摘要缓存", ui, dry_run)


def _clear_tree(root: Path, label: str, ui: Ui, dry_run: bool) -> None:
    if not root.is_dir():
        ui.task(f"{label}尚不存在: {root}")
        return
    total = allocated_bytes(root)
    if dry_run:
        ui.step(f"dry-run: 将清空{label} {root}，释放约 {human_size(total)}")
        return
    shutil.rmtree(root)
    ui.task(f"prune: 清空{label} {root}，释放约 {human_size(total)}")


def _clear_files(paths: list[Path], label: str, ui: Ui, dry_run: bool) -> None:
    """按文件清空：摘要缓存是一个文件加 SQLite 的 WAL 边车。"""
    present = [path for path in paths if path.is_file()]
    if not present:
        ui.task(f"{label}尚不存在: {paths[0]}")
        return
    total = sum(path.stat().st_size for path in present)
    if dry_run:
        ui.step(f"dry-run: 将清空{label} {paths[0]}，释放约 {human_size(total)}")
        return
    for path in present:
        path.unlink()
    ui.task(f"prune: 清空{label} {paths[0]}，释放约 {human_size(total)}")


def _cache_parts(path: Path) -> list[Path]:
    """摘要缓存的文件与 WAL 边车。"""
    return [path, path.with_name(f"{path.name}-wal"), path.with_name(f"{path.name}-shm")]
