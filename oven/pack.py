# SPDX-License-Identifier: GPL-3.0-or-later
"""pack 阶段：把 bake 的 payload 组装成 loaf，写 crumb、算 loaf_id、归档。

归档按固定顺序与时间戳写出，同一份 loaf 重复归档得到相同字节。
"""

from __future__ import annotations

import shutil
import subprocess
from datetime import datetime
from pathlib import Path

from gloves import __version__, place
from gloves import stamp as stamp_mod
from gloves.digest import sha256_file, tree_digest
from gloves.errors import CrumbError, GlovesError
from gloves.layout import Layout
from gloves.loaf import CRUMB_NAME, SCHEMA, allocated_bytes, compute_loaf_id, load_loaf, verify_loaf
from gloves.recipe import Recipe
from gloves.ui import Ui

from . import crumb as crumb_mod
from . import prebuilt as prebuilt_mod


def run(
    layout: Layout, recipe: Recipe, ui: Ui, reuse: bool = False, jobs: int | None = None
) -> bool:
    tools = crumb_mod.tools_snapshot()
    with crumb_mod.stage_run(layout, recipe.name, "pack", tools, watch=[layout.loaves]) as stage:
        # 印章在开工前定下来：密钥缺失或权限过宽时一个文件都不写
        stamp = stamp_mod.declared(layout, recipe)
        bake_crumb = crumb_mod.read_crumb(
            crumb_mod.stage_dir(layout, recipe.name, "bake") / crumb_mod.CRUMB_NAME
        )
        if not bake_crumb or bake_crumb.get("status") != "ok":
            raise GlovesError(f"bake 阶段未完成，先执行 gloves bake {recipe.name} --stage bake")
        payloads = bake_crumb.get("payloads") or []
        if not payloads:
            raise GlovesError("bake 阶段未产出 payload")

        inputs = [
            crumb_mod.file_input(recipe.path, label="recipe/recipe.yaml"),
            crumb_mod.epoch_input(),
            {"path": "bake/output", "tree": str(bake_crumb.get("output", {}).get("tree", ""))},
        ]
        if stamp is not None:
            # 印章也是输入：换密钥或换算法都会改变签名与公钥指纹
            inputs.append(crumb_mod.file_input(stamp.key_path, label="stamp/key"))
            if stamp.pkmd_path is not None:
                inputs.append(crumb_mod.file_input(stamp.pkmd_path, label="stamp/pkmd"))
        # payload 逐片记哈希：目录指纹只看尺寸，内容变了而尺寸不变时无法察觉
        inputs += [
            {"path": f"bake/payload/{item['slice']}", "sha256": str(item["sha256"])}
            for item in payloads
        ]
        reusable = stage.plan(inputs)

        loaf_id = compute_loaf_id({str(p["slice"]): str(p["sha256"]) for p in payloads})
        name = f"{recipe.device}-{recipe.system}-{loaf_id}"
        target = layout.loaves / name
        archive = layout.loaves / f"{name}.tar.zst"
        if reuse and reusable and _intact(target, archive):
            ui.task(f"pack: 输入与工具链未变化，复用 {target}")
            return True

        _assemble(layout, recipe, payloads, target, archive, loaf_id, ui, stamp=stamp)
        payload = stage.finish(
            loaf_id=loaf_id,
            output={
                "path": target.relative_to(layout.root).as_posix(),
                "tree": tree_digest(target),
            },
            archive={
                "path": archive.relative_to(layout.root).as_posix(),
                "bytes": archive.stat().st_size,
                "sha256": sha256_file(archive),
            },
        )
        ui.task(f"pack: 完成，{target.name}，用时 {payload['elapsed_s']} 秒")
        return False


def _intact(target: Path, archive: Path) -> bool:
    """复用的成色核对：目录、归档、crumb 与尺寸。

    内容哈希交给 ``gloves verify``：每片 payload 动辄数 GB，``--resume`` 每次重读会把复用
    省下的时间还回去。这里察觉目录被改名、payload 被截断、单片 crumb 与顶层不一致。
    """
    if not target.is_dir() or not archive.is_file():
        return False
    try:
        loaf = load_loaf(target)
        return not verify_loaf(loaf, payloads=False)
    except CrumbError:
        return False


def _assemble(
    layout: Layout,
    recipe: Recipe,
    payloads: list[dict],
    target: Path,
    archive: Path,
    loaf_id: str,
    ui: Ui,
    *,
    stamp: stamp_mod.Stamp | None = None,
) -> None:
    if target.exists():
        shutil.rmtree(target)
    if archive.exists():
        archive.unlink()
    target.mkdir(parents=True)

    built_at = _timestamp()
    sources = _sources(layout, recipe)
    bake_dir = crumb_mod.stage_dir(layout, recipe.name, "bake")
    # 未声明 stamp 时保留无印章的标记，读者一眼看出这份 loaf 没有签名
    summary = stamp.summary(layout.root) if stamp is not None else {"algorithm": "none"}
    written: list[dict] = []

    for item in payloads:
        slice_name = str(item["slice"])
        source = bake_dir / str(item["path"])
        digest = str(item.get("sha256", ""))
        if not digest:
            raise GlovesError(f"bake crumb 未记录 payload 哈希: {slice_name}")
        if not source.is_file():
            raise GlovesError(f"bake payload 缺失: {source}")
        slice_dir = target / slice_name
        slice_dir.mkdir()
        payload = slice_dir / source.name
        # 与 bake 阶段共享数据块：后续盖章改写 loaf 副本时由 reflink 完成写时复制
        place.place_file(source, payload)
        # 逐片哈希已在 bake 阶段算过，复制只可能改变尺寸；这里不重读数 GB 的 payload
        size = payload.stat().st_size
        declared = int(item.get("bytes", -1))
        if declared >= 0 and size != declared:
            raise GlovesError(f"bake payload 复制后尺寸不符: {payload}: {size} != {declared}")
        record = {
            "slice": slice_name,
            "sha256": digest,
            "bytes": size,
            "allocated": allocated_bytes(payload),
        }
        written.append(record)
        slice_crumb = {
            "schema": SCHEMA,
            "loaf_id": loaf_id,
            "recipe": recipe.name,
            "device": recipe.device,
            "system": recipe.system,
            "slice": slice_name,
            "format": item.get("format"),
            "payload": {
                "path": payload.name,
                "bytes": record["bytes"],
                "allocated": record["allocated"],
                "sha256": record["sha256"],
            },
            "built_at": built_at,
            "inputs": sources,
        }
        if stamp is not None:
            stamp_mod.seal(slice_crumb, stamp, summary)
        else:
            slice_crumb["stamp"] = dict(summary)
        crumb_mod.write_crumb(slice_dir / CRUMB_NAME, slice_crumb)
        ui.info(f"{slice_name}/{payload.name}  {record['bytes']} 字节")

    loaf_crumb = {
        "schema": SCHEMA,
        "loaf_id": loaf_id,
        "recipe": recipe.name,
        "device": recipe.device,
        "system": recipe.system,
        "built_at": built_at,
        "payloads": written,
        "inputs": sources,
    }
    if stamp is not None:
        stamp_mod.seal(loaf_crumb, stamp, summary)
    else:
        loaf_crumb["stamp"] = dict(summary)
    crumb_mod.write_crumb(target / CRUMB_NAME, loaf_crumb)
    build_number = _next_build_number(layout, f"{recipe.device}-{recipe.system}")
    (target / ".build-number").write_text(f"{build_number}\n", encoding="utf-8")
    _archive(target, archive)


def _sources(layout: Layout, recipe: Recipe) -> dict:
    """slice crumb 里的来源摘要：原料版本、来源、pantry 条目与 oven 版本。

    ``source`` 与 ``url``/``ref``/``sha256`` 一并记下，拿到 loaf 就能回答「这份内核从哪来」。
    自编单元选 ``prebuilt`` 时条目改用 ``pick`` 与 ``prebuilt`` 描述，并记下预制目录的内容
    指纹；``hal`` 写在顶层。
    """
    active = recipe.active_ingredients()
    ingredient = []
    for name, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict):
            continue
        entry: dict = {"id": name, "version": recipe.ingredient_version(name)}
        for key in ("source", "url", "path", "ref", "base", "sha256", "hash"):
            value = spec.get(key)
            if value:
                entry[key] = str(value)
        if name in active:
            source = layout.ingredient_tree(name, entry["version"])
            commit = crumb_mod.git_head(source) if source.is_dir() else None
            if commit:
                entry["commit"] = commit
        else:
            root = prebuilt_mod.dir(layout, recipe, name)
            entry["pick"] = "prebuilt"
            entry["prebuilt"] = str(spec.get("prebuilt", ""))
            entry["tree"] = tree_digest(root, content=True)
        ingredient.append(entry)

    pantry = []
    for item in recipe.inputs.get("pantry", []) or []:
        object_id = str(item.get("id", ""))
        path = layout.pantry_dir(recipe.device) / object_id
        entry = {"id": object_id}
        if path.is_file():
            entry["sha256"] = sha256_file(path)
        pantry.append(entry)

    summary: dict = {"ingredient": ingredient, "pantry": pantry, "oven": {"version": __version__}}
    if recipe.prebuilt_units():
        summary["hal"] = recipe.hal
    return summary


def _next_build_number(layout: Layout, prefix: str) -> int:
    highest = 0
    if layout.loaves.is_dir():
        for path in layout.loaves.glob(f"{prefix}-*/.build-number"):
            try:
                highest = max(highest, int(path.read_text(encoding="utf-8").strip()))
            except ValueError, OSError:
                continue
    return highest + 1


def _archive(target: Path, archive: Path) -> None:
    """归档 loaf 目录，产物只依赖目录内容。

    ``--sort=name`` 固定条目顺序，``--mtime`` 抹掉时间戳，``--owner``/``--group`` 抹掉属主，
    同一份目录反复归档得到相同字节。``--format=gnu`` 固定格式：sparse 条目依赖这一格式，
    默认格式随发行版配置而变。
    """
    result = subprocess.run(
        [
            "tar",
            "--format=gnu",
            "--sparse",
            "--zstd",
            "--sort=name",
            f"--mtime=@{crumb_mod.source_date_epoch()}",
            "--owner=0",
            "--group=0",
            "--numeric-owner",
            "-cf",
            str(archive),
            "-C",
            str(target.parent),
            target.name,
        ],
        capture_output=True,
        text=True,
        env=crumb_mod.repro_env(),
        check=False,
    )
    if result.returncode != 0:
        raise GlovesError(f"归档失败: {archive}: {result.stderr.strip()}")


def _timestamp() -> str:
    now = datetime.now().astimezone()
    offset = now.strftime("%z")
    return f"{now:%Y-%m-%d %H:%M} {offset[:3]}:{offset[3:]}"
