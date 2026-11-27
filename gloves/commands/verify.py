# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves verify：重算 payload 哈希并与 crumb 对照，声明 ``stamp`` 段的连同印章一起核对。"""

from __future__ import annotations

from .. import stamp as stamp_mod
from ..layout import Layout
from ..loaf import CRUMB_NAME, find_loaf, read_crumb, verify_loaf
from ..progress import human_size
from ..ui import Ui


def run(layout: Layout, ui: Ui, args) -> int:
    loaf = find_loaf(layout, args.loaf)
    ui.task(f"校验 {loaf.path.name}（{len(loaf.slices)} 片）")
    for entry in loaf.slices:
        ui.debug(
            f"slice {entry.name}: {entry.payload.name} {entry.size} 字节"
            f"（实占 {human_size(entry.allocated)}）"
        )

    issues = verify_loaf(loaf)
    issues += _stamps(layout, loaf)
    if issues:
        for issue in issues:
            ui.error(issue)
        return 1
    ui.info(
        f"loaf_id {loaf.loaf_id}，{len(loaf.slices)} 片共 {human_size(loaf.size)}"
        f"（实占 {human_size(loaf.allocated)}）与 crumb 一致"
    )
    return 0


def _stamps(layout: Layout, loaf) -> list[str]:
    issues = [f"loaf: {issue}" for issue in stamp_mod.verify_crumb(loaf.crumb, layout.root)]
    for entry in loaf.slices:
        path = entry.payload.parent / CRUMB_NAME
        crumb = read_crumb(path)
        issues += [
            f"slice {entry.name}: {issue}" for issue in stamp_mod.verify_crumb(crumb, layout.root)
        ]
    return issues
