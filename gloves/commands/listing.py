# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves list：列出已有 loaf。

只读 crumb 与 stat，不重算哈希；SIZE 为标称尺寸，DISK 为实占字节，空洞不占盘。
"""

from __future__ import annotations

from ..errors import CrumbError
from ..layout import Layout
from ..loaf import CRUMB_NAME, load_loaf
from ..progress import human_size
from ..ui import Ui


def run(layout: Layout, ui: Ui, args) -> int:
    if not layout.loaves.is_dir():
        ui.step(f"loaf 目录尚不存在: {layout.loaves}")
        return 0

    candidates = sorted(p for p in layout.loaves.iterdir() if (p / CRUMB_NAME).is_file())
    ui.step(f"扫描 {layout.loaves}: {len(candidates)} 个 loaf")
    if not candidates:
        return 0

    ui.info(f"{'LOAF ID':8}  {'RECIPE':24}  {'SLICES':>6}  {'SIZE':>9}  {'DISK':>9}  BUILT AT")
    for path in candidates:
        try:
            loaf = load_loaf(path)
        except CrumbError as exc:
            ui.warn(f"跳过 {path.name}: {exc}")
            continue
        ui.info(
            f"{loaf.loaf_id:8}  {loaf.recipe:24}  {len(loaf.slices):>6}  "
            f"{human_size(loaf.size):>9}  {human_size(loaf.allocated):>9}  {loaf.built_at}"
        )
    return 0
