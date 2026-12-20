# SPDX-License-Identifier: GPL-3.0-or-later
"""仓库布局：单一定义所有目录与文件位置。

根目录解析顺序：显式 --root、环境变量 STRAYLOAF_ROOT、当前工作目录。
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

from .errors import UsageError


@dataclass(frozen=True)
class Layout:
    root: Path

    @classmethod
    def discover(cls, root: str | None = None) -> Layout:
        candidate = Path(root or os.environ.get("STRAYLOAF_ROOT", ".")).expanduser()
        resolved = candidate.resolve()
        if not resolved.is_dir():
            raise UsageError(f"仓库根目录缺失: {resolved}")
        if not (resolved / "recipe").is_dir():
            raise UsageError(f"{resolved} 不像 StrayLoaf 仓库根目录（缺少 recipe/），用 -r 指定")
        return cls(resolved)

    @property
    def ingredient(self) -> Path:
        return self.root / "ingredient"

    @property
    def pantry(self) -> Path:
        return self.root / "pantry"

    @property
    def recipes(self) -> Path:
        return self.root / "recipe"

    @property
    def out(self) -> Path:
        return self.root / "out"

    @property
    def oven(self) -> Path:
        return self.out / "oven"

    @property
    def loaves(self) -> Path:
        return self.out / "loaf"

    @property
    def run(self) -> Path:
        return self.root / "run"

    @property
    def tmp(self) -> Path:
        """中间文件目录，不占 /tmp。"""
        return self.root / ".tmp"

    @property
    def toolchains(self) -> Path:
        """预编译工具链的落点，例如 AOSP 的 clang 包。"""
        return self.root / "toolchains"

    @property
    def cache(self) -> Path:
        """缓存：编译缓存与逐文件摘要缓存，跨阶段、跨配方共用。"""
        return self.root / "cache"

    def recipe_dir(self, device: str, system: str) -> Path:
        return self.recipes / device / system

    def recipe_file(self, device: str, system: str) -> Path:
        return self.recipe_dir(device, system) / "recipe.yaml"

    def ingredient_tree(self, role: str, version: str) -> Path:
        return self.ingredient / role / version

    def local_source(self, declared: str) -> Path:
        """`source: local` 的源码目录：相对路径按仓库根解析。

        local 源码就地读取，不经 ingredient 副本：同一份源码落两处时，配方一侧的改动
        会被 prepare 静默忽略（ingredient 里还是上次 fetch 的旧副本），产物因此沿用旧
        字节。就地读取之后，源码目录本身就是 prepare 的输入指纹。
        """
        path = Path(declared).expanduser()
        return path if path.is_absolute() else self.root / path

    def pantry_dir(self, device: str) -> Path:
        return self.pantry / device
