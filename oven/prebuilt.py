# SPDX-License-Identifier: GPL-3.0-or-later
"""预制产物的定位：``--hal prebuilt`` 时自编单元直接用现成目录。"""

from __future__ import annotations

from pathlib import Path

from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe


def require(recipe: Recipe, role: str, backend: str) -> str:
    """读取单元的预制来源串；未声明时终止。"""
    value = recipe.prebuilt_units().get(role)
    if not value:
        raise RecipeError(
            f"ingredient/{role} 声明了 build.{backend}，须同时用 prebuilt 给出预制产物的来源"
        )
    return value


def source(recipe: Recipe, role: str) -> str:
    value = recipe.prebuilt_units().get(role)
    if not value:
        raise RecipeError(f"ingredient/{role} 没有声明 prebuilt")
    return value


def dir(layout: Layout, recipe: Recipe, role: str) -> Path:
    """预制产物目录，写成 vendor 根时与 ``@artifacts/<角色>`` 同形。"""
    value = source(recipe, role)
    if value.startswith("pantry:"):
        path = layout.pantry_dir(recipe.device) / value[len("pantry:") :]
    elif value.startswith("ingredient:"):
        rest = value[len("ingredient:") :]
        target, _, member = rest.partition("/")
        path = layout.ingredient_tree(target, recipe.ingredient_version(target))
        if member:
            path = path / member
    else:
        path = Path(value).expanduser()
        if not path.is_absolute():
            path = layout.root / path
    if not path.is_dir():
        raise RecipeError(f"ingredient/{role} 的 prebuilt 目录缺失: {path}")
    return path
