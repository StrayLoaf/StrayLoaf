# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves serve：把 loaf 写进设备。哈希核对在加设备锁之前。"""

from __future__ import annotations

from .. import serve as serve_mod
from .. import toolchain
from ..layout import Layout
from ..loaf import find_loaf, verify_loaf
from ..lock import device_lock
from ..progress import human_size
from ..recipe import load_recipe
from ..ui import Ui


def run(layout: Layout, ui: Ui, args) -> int:
    loaf = find_loaf(layout, args.loaf)
    overrides = serve_mod.parse_overrides(args.override)
    recipe = serve_mod.overridden(load_recipe(layout, loaf.recipe), overrides)
    name = serve_mod.select(recipe, args.channel)
    plan = serve_mod.build(
        layout, recipe, loaf, name, init_esp=args.init_esp, replace_files=args.replace
    )

    ui.step(f"下发 {loaf.path.name} → {recipe.name}，通道 {name}")
    for parts, value in overrides:
        ui.info(f"覆写 serve.{'.'.join(parts)} = {value!r}")
    for line in serve_mod.describe(plan):
        ui.info(line)
    ui.info(f"loaf_id {loaf.loaf_id}，{len(loaf.slices)} 片共 {human_size(loaf.size)}")

    if args.dry_run:
        return 0

    issues = verify_loaf(loaf)
    if issues:
        for issue in issues:
            ui.error(issue)
        ui.error("loaf 与 crumb 不一致，未触碰设备")
        return 1

    toolchain.require(toolchain.named(plan.tools), "设备通道")
    with device_lock(layout):
        ui.task("设备锁已持有")
        serve_mod.execute(layout, recipe, plan, ui, args.serial)
    ui.step("下发完成")
    return 0
