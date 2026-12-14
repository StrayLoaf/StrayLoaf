# SPDX-License-Identifier: GPL-3.0-or-later
"""bake 阶段：把 mix 产物打包成各片 slice 的 payload。

``format`` 可写 ``@<键>``，运行时从 mix 记录的交互结果中读数。payload 落
``bake/payloads/<slice>/``；声明 ``slots: ab`` 的切片按槽位各产一片。
"""

from __future__ import annotations

import shutil
from pathlib import Path

from gloves import stamp as stamp_mod
from gloves.digest import sha256_file, tree_digest
from gloves.errors import GlovesError, NotAvailable, RecipeError
from gloves.layout import Layout
from gloves.recipe import SLICE_EXTENSIONS, Recipe, slice_names
from gloves.ui import Ui
from oven import crumb as crumb_mod
from oven import ramdisk as ramdisk_mod
from oven import rootfs as rootfs_mod

from . import avb, boot, filesystem, inputs, members, tools
from . import source as source_mod


def run(
    layout: Layout, recipe: Recipe, ui: Ui, reuse: bool = False, jobs: int | None = None
) -> bool:
    tool_versions = tools.snapshot(ui)
    with crumb_mod.stage_run(layout, recipe.name, "bake", tool_versions) as stage:
        mix_crumb = _require_stage(layout, recipe, "mix")
        # 印章先定下来：avb 段的算法与密钥缺省为它，缺密钥时在开工前就报出来
        stamp = stamp_mod.declared(layout, recipe)
        artifacts = _artifacts(layout, recipe, mix_crumb)
        answers = rootfs_mod.saved_answers(layout, recipe)
        reusable = stage.plan(inputs.collect(layout, recipe, mix_crumb, answers, ui))
        if reuse and reusable:
            ui.task(f"bake: 输入与工具链未变化，复用 {stage.dir}")
            return True

        if not recipe.slices:
            raise RecipeError("配方未声明 slices")

        payloads_dir = stage.dir / "payloads"
        if payloads_dir.exists():
            shutil.rmtree(payloads_dir)
        payloads_dir.mkdir(parents=True)

        # ramdisk 放在 bake：它只依赖 mix 的模块产物与配方文本
        extras: dict = {}
        if ramdisk_mod.declared(recipe) is not None:
            extras["ramdisk"] = ramdisk_mod.assemble(layout, recipe, artifacts, stage.dir, ui)

        payloads: list[dict] = []
        built: dict[str, Path] = {}
        for spec in recipe.slices:
            records, extra = _bake_slice(
                layout, recipe, spec, artifacts, answers, stage.dir, ui, built, stamp
            )
            payloads.extend(records)
            for record in records:
                built[record["slice"]] = stage.dir / record["path"]
            if extra:
                extras.update(extra)

        # 每片 payload 已逐条记下 sha256，目录指纹只用于察觉文件增删，保持快速模式
        payload = stage.finish(
            payloads=payloads,
            output={"path": "payloads", "tree": tree_digest(payloads_dir)},
            **extras,
        )
        ui.task(f"bake: 完成，{len(payloads)} 片 payload，用时 {payload['elapsed_s']} 秒")
        return False


def _require_stage(layout: Layout, recipe: Recipe, stage: str) -> dict:
    crumb = crumb_mod.read_crumb(
        crumb_mod.stage_dir(layout, recipe.name, stage) / crumb_mod.CRUMB_NAME
    )
    if not crumb or crumb.get("status") != "ok":
        raise GlovesError(f"{stage} 阶段未完成，先执行 gloves bake {recipe.name} --stage {stage}")
    return crumb


def _artifacts(layout: Layout, recipe: Recipe, mix_crumb: dict) -> dict[str, Path]:
    """把 mix 记录的产物展开成 {落盘名: 绝对位置}，文件与目录一视同仁。"""
    base = crumb_mod.stage_dir(layout, recipe.name, "mix")
    mapping: dict[str, Path] = {}
    for item in mix_crumb.get("artifacts", []):
        path = base / str(item.get("path", ""))
        if not path.exists():
            raise GlovesError(f"mix 产物缺失: {path}")
        mapping[f"{item.get('ingredient')}/{path.name}"] = path
    return mapping


def _bake_slice(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    artifacts: dict[str, Path],
    answers: dict,
    stage_dir: Path,
    ui: Ui,
    built: dict[str, Path],
    stamp: stamp_mod.Stamp | None = None,
) -> tuple[list[dict], dict]:
    declared = str(spec.get("name", ""))
    if not declared:
        raise RecipeError("slice 缺少 name")
    fmt = source_mod.format_of(spec, answers)
    results: list[dict] = []
    extra: dict = {}
    # 声明 slots 的切片按槽位各产一片；两片的输入相同，只有名字与 payload 目录不同
    for name in slice_names(spec):
        payload_dir = stage_dir / "payloads" / name
        payload_dir.mkdir(parents=True, exist_ok=True)
        payload = payload_dir / f"payload.{SLICE_EXTENSIONS[fmt]}"
        ui.task(f"bake: 打包 slice {name}（{fmt}）")

        if fmt == "fit":
            boot.fit(layout, recipe, spec, name, artifacts, stage_dir, payload, ui, built)
        elif fmt == "ext4":
            filesystem.build(layout, recipe, spec, payload, "ext4", ui)
        elif fmt == "f2fs":
            filesystem.build(layout, recipe, spec, payload, "f2fs", ui)
        elif fmt == "vfat":
            filesystem.vfat(layout, recipe, spec, payload, built, ui)
        elif fmt == "image":
            boot.image(layout, recipe, spec, payload, built, ui)
        elif fmt == "super":
            extra["super"] = members.build(layout, recipe, spec, payload, built, stage_dir, ui)
        elif fmt == "android-boot":
            boot.android_boot(layout, recipe, spec, payload, built, stage_dir, ui)
        elif fmt == "edk2":
            boot.edk2(layout, recipe, spec, payload, built, stage_dir, ui)
        elif fmt == "vendor_boot":
            boot.vendor_boot(layout, recipe, spec, payload, built, stage_dir, ui)
        elif fmt == "dtbo":
            boot.dtbo(layout, recipe, spec, payload, built, ui)
        elif fmt == "vbmeta":
            avb.vbmeta(layout, recipe, spec, name, payload, built, ui, stamp)
        else:
            # 新增格式时先补分派，再入 SLICE_EXTENSIONS
            raise NotAvailable(f"slice {name} 的格式 {fmt!r} 还没有打包分支")

        if not payload.is_file() or payload.stat().st_size == 0:
            raise GlovesError(f"slice {name} 的 payload 未生成: {payload}")
        # footer 改变 payload 的字节与尺寸，需在算哈希与字节数之前附加
        footer = (
            avb.footer(layout, recipe, spec, fmt, name, payload, stamp, ui)
            if spec.get("avb")
            else None
        )
        ui.info(f"payloads/{name}/{payload.name}  {payload.stat().st_size} 字节")
        record = {
            "slice": name,
            "format": fmt,
            "path": payload.relative_to(stage_dir).as_posix(),
            "sha256": sha256_file(payload),
            "bytes": payload.stat().st_size,
        }
        if footer is not None:
            record["avb"] = footer
        results.append(record)
    return results, extra
