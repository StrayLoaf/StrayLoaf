# SPDX-License-Identifier: GPL-3.0-or-later
"""板级模块：按 modules.dep 求依赖闭包，平铺成 Android 的模块目录。"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

from gloves import place
from gloves.errors import GlovesError
from gloves.ui import Ui

# modules.builtin 记的是安装路径，带 kernel/ 前缀；构建树里的 ko 按源码树路径落盘
INSTALL_PREFIX = "kernel/"
# 生成索引与加载顺序都要用的附件，平铺后原样带过去
INDEX_FILES = ("modules.order", "modules.builtin", "modules.builtin.modinfo")


def collect(tree: Path, out: Path, names: list[str], ui: Ui) -> dict:
    """按模块清单把闭包平铺到 ``<out>/lib/modules/<release>/``，返回统计。"""
    release = _release(tree)
    pruned = prune_stale(tree, ui)

    index = out.parent / f".{out.name}-index"
    if index.exists():
        shutil.rmtree(index)
    staged = index / "lib" / "modules" / release
    staged.mkdir(parents=True)
    _copy_index(tree, staged)
    for ko in sorted(tree.rglob("*.ko")):
        target = staged / ko.relative_to(tree)
        target.parent.mkdir(parents=True, exist_ok=True)
        place.place_file(ko, target)

    # 依赖闭包要从完整的模块索引里求：闭包自身就是 modules.dep 的子图
    _depmod(index, release)
    ordered = closure(staged / "modules.dep", names)

    flat = out / "lib" / "modules" / release
    flat.mkdir(parents=True, exist_ok=True)
    for relative in ordered:
        place.place_file(staged / relative, flat / Path(relative).name)
    _copy_index(tree, flat)
    # 平铺后的路径与索引都已变化，索引需按新布局重算，modules.load 才与它对得上
    _depmod(out, release)
    # modules.load 列清单里的模块名，依赖顺序交给 libmodprobe 按 modules.dep 处理
    (flat / "modules.load").write_text("".join(f"{name}.ko\n" for name in names), encoding="utf-8")
    shutil.rmtree(index)

    ui.info(
        f"模块 {len(ordered)} 个（清单 {len(names)} 项，清理陈旧 {pruned} 个），内核版本 {release}"
    )
    return {"release": release, "modules": len(ordered), "declared": len(names), "pruned": pruned}


def prune_stale(tree: Path, ui: Ui) -> int:
    """删除已改为内建、却被历史构建留在输出目录里的 ko。

    ``make modules`` 不清理上一个配置的产物：符号从 m 改成 y 之后旧 ko 仍在，depmod 把
    它编进 modules.dep，闭包于是把它带进 ramdisk。判据为 ``modules.builtin``。
    """
    builtin_file = tree / "modules.builtin"
    if not builtin_file.is_file():
        raise GlovesError(f"缺少 {builtin_file}，先完成一次模块构建")
    builtin = {
        line.strip().removeprefix(INSTALL_PREFIX)
        for line in builtin_file.read_text(encoding="utf-8").splitlines()
        if line.strip()
    }
    stale = sorted(ko for ko in tree.rglob("*.ko") if ko.relative_to(tree).as_posix() in builtin)
    for ko in stale:
        ui.debug(f"删除陈旧模块 {ko.relative_to(tree)}")
        ko.unlink()
    return len(stale)


def read_names(path: Path) -> list[str]:
    """读模块清单：每行一个模块名，``#`` 之后是注释。"""
    names: list[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        name = raw.split("#", 1)[0].strip()
        if name:
            names.append(name)
    return names


def read_dep(path: Path) -> dict[str, tuple[str, list[str]]]:
    """解析 ``modules.dep``：每行形如 ``相对路径: 依赖路径...``，返回模块名到
    ``(相对路径, 依赖名列表)`` 的映射。"""
    entries: dict[str, tuple[str, list[str]]] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        if not raw.strip():
            continue
        relative, _, dependencies = raw.partition(":")
        relative = relative.strip()
        entries[Path(relative).stem] = (
            relative,
            [Path(item).stem for item in dependencies.split()],
        )
    return entries


def closure(dep_file: Path, names: list[str]) -> list[str]:
    """按 modules.dep 求清单的依赖闭包，依赖排在前面。"""
    entries = read_dep(dep_file)
    missing = [name for name in names if name not in entries]
    if missing:
        raise GlovesError(
            "模块清单里有未构建的模块: "
            + "、".join(missing)
            + "\n检查 board.fragment 里对应的 CONFIG 是否生效"
        )

    ordered: list[str] = []
    visited: set[str] = set()

    def visit(name: str) -> None:
        if name in visited:
            return
        visited.add(name)
        for dependency in entries[name][1]:
            visit(dependency)
        ordered.append(entries[name][0])

    for name in names:
        visit(name)
    return ordered


def _release(tree: Path) -> str:
    path = tree / "include" / "config" / "kernel.release"
    if not path.is_file():
        raise GlovesError(f"缺少 {path}，先完成一次内核构建")
    release = path.read_text(encoding="utf-8").strip()
    if not release:
        raise GlovesError(f"{path} 内容为空，内核版本无从确定")
    return release


def _copy_index(tree: Path, target: Path) -> None:
    for name in INDEX_FILES:
        source = tree / name
        if source.is_file():
            shutil.copyfile(source, target / name)


def _depmod(root: Path, release: str) -> None:
    """按 lib/modules/<release> 的布局重建索引。"""
    result = subprocess.run(
        ["depmod", "-b", str(root), release], capture_output=True, text=True, check=False
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"depmod 失败: {release}: {detail}")
