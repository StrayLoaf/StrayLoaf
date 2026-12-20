# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves bake：驱动 oven 执行加工段。

本命令只管阶段编排、构建锁与交互项解析。
"""

from __future__ import annotations

from pathlib import Path

import oven
from gloves import meter, placeholders, space, toolchain
from gloves.errors import UsageError
from gloves.layout import Layout
from gloves.lock import build_lock
from gloves.progress import human_size
from gloves.recipe import DEFAULT_PROFILE, load_recipe
from gloves.ui import Ui
from oven import depend
from oven.crumb import CRUMB_NAME, STAGES, read_crumb, stage_dir


def _plan(layout: Layout, recipe, ui: Ui, stages: tuple[str, ...], answers: dict[str, str]) -> None:
    for stage in stages:
        crumb = read_crumb(stage_dir(layout, recipe.name, stage) / CRUMB_NAME)
        if crumb is None:
            ui.task(f"{stage}: 未发现阶段检查点")
        elif crumb.get("status") == "ok":
            ui.task(f"{stage}: 上次成功，输入指纹 {crumb.get('inputs_digest', '?')}")
        else:
            ui.task(f"{stage}: 上次失败，{crumb.get('error', '原因未记录')}")

    items = placeholders.declared(recipe)
    if items:
        ui.step("每机占位值")
        for item in items:
            state = "已给出" if item.key in answers else "缺值，开烤时会询问"
            ui.info(f"{item.key:12} {item.placeholder}  {state}")

    if {"mix", "bake", "pack"} & set(stages):
        dependencies = depend.resolve(layout, recipe)
        if dependencies:
            ui.step("依赖配方")
            for item in dependencies:
                chain = " → ".join(depend.stages(item))
                ui.info(f"{item.name:24} {chain}")

    if recipe.slices:
        ui.step("切片计划")
        for item in recipe.slices:
            name = item.get("name", "?")
            ui.info(f"{name:12} {item.get('format', '?'):12} {item.get('its', '')}")
    elif "bake" in recipe.stages:
        ui.warn("配方未声明 slices")

    ui.step("宿主依赖")
    path = toolchain.resolve(layout, recipe, ui).path()
    lacking = 0
    for tool, found in toolchain.audit(recipe, stages, pinned=answers, path=path):
        if found:
            ui.info(f"{tool.name:22} 就绪")
            continue
        lacking += 1
        ui.info(f"{tool.name:22} 缺失（{tool.package}）")
    if lacking:
        ui.warn(f"{lacking} 项依赖缺失，正式烘烤会在开烤前终止")

    ui.step("磁盘空间")
    plan = space.estimate(layout, recipe, stages, answers)
    for label, value in plan.breakdown():
        ui.info(f"{label:8} {human_size(value)}")
    ui.info(f"{'可用':8} {human_size(plan.available)}")
    if plan.unknown:
        ui.info("未计入估算的切片: " + "、".join(plan.unknown))
    if plan.cache:
        limit = human_size(plan.cache_limit) if plan.cache_limit else "未声明上限"
        ui.info(f"{'缓存':8} {human_size(plan.cache)} / 上限 {limit}")
    if plan.shortfall:
        ui.warn(
            f"磁盘空间不足: 预计写入 {human_size(plan.needed)}，差 {human_size(plan.shortfall)}"
        )


def _answers(pairs: list[str] | None) -> dict[str, str]:
    answers: dict[str, str] = {}
    for pair in pairs or []:
        key, sep, value = pair.partition("=")
        if not sep or not key:
            raise UsageError(f"--answer 需要 key=value 形式，收到 {pair!r}")
        if key in answers:
            raise UsageError(f"--answer 重复给出 {key}")
        answers[key] = value
    return answers


def run(layout: Layout, ui: Ui, args) -> int:
    recipe = load_recipe(layout, args.recipe, hal=args.hal)
    profile = args.profile or DEFAULT_PROFILE
    recipe.profile(profile)
    oven.validate(layout, recipe)
    answers = _answers(args.answer)
    passwords = Path(args.passwords).expanduser() if args.passwords else None
    if args.stage and args.stage not in STAGES:
        raise UsageError(f"未知阶段 {args.stage}，可选：{', '.join(STAGES)}")
    requested = STAGES[: STAGES.index(args.stage) + 1] if args.stage else STAGES
    stages = oven.clip_stages(recipe, requested, ui)

    with build_lock(layout, ui):
        ui.step(f"烘烤 {recipe.name}: {' → '.join(stages)}")
        if recipe.prebuilt_units():
            ui.info(f"构建途径 {recipe.hal}，自编单元 {len(recipe.prebuilt_units())} 个")
        if args.dry_run:
            _plan(layout, recipe, ui, stages, answers)
            ui.task("dry-run: 到此为止")
            return 0
        reports = oven.run(
            layout,
            recipe,
            ui,
            stages,
            reuse=args.resume,
            jobs=args.jobs,
            answers=answers,
            passwords=passwords,
            cache=not args.no_cache,
            profile=profile,
        )
    meter.report(ui, reports)
    return 0
