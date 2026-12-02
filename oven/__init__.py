# SPDX-License-Identifier: GPL-3.0-or-later
"""oven：加工段各阶段。

每个阶段暴露 ``run(layout, recipe, ui, reuse, jobs)``，返回是否复用上次结果。
"""

from __future__ import annotations

from pathlib import Path

from gloves import placeholders as placeholder_mod
from gloves import recipe as recipe_mod
from gloves import space, toolchain
from gloves.errors import NotAvailable
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui

from . import apk, bake, mix, pack, prebuilt, prepare, ramdisk, rootfs, soong, vendor
from .crumb import STAGES

IMPLEMENTED = {
    "prepare": prepare.run,
    "mix": mix.run,
    "bake": bake.run,
    "pack": pack.run,
}


def validate(layout: Layout, recipe: Recipe) -> None:
    """开烤前的静态校验：只挡能在配方文本上判定的错误。"""
    rootfs.declared(recipe)
    ramdisk.declared(recipe)
    vendor.declared(recipe)
    soong.declared(recipe)
    apk.declared(recipe)
    if recipe.hal == "prebuilt":
        for role in (*soong.declared(recipe), *apk.declared(recipe)):
            prebuilt.dir(layout, recipe, role)
    recipe_mod.validate_stamp(recipe)
    recipe_mod.validate_slices(recipe)
    placeholder_mod.declared(recipe)


def run(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    stages: tuple[str, ...],
    reuse: bool,
    jobs: int | None = None,
    answers: dict[str, str] | None = None,
    passwords: Path | None = None,
    cache: bool = True,
) -> None:
    # 阶段名先查，拼错的名字在核对宿主依赖之前报出
    for stage in stages:
        if stage not in STAGES:
            raise NotAvailable(f"未知阶段 {stage}，可选：{', '.join(STAGES)}")
    # 依赖一次查完，缺件一并列出；工具链目录先定下来，装在 toolchains/ 里的 clang
    # 才能在核对里找到
    chain = toolchain.resolve(layout, recipe, ui)
    toolchain.preflight(recipe, stages, ui, pinned=answers, path=chain.path())
    # 空间在动手之前算清
    space.preflight(layout, recipe, stages, ui, pinned=answers)
    # 每机占位值同样在动手之前问清：带着占位值编译出来的镜像不能用
    values = placeholder_mod.resolve(recipe, answers or {}, ui)
    for stage in stages:
        handler = IMPLEMENTED.get(stage)
        if handler is None:
            raise NotAvailable(f"阶段 {stage} 尚未接入")
        options: dict = {"reuse": reuse, "jobs": jobs}
        if stage == "mix":
            # 交互项只在组装根文件系统时可能被问到，其余阶段不接收答案
            options |= {
                "answers": answers,
                "passwords": passwords,
                "chain": chain,
                "placeholders": values,
                "cache": cache,
            }
        handler(layout, recipe, ui, **options)
