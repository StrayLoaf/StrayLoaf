# SPDX-License-Identifier: GPL-3.0-or-later
"""AOSP 树的定位：soong 编译与 aapt2 打包共用同一套解析顺序。

依次读 ``build.<后端>.tree``、``inputs.toolchain.aosp_tree``、``STRAYLOAF_AOSP_TREE`` 与
``/mnt/aosp``，以所需标记判定可用性。
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

from gloves.errors import RecipeError
from gloves.recipe import Recipe
from gloves.ui import Ui

# 两种后端的完整性标记，相对树根
SOONG_MARKER = "build/soong"
SDK_MARKER = "prebuilts/sdk"
# 终端里问到过的树：(配方全名, 标记) → 路径
_ASKED: dict[tuple[str, str], Path] = {}


def tree_path(
    recipe: Recipe,
    spec: dict,
    ui: Ui | None = None,
    *,
    marker: str = SOONG_MARKER,
) -> Path:
    declared = (
        spec.get("tree")
        or (recipe.inputs.get("toolchain") or {}).get("aosp_tree")
        or os.environ.get("STRAYLOAF_AOSP_TREE")
        or "/mnt/aosp"
    )
    tree = Path(str(declared)).expanduser()
    if _usable(tree, marker):
        return tree
    asked = _ASKED.get((recipe.name, marker))
    if asked is not None and _usable(asked, marker):
        return asked
    if ui is None or not sys.stdin.isatty():
        raise RecipeError(
            f"AOSP 树不完整（缺少 {marker}）: {tree}；用 build 段的 tree、"
            "inputs.toolchain.aosp_tree 或 STRAYLOAF_AOSP_TREE 指定，"
            "或者改用 --hal prebuilt 导入预制产物"
        )
    ui.warn(f"AOSP 树不完整（缺少 {marker}）: {tree}")
    while True:
        raw = input(f"AOSP 树根目录（需包含 {marker}，留空则终止）: ").strip()
        if not raw:
            raise RecipeError("未指定 AOSP 树，改用 --hal prebuilt 可以导入预制产物")
        candidate = Path(raw).expanduser()
        if _usable(candidate, marker):
            _ASKED[(recipe.name, marker)] = candidate
            return candidate
        ui.warn(f"{candidate} 里没有 {marker}，重新输入")


def tree_file(tree: Path, relative: str, scope: str) -> Path:
    path = tree / relative
    if not path.is_file():
        raise RecipeError(f"{scope} 缺失: {path}（相对 AOSP 树 {tree}）")
    return path


def _usable(tree: Path, marker: str) -> bool:
    return (tree / marker).is_dir()
