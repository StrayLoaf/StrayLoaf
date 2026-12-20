# SPDX-License-Identifier: GPL-3.0-or-later
"""依赖配方编排：按跨配方产物引用先执行被依赖的配方。

``depends`` 里只有被 ``@artifacts:<配方>@`` 引用的配方参与自动烘烤，esp 表一类的文本依赖
保持只读。引用按声明顺序深度优先展开，环与未声明的引用在展开时终止；声明了 slices 的
依赖配方执行四个阶段，未声明 slices 的基座配方止于 mix。
"""

from __future__ import annotations

from collections.abc import Iterator

from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import RECIPE_STAGES, Recipe, load_recipe

from . import crumb as crumb_mod

DEPENDENCY_STAGES = RECIPE_STAGES[:2]
SLICE_DEPENDENCY_STAGES = RECIPE_STAGES


def artifact_dependencies(recipe: Recipe) -> tuple[str, ...]:
    """配方文本里经 ``@artifacts:<配方>@`` 引用的依赖，按 ``depends`` 声明顺序。"""
    referenced: set[str] = set()
    for text in _strings(recipe.data):
        referenced.update(match.group(1) for match in crumb_mod.EXTERNAL_ARTIFACTS.finditer(text))
    if not referenced:
        return ()
    missing = sorted(referenced - set(recipe.depends))
    if missing:
        name = missing[0]
        raise RecipeError(
            f"跨配方产物 {name} 未写进 depends（当前为 {'、'.join(recipe.depends) or '空'}）"
        )
    return tuple(name for name in recipe.depends if name in referenced)


def stages(recipe: Recipe) -> tuple[str, ...]:
    """依赖配方执行的阶段：显式声明优先，未声明时无 slices 的配方只到 mix。"""
    if "stages" in recipe.data:
        return recipe.stages
    return SLICE_DEPENDENCY_STAGES if recipe.slices else DEPENDENCY_STAGES


def resolve(layout: Layout, recipe: Recipe) -> list[Recipe]:
    """需要先执行的依赖配方，按依赖优先的拓扑顺序返回。"""
    ordered: list[Recipe] = []
    seen: set[str] = set()
    active: list[str] = []

    def visit(current: Recipe) -> None:
        active.append(current.name)
        for name in artifact_dependencies(current):
            if name in active:
                raise RecipeError(f"依赖形成环: {' → '.join([*active, name])}")
            if name in seen:
                continue
            seen.add(name)
            dependency = load_recipe(layout, name, hal=current.hal)
            visit(dependency)
            ordered.append(dependency)
        active.pop()

    visit(recipe)
    return ordered


def _strings(value: object) -> Iterator[str]:
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for item in value.values():
            yield from _strings(item)
    elif isinstance(value, list):
        for item in value:
            yield from _strings(item)
