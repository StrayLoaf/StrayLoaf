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

        # 输出用内容指纹：下游 mix 只凭这一个值判定能否复用，内容改动需能被察觉
        payload = stage.finish(output={"path": "src", "tree": tree_digest(src_root, content=True)})
        ui.task(f"prepare: 完成，{len(applied)} 个补丁，用时 {payload['elapsed_s']} 秒")
        return False


def _collect_inputs(layout: Layout, recipe: Recipe, ui: Ui) -> list[dict]:
    inputs: list[dict] = [crumb_mod.file_input(recipe.path, label="recipe/recipe.yaml")]

    ingredient = recipe.active_ingredients()
    for role, spec in ingredient.items():
        version = recipe.ingredient_version(role)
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

    for item in recipe.inputs.get("pantry", []) or []:
        object_id = str(item.get("id", "?"))
        dest = pantry.destination(layout, recipe, item)
        pantry.verify_hash(dest.path, item, ui)
        if dest.path.is_dir():
            inputs.append(
                crumb_mod.tree_input(dest.path, label=f"pantry/{object_id}", content=True)
            )
        else:
            inputs.append(crumb_mod.file_input(dest.path, label=f"pantry/{object_id}"))

    ui.debug(f"输入指纹 {crumb_mod.inputs_digest(inputs)}，共 {len(inputs)} 项")
    return inputs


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


def _sandboxed_base(recipe: Recipe) -> str | None:
    base = (recipe.data.get("rootfs") or {}).get("base")
    return base if isinstance(base, str) else None


def _materialize(layout: Layout, recipe: Recipe, src_root: Path, ui: Ui) -> dict[str, Path]:
    """把 ingredient 复制到阶段目录，补丁在副本上应用，原树保持原样。

    根文件系统的基础归档里有属主无读权限的文件，那份复制交给沙箱；其余 ingredient 对当前
    用户可读，宿主侧直接复制更快。
    """
    src_root.mkdir(parents=True, exist_ok=True)
    sandboxed = _sandboxed_base(recipe)
    if sandboxed:
        sandbox.preflight(ui)
    sources: dict[str, Path] = {}
    for role in recipe.active_ingredients():
        version = recipe.ingredient_version(role)
        source = layout.ingredient_tree(role, version)
        target = src_root / role / version
        ui.task(f"prepare: 展开 ingredient/{role}/{version}")
        if role == sandboxed:
            sandbox.clone_tree(source, target, ui, label=f"展开 ingredient/{role}/{version}")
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
