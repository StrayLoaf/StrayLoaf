# SPDX-License-Identifier: GPL-3.0-or-later
"""prepare 阶段：校验原料、展开源码、叠加补丁、生成配置。"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

from gloves import pantry, place, sandbox
from gloves.digest import sha256_file, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui

from . import crumb as crumb_mod


def run(
    layout: Layout, recipe: Recipe, ui: Ui, reuse: bool = False, jobs: int | None = None
) -> bool:
    tools = crumb_mod.tools_snapshot()
    with crumb_mod.stage_run(layout, recipe.name, "prepare", tools) as stage:
        reusable = stage.plan(_collect_inputs(layout, recipe, ui))
        if reuse and reusable:
            ui.task(f"prepare: 输入与工具链未变化，复用 {stage.dir}")
            return True

        src_root = stage.dir / "src"
        if src_root.exists():
            ui.debug(f"清理旧产物 {src_root}")
            if _sandboxed_base(recipe):
                # 基础归档里有属主无读权限的文件，宿主身份无法删除，交给沙箱
                sandbox.run(
                    ["rm", "-rf", str(src_root)], mounts=False, ui=ui, label="清理 prepare/src"
                )
            else:
                shutil.rmtree(src_root)
        sources = _materialize(layout, recipe, src_root, ui)
        applied = _apply_patches(recipe, sources, stage.dir, ui)
        _write_applied(stage.dir / "patches.applied", applied)

        # 输出按原料分别记内容指纹：单元是否重编只看它自己的源码，改一个 HAL 不牵动内核
        units = {
            role: tree_digest(src_root / role / recipe.ingredient_version(role), content=True)
            for role in recipe.active_ingredients()
        }
        payload = stage.finish(output={"path": "src", "units": units})
        ui.task(f"prepare: 完成，{len(applied)} 个补丁，用时 {payload['elapsed_s']} 秒")
        return False


def _collect_inputs(layout: Layout, recipe: Recipe, ui: Ui) -> list[dict]:
    inputs: list[dict] = [crumb_mod.file_input(recipe.path, label="recipe/recipe.yaml")]

    ingredient = recipe.active_ingredients()
    for role, spec in ingredient.items():
        version = recipe.ingredient_version(role)
        if _is_local(spec):
            source = _local_source(layout, role, spec)
            # local 源码就地读，没有 ingredient 副本可依赖，目录内容就是输入本身
            inputs.append(crumb_mod.tree_input(source, label=f"local/{role}", content=True))
        else:
            source = layout.ingredient_tree(role, version)
            if not source.is_dir():
                raise RecipeError(f"原料缺失: {source}，先执行 gloves fetch {recipe.name}")
            entry = crumb_mod.tree_input(source, label=f"ingredient/{role}/{version}")
            head = crumb_mod.git_head(source)
            if head:
                entry["commit"] = head
            inputs.append(entry)

        for patch in _patch_files(recipe, spec):
            inputs.append(crumb_mod.file_input(patch, label=f"patch/{patch.name}"))

    entries = pantry.entry_destinations(layout, recipe)
    for item in recipe.inputs.get("pantry", []) or []:
        object_id = str(item.get("id", "?"))
        dest = pantry.destination(layout, recipe, item)
        pantry.verify_hash(dest.path, item, ui)
        _check_fingerprint(layout, recipe, item, entries)
        if dest.path.is_dir():
            inputs.append(
                crumb_mod.tree_input(dest.path, label=f"pantry/{object_id}", content=True)
            )
        else:
            inputs.append(crumb_mod.file_input(dest.path, label=f"pantry/{object_id}"))

    ui.debug(f"输入指纹 {crumb_mod.inputs_digest(inputs)}，共 {len(inputs)} 项")
    return inputs


def _check_fingerprint(
    layout: Layout, recipe: Recipe, item: dict, entries: dict[str, Path]
) -> None:
    """pantry 条目引用的内容变了就停下，让调用方先执行 ``fetch``。

    指纹由 ``fetch`` 记在 ``pantry/<设备>/.state/``。``op: command`` 的产物由脚本现生成，
    改过引用文件（脚本本身，或它读的配方内文件）而不重新生成时，产物内容照旧，准备阶段
    按旧内容记输入，复用判定看不出差别，镜像里就留下了旧策略。缺记录同样意味着盘上产物
    对应不上任何一轮输入。两种情形都在开烤之前终止。
    """
    object_id = str(item.get("id", "?"))
    others = {key: value for key, value in entries.items() if key != object_id}
    state = pantry.step_fingerprint(layout, recipe, item, others)
    recorded = pantry.read_state(layout, recipe, object_id)
    if recorded is None:
        raise RecipeError(f"pantry/{object_id} 尚无步骤指纹记录，先执行 gloves fetch {recipe.name}")
    if recorded.get("fingerprint") != state["fingerprint"]:
        raise RecipeError(f"pantry/{object_id} 的引用输入已变，先执行 gloves fetch {recipe.name}")


def _patch_files(recipe: Recipe, spec: object) -> list[Path]:
    patterns = spec.get("patches", []) if isinstance(spec, dict) else []
    if isinstance(patterns, str):
        patterns = [patterns]
    patches: list[Path] = []
    for pattern in patterns:
        matches = sorted(recipe.path.parent.glob(pattern))
        if not matches:
            raise RecipeError(f"补丁模式无匹配: {pattern}（相对 {recipe.path.parent}）")
        for match in matches:
            if match.is_dir():
                patches.extend(sorted(match.glob("*.patch")))
            else:
                patches.append(match)
    return patches


def _is_local(spec: object) -> bool:
    return isinstance(spec, dict) and spec.get("source") == "local"


def _local_source(layout: Layout, role: str, spec: dict) -> Path:
    """local 来源的源码目录，缺 path 或目录不存在时就地终止。"""
    declared = spec.get("path")
    if not isinstance(declared, str) or not declared:
        raise RecipeError(f"ingredient/{role} 的 local 来源缺少 path")
    source = layout.local_source(declared)
    if not source.is_dir():
        raise RecipeError(f"ingredient/{role} 的 local 源码缺失: {source}")
    return source


def _sandboxed_base(recipe: Recipe) -> str | None:
    base = (recipe.data.get("rootfs") or {}).get("base")
    return base if isinstance(base, str) else None


def _materialize(layout: Layout, recipe: Recipe, src_root: Path, ui: Ui) -> dict[str, Path]:
    """把原料复制到阶段目录，补丁在副本上应用，原树保持原样。

    local 源码从配方目录读，其余原料从 ``ingredient/`` 读；后者是 fetch 备好的副本，
    前者本来就在仓库里，不再多存一份。根文件系统的基础归档里有属主无读权限的文件，
    那份复制交给沙箱；其余原料对当前用户可读，宿主侧直接复制更快。
    """
    src_root.mkdir(parents=True, exist_ok=True)
    sandboxed = _sandboxed_base(recipe)
    if sandboxed:
        sandbox.preflight(ui)
    sources: dict[str, Path] = {}
    for role, spec in recipe.active_ingredients().items():
        version = recipe.ingredient_version(role)
        if _is_local(spec):
            source = _local_source(layout, role, spec)
            label = f"local/{role}"
        else:
            source = layout.ingredient_tree(role, version)
            label = f"ingredient/{role}/{version}"
        target = src_root / role / version
        ui.task(f"prepare: 展开 {label}")
        if role == sandboxed:
            sandbox.clone_tree(source, target, ui, label=f"展开 {label}")
        else:
            place.place_tree(source, target)
        sources[role] = target
    return sources


def _apply_patches(
    recipe: Recipe, sources: dict[str, Path], stage_dir: Path, ui: Ui
) -> list[tuple[str, str]]:
    applied: list[tuple[str, str]] = []
    ingredient = recipe.active_ingredients()
    for name, spec in ingredient.items():
        tree = sources.get(name)
        if tree is None:
            continue
        for patch in _patch_files(recipe, spec):
            ui.task(f"prepare: 应用补丁 {patch.name} → ingredient/{name}")
            result = subprocess.run(
                ["git", "apply", "-p1", "--whitespace=nowarn", str(patch)],
                cwd=tree,
                capture_output=True,
                text=True,
                check=False,
            )
            if result.returncode != 0:
                raise GlovesError(
                    f"补丁应用失败: {patch.name}: {(result.stderr or result.stdout).strip()}"
                )
            applied.append((sha256_file(patch), f"ingredient/{name}/{patch.name}"))
    return applied


def _write_applied(path: Path, applied: list[tuple[str, str]]) -> None:
    lines = [f"{digest}  {name}" for digest, name in applied]
    path.write_text("\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")
