# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves taste：按配方检查项在设备上执行验收。单项失败不打断后续检查。"""

from __future__ import annotations

from .. import taste as taste_mod
from .. import toolchain
from ..layout import Layout
from ..loaf import find_loaf
from ..lock import device_lock
from ..recipe import load_recipe
from ..ui import Ui


def run(layout: Layout, ui: Ui, args) -> int:
    loaf = find_loaf(layout, args.loaf)
    recipe = load_recipe(layout, loaf.recipe)
    plan = taste_mod.build(recipe, args.check)

    ui.step(f"试吃 {loaf.path.name}: {len(plan.checks)} 项检查，通道 {plan.transport}")
    for check in plan.checks:
        ui.info(f"{check['name']:24} {check['run']}")
    if args.dry_run:
        return 0

    toolchain.require(toolchain.named(plan.tools), "设备通道")
    with device_lock(layout):
        ui.task("设备锁已持有")
        transport = taste_mod.connect(recipe, plan, ui, args.serial)
        failed = taste_mod.execute(plan, transport, ui)

    passed = len(plan.checks) - failed
    if failed:
        ui.step(f"通过 {passed} 项，失败 {failed} 项")
        return 1
    ui.step(f"全部 {passed} 项通过")
    return 0
