# SPDX-License-Identifier: GPL-3.0-or-later
"""super 切片：按 ``lp.derive`` 推算成员尺寸，再交给 ``lpmake`` 拼成一块。

声明 ``erase_footer`` 的成员先复制一份再去掉尾部。
"""

from __future__ import annotations

import subprocess
from pathlib import Path

from gloves import place
from gloves.digest import sha256_file
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui
from oven import crumb as crumb_mod
from oven import lp

from . import source as source_mod


def build(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    payload: Path,
    built: dict[str, Path],
    stage_dir: Path,
    ui: Ui,
) -> dict:
    entries: list[dict] = []
    images: dict[str, Path] = {}
    records: list[dict] = []
    for member in spec.get("members") or []:
        partition = str(member.get("partition"))
        source = member_source(layout, recipe, spec, member, built)
        if member.get("erase_footer"):
            source = strip_footer(source, stage_dir / "super" / f"{partition}.img", partition)
        entries.append(
            {
                "partition": partition,
                "group": member.get("group"),
                "image_bytes": source.stat().st_size,
                "margin": member.get("margin"),
                "size": member.get("size"),
                "readonly": member.get("readonly", True),
            }
        )
        images[partition] = source

    layout_info = lp.derive(entries, margin=spec.get("margin"), size=spec.get("size"))
    limit = (recipe.hardware.get("partitions") or {}).get("super")
    if limit is not None:
        lp.check_capacity(layout_info, limit, recipe.name)

    argv = [
        "lpmake",
        "--metadata-size",
        str(lp.METADATA_SLOT),
        "--metadata-slots",
        "2",
        "--super-name",
        "super",
        "--device",
        f"super:{layout_info.size}",
    ]
    for group, size in layout_info.groups.items():
        argv += ["--group", f"{group}:{size}"]
    for member in layout_info.members:
        # lpmake 只接受 readonly 与 none 两种属性：none 对应可写的 dm 设备，
        # 开发期间用它在设备上 remount rw 推送文件
        attributes = "readonly" if member.readonly else "none"
        argv += ["--partition", f"{member.partition}:{attributes}:{member.size}:{member.group}"]
    for member in layout_info.members:
        argv += ["--image", f"{member.partition}={images[member.partition]}"]
    argv += ["--output", str(payload)]
    if payload.exists():
        payload.unlink()
    result = subprocess.run(
        argv, capture_output=True, text=True, env=crumb_mod.repro_env(), check=False
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"lpmake 失败: {spec.get('name')}: {detail}")

    for member in layout_info.members:
        source = images[member.partition]
        records.append(member.record(str(source), sha256_file(source)))
        ui.debug(
            f"super 成员 {member.partition}: {member.image_bytes} → {member.size} 字节"
            f"（余量 {member.margin}）"
        )
    ui.info(f"super: {len(layout_info.members)} 个成员，总长 {layout_info.size} 字节")
    return {
        "size": layout_info.size,
        "groups": layout_info.groups,
        "metadata": layout_info.metadata,
        "members": records,
    }


def member_source(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    member: dict,
    built: dict[str, Path],
) -> Path:
    """super 成员的来源：按槽位对称解析 ``@slice:``。"""
    partition = str(member.get("partition"))
    declared = str(member.get("source", ""))
    if declared.startswith("@slice:"):
        target = declared[len("@slice:") :]
        if target in built:
            return built[target]
        # 成员名自带槽位后缀时，按后缀用对应的展开口，vbmeta 的 chain 也是这条规则
        slot = partition[-2:]
        candidate = f"{target}{slot}" if slot in ("_a", "_b") else ""
        if candidate and candidate in built:
            return built[candidate]
        raise RecipeError(
            f"slice {spec.get('name')} 的成员 {partition} 引用的切片尚未产出: {declared}"
        )
    return source_mod.source_path(layout, recipe, member, built=built)


def strip_footer(source: Path, target: Path, partition: str) -> Path:
    target.parent.mkdir(parents=True, exist_ok=True)
    place.place_file(source, target)
    result = subprocess.run(
        ["avbtool", "erase_footer", "--image", str(target)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"avbtool erase_footer 失败: {partition}: {detail}")
    return target
