# SPDX-License-Identifier: GPL-3.0-or-later
"""oven：加工段各阶段。

每个阶段暴露 ``run(layout, recipe, ui, reuse, jobs)``，返回是否复用上次结果。
``oven.run`` 依次执行阶段，把每个阶段的度量记录交给命令层汇总。
"""

from __future__ import annotations

from pathlib import Path

from gloves import esp as esp_mod
from gloves import placeholders as placeholder_mod
from gloves import recipe as recipe_mod
from gloves import signing as signing_mod
from gloves import space, toolchain
from gloves.errors import NotAvailable
from gloves.layout import Layout
from gloves.recipe import DEFAULT_PROFILE, Recipe
from gloves.ui import Ui

from . import apk, bake, depend, mix, pack, prebuilt, prepare, ramdisk, rootfs, soong, vendor
from . import crumb as crumb_mod
from .crumb import STAGES

IMPLEMENTED = {
    "prepare": prepare.run,
    "mix": mix.run,
    "bake": bake.run,
    "pack": pack.run,
}


def clip_stages(recipe: Recipe, stages: tuple[str, ...], ui: Ui) -> tuple[str, ...]:
    """按配方声明的阶段范围截断请求，超出部分给出警告后跳过。"""
    selected, skipped = recipe.clip_stages(stages)
    if skipped:
        ui.warn(f"配方阶段声明止于 {recipe.stages[-1]}，跳过 {'、'.join(skipped)}")
    return selected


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
    esp_mod.validate(layout, recipe)
    placeholder_mod.declared(recipe)
    declarations = signing_mod.recipe_declarations(recipe.inputs.get("ingredient") or {})
    signing_mod.resolve_recipe(layout, recipe.device, declarations)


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
    profile: str = DEFAULT_PROFILE,
) -> list[dict]:
    """依次执行阶段，返回每个阶段的度量记录供命令层汇总。"""
    for stage in stages:
        if stage not in STAGES:
            raise NotAvailable(f"未知阶段 {stage}，可选：{', '.join(STAGES)}")
    stages = clip_stages(recipe, stages, ui)
    return _execute(
        layout,
        recipe,
        ui,
        stages,
        reuse=reuse,
        jobs=jobs,
        answers=answers,
        passwords=passwords,
        cache=cache,
        profile=profile,
        completed=set(),
    )


def _execute(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    stages: tuple[str, ...],
    *,
    reuse: bool,
    jobs: int | None,
    answers: dict[str, str] | None,
    passwords: Path | None,
    cache: bool,
    profile: str,
    completed: set[str],
) -> list[dict]:
    chain = toolchain.resolve(layout, recipe, ui)
    toolchain.preflight(recipe, stages, ui, pinned=answers, path=chain.path())
    space.preflight(layout, recipe, stages, ui, pinned=answers)
    values = placeholder_mod.resolve(recipe, answers or {}, ui)
    if {"mix", "bake", "pack"} & set(stages):
        for dependency in depend.resolve(layout, recipe):
            if dependency.name in completed:
                continue
            _dependency(
                layout,
                dependency,
                ui,
                jobs=jobs,
                answers=answers,
                passwords=passwords,
                cache=cache,
                profile=profile,
                completed=completed,
            )
    stages_run: list[dict] = []
    for stage in stages:
        handler = IMPLEMENTED.get(stage)
        if handler is None:
            raise NotAvailable(f"阶段 {stage} 尚未接入")
        options: dict = {"reuse": reuse, "jobs": jobs}
        if stage == "mix":
            options |= {
                "answers": answers,
                "passwords": passwords,
                "chain": chain,
                "placeholders": values,
                "cache": cache,
                "profile": profile,
            }
        reused = bool(handler(layout, recipe, ui, **options))
        crumb = (
            crumb_mod.read_crumb(
                crumb_mod.stage_dir(layout, recipe.name, stage) / crumb_mod.CRUMB_NAME
            )
            or {}
        )
        stages_run.append(
            {
                "stage": stage,
                "reused": reused,
                "elapsed_s": crumb.get("elapsed_s"),
                "metrics": crumb.get("metrics") or {},
                "profile": crumb.get("profile") or {},
                "dir": str(crumb_mod.stage_dir(layout, recipe.name, stage)),
            }
        )
    return stages_run


def _dependency(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    *,
    jobs: int | None,
    answers: dict[str, str] | None,
    passwords: Path | None,
    cache: bool,
    profile: str,
    completed: set[str],
) -> None:
    """执行一条依赖配方：profile、答案与途径沿用父配方，阶段一律按 crumb 复用。"""
    recipe.profile(profile)
    validate(layout, recipe)
    selected = depend.stages(recipe)
    ui.step(f"依赖 {recipe.name}: {' → '.join(selected)}")
    _execute(
        layout,
        recipe,
        ui,
        selected,
        reuse=True,
        jobs=jobs,
        answers=answers,
        passwords=passwords,
        cache=cache,
        profile=profile,
        completed=completed,
    )
    completed.add(recipe.name)
