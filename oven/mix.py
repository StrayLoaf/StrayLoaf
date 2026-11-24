# SPDX-License-Identifier: GPL-3.0-or-later
"""mix 阶段：编译器把源码变成产物，并收集成 artifacts。

产物落到 ``mix/artifacts/<种类>/``，编译日志落 ``log/``。
"""

from __future__ import annotations

import gzip
import json
import os
import shutil
from pathlib import Path

from gloves import command, place
from gloves import placeholders as placeholder_mod
from gloves import toolchain as toolchain_mod
from gloves.digest import sha256_bytes, sha256_file, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars, resolve_file
from gloves.ui import Ui

from . import apk as apk_mod
from . import crumb as crumb_mod
from . import kmi as kmi_mod
from . import modules as modules_mod
from . import rootfs as rootfs_mod
from . import soong as soong_mod
from . import vendor as vendor_mod


def run(
    layout: Layout,
    recipe: Recipe,
    ui: Ui,
    reuse: bool = False,
    jobs: int | None = None,
    answers: dict | None = None,
    passwords: Path | None = None,
    chain: toolchain_mod.Toolchain | None = None,
    placeholders: dict[str, str] | None = None,
) -> bool:
    jobs = jobs or os.cpu_count() or 1
    # 工具链先定下来：版本快照按实际装进 PATH 的那一套定，缺件在开工之前报出来
    chain = chain or toolchain_mod.resolve(layout, recipe, ui)
    tools = _tools(recipe, ui, chain)
    with crumb_mod.stage_run(layout, recipe.name, "mix", tools) as stage:
        stage.failure_extra["jobs"] = jobs
        spec = rootfs_mod.declared(recipe)
        saved = rootfs_mod.saved_answers(layout, recipe) if reuse else {}
        resolved = (
            rootfs_mod.resolve_answers(recipe, ui, overrides=answers or {}, saved=saved)
            if spec
            else {}
        )
        values = placeholders or {}
        reusable = stage.plan(
            _collect_inputs(layout, recipe, resolved, values, ui, refresh=not reuse)
        )
        if reuse and reusable:
            ui.task(f"mix: 输入与工具链未变化，复用 {stage.dir}")
            return True

        units = _build_units(recipe)
        if recipe.hal == "prebuilt":
            ui.info("构建途径 prebuilt：自编 HAL 用预制产物，不在 AOSP 树里编译")
        if not units and spec is None and not _has_prebuilt(recipe):
            raise RecipeError("配方未声明任何 build 单元或 rootfs 段")

        for path in (stage.dir / "build", stage.dir / "artifacts", stage.dir / "log"):
            if path.exists():
                shutil.rmtree(path)
            path.mkdir(parents=True)

        artifacts: list[dict] = []
        kmi: dict[str, dict] = {}
        for role, spec_unit in units.items():
            ui.task(f"mix: 编译 ingredient/{role}/{recipe.ingredient_version(role)}（-j{jobs}）")
            found, check = _build_one(
                layout, recipe, role, spec_unit, stage.dir, ui, jobs, chain, values
            )
            artifacts.extend(found)
            if check is not None:
                kmi[role] = check

        rootfs_section = None
        if spec is not None:
            rootfs_section = rootfs_mod.assemble(
                layout,
                recipe,
                ui,
                answers=resolved,
                passwords=passwords,
                jobs=jobs,
            )

        extra: dict = {
            "jobs": jobs,
            "artifacts": artifacts,
            # 内容指纹：bake 只凭这一个值判定能否复用，产物内容改动需能被察觉
            "output": {
                "path": "artifacts",
                "tree": tree_digest(stage.dir / "artifacts", content=True),
            },
        }
        if rootfs_section is not None:
            extra["rootfs"] = rootfs_section
        if values:
            extra["placeholders"] = values
        if kmi:
            extra["kmi"] = kmi
        if vendor_mod.declared(recipe) is not None:
            extra["vendor"] = vendor_mod.assemble(layout, recipe, ui)
        if soong_mod.declared(recipe) or apk_mod.declared(recipe):
            # 溯源记录这一轮用的是哪条途径；输入指纹里另有 prebuilt 目录的内容
            extra["hal"] = recipe.hal
        payload = stage.finish(**extra)
        ui.task(f"mix: 完成，{len(artifacts)} 个产物，用时 {payload['elapsed_s']} 秒")
        return False


def _tools(recipe: Recipe, ui: Ui, chain: toolchain_mod.Toolchain | None = None) -> dict:
    snapshot = crumb_mod.tools_snapshot()
    if rootfs_mod.declared(recipe) is not None:
        snapshot |= crumb_mod.tool_versions(("pacman", "qemu-aarch64-static"), flag="--version")
    # RRO 覆盖包的产物只由资源与签名输入决定，打包工具的版本同样进指纹
    if apk_mod.declared(recipe):
        snapshot |= crumb_mod.tool_versions(apk_mod.TOOLS, flag="version")
    # 编译器版本参与复用判定：换一套工具链后旧对象文件不再复用
    if chain is not None:
        snapshot |= {f"toolchain_{name}": version for name, version in chain.versions.items()}
        ui.debug("工具链 " + "、".join(f"{k}={v}" for k, v in chain.versions.items()))
    cross = str(recipe.inputs.get("toolchain", {}).get("cross", ""))
    if cross:
        compiler = f"{cross}gcc"
        if not shutil.which(compiler):
            raise RecipeError(f"交叉编译器缺失: {compiler}")
        snapshot["cross_gcc"] = crumb_mod.tool_version([compiler, "--version"])
        ui.debug(f"交叉编译器 {compiler}: {snapshot['cross_gcc']}")
    return snapshot


def _collect_inputs(
    layout: Layout,
    recipe: Recipe,
    answers: dict,
    values: dict[str, str],
    ui: Ui,
    *,
    refresh: bool = False,
) -> list[dict]:
    prepare_crumb = crumb_mod.read_crumb(
        crumb_mod.stage_dir(layout, recipe.name, "prepare") / crumb_mod.CRUMB_NAME
    )
    if not prepare_crumb or prepare_crumb.get("status") != "ok":
        raise GlovesError(f"prepare 阶段未完成，先执行 gloves bake {recipe.name} --stage prepare")
    tree = str(prepare_crumb.get("output", {}).get("tree", ""))
    inputs = [
        *_recipe_inputs(layout, recipe, values),
        {"path": "prepare/output", "tree": tree},
    ]
    # 全量烘烤刷新仓库数据库，--resume 沿用缓存，复用判定不联网
    inputs += rootfs_mod.inputs(layout, recipe, answers, ui, refresh=refresh)
    inputs += vendor_mod.inputs(layout, recipe, ui)
    inputs += soong_mod.inputs(layout, recipe, ui)
    inputs += apk_mod.inputs(layout, recipe, ui)
    ui.debug(f"prepare 产物指纹 {tree}")
    return inputs


def _recipe_inputs(layout: Layout, recipe: Recipe, values: dict[str, str]) -> list[dict]:
    """mix 实际消费的配方内容：build 段、工具链声明与 rootfs 段。

    只挑 mix 读到的字段，并把 build 引用到的文件（铺入源码树的配置、Kconfig 片段、
    模块清单）一并计入；整体配方的哈希会让无关修改清掉编译缓存。
    """
    consumed = {
        "hardware": recipe.data.get("hardware") or {},
        "ingredient": recipe.inputs.get("ingredient") or {},
        "toolchain": recipe.inputs.get("toolchain") or {},
        "rootfs": recipe.data.get("rootfs") or {},
        # 每机占位值也进指纹：换一个蓝牙地址就要重打一遍镜像
        "placeholders": values,
    }
    payload = json.dumps(consumed, sort_keys=True, ensure_ascii=False).encode()
    entries: list[dict] = [{"path": "recipe/mix", "sha256": sha256_bytes(payload)}]
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        build = spec.get("build") if isinstance(spec, dict) else None
        if not isinstance(build, dict):
            continue
        for item in build.get("files", []) or []:
            source = _resolve_source(layout, recipe, str(item.get("from", "")))
            entries.append(crumb_mod.file_input(source, label=f"mix/file/{role}/{source.name}"))
        fragments = build.get("fragments", []) or []
        for fragment in [fragments] if isinstance(fragments, str) else fragments:
            source = _resolve_source(layout, recipe, str(fragment))
            entries.append(crumb_mod.file_input(source, label=f"mix/fragment/{role}/{source.name}"))
        modules = build.get("modules")
        if isinstance(modules, dict) and modules.get("list"):
            source = _resolve_source(layout, recipe, str(modules["list"]))
            entries.append(crumb_mod.file_input(source, label=f"mix/modules/{role}"))
    return entries


def _has_prebuilt(recipe: Recipe) -> bool:
    """配方里是否有预制型原料：目录已在 ingredient/ 里，mix 没有可编译的内容。"""
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        if isinstance(spec, dict) and spec.get("source") == "prebuilt":
            return True
    return False


def _build_units(recipe: Recipe) -> dict[str, dict]:
    # 选 prebuilt 时这些单元只在 vendor 根导入，不参与编译
    units = {}
    for name, spec in recipe.active_ingredients().items():
        if isinstance(spec, dict) and isinstance(spec.get("build"), dict):
            units[name] = spec["build"]
    return units


def _build_one(
    layout: Layout,
    recipe: Recipe,
    name: str,
    spec: dict,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
    chain: toolchain_mod.Toolchain,
    values: dict[str, str],
) -> tuple[list[dict], dict | None]:
    prepared = (
        crumb_mod.stage_dir(layout, recipe.name, "prepare")
        / "src"
        / name
        / recipe.ingredient_version(name)
    )
    if not prepared.is_dir():
        raise GlovesError(f"prepare 产物缺失: {prepared}")

    # soong 单元在 AOSP 树里编，不经 make，源码同步与产物归置由 ``oven.soong`` 负责
    if isinstance(spec.get("soong"), dict):
        records = soong_mod.build(
            layout, recipe, name, spec["soong"], prepared, stage_dir, ui, jobs
        )
        return records, None

    # apk 单元只过 aapt2 与 apksigner，源码与产物归置由 ``oven.apk`` 负责
    if isinstance(spec.get("apk"), dict):
        records = apk_mod.build(layout, recipe, name, spec["apk"], prepared, stage_dir, ui, jobs)
        return records, None

    tree = stage_dir / "build" / name
    place.place_tree(prepared, tree)

    for entry in spec.get("files", []) or []:
        source = _resolve_source(layout, recipe, str(entry.get("from", "")))
        target = tree / str(entry.get("to", ""))
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        ui.debug(f"铺设 {source} → {target.relative_to(tree)}")

    # 每机占位值在这里落位：补丁与 files 都已就位，编译之前替换
    replaced = placeholder_mod.apply(tree, recipe, values, ui)
    ui.debug(f"占位值已写进 {replaced} 个文件")

    env = dict(os.environ)
    # 配方声明的工具链目录排在 PATH 前面，内核 Makefile 只看 PATH
    env.update(chain.env())
    for key, value in (spec.get("env", {}) or {}).items():
        env[str(key)] = expand_vars(recipe, str(value), jobs)

    make = str(spec.get("make", "make"))
    log_path = stage_dir / "log" / f"{name}.log"
    defconfig = spec.get("defconfig")
    if defconfig:
        _make(recipe, tree, [str(defconfig)], env, make, log_path, jobs, name, ui)
    fragments = [str(item) for item in spec.get("fragments", []) or []]
    if fragments:
        _merge_fragments(layout, recipe, tree, fragments, env, make, log_path, jobs, name, ui)
    targets = [str(target) for target in spec.get("targets", [])]
    _make(recipe, tree, targets, env, make, log_path, jobs, name, ui)

    check = _check_kmi(recipe, spec, tree, ui)
    artifacts = _collect_artifacts(recipe, name, tree, stage_dir, ui)
    if spec.get("modules"):
        artifacts.append(
            _collect_modules(layout, recipe, name, spec["modules"], tree, stage_dir, ui)
        )
    return artifacts, check


def _merge_fragments(
    layout: Layout,
    recipe: Recipe,
    tree: Path,
    fragments: list[str],
    env: dict[str, str],
    make: str,
    log_path: Path,
    jobs: int,
    name: str,
    ui: Ui,
) -> None:
    """把板级 Kconfig 片段叠到 defconfig 之上，再按依赖关系补齐其余符号。

    合并交给内核树自带的 ``scripts/kconfig/merge_config.sh``，它按 Kconfig 规则处理重复项
    与冲突。
    """
    merge = tree / "scripts" / "kconfig" / "merge_config.sh"
    if not merge.is_file():
        raise RecipeError(f"内核树里缺少 {merge.relative_to(tree)}，build.fragments 无从合并")
    for text in fragments:
        fragment = _resolve_source(layout, recipe, text)
        ui.debug(f"合并片段 {fragment.name}")
        command.run(
            ["bash", str(merge), "-m", "-O", str(tree), str(tree / ".config"), str(fragment)],
            cwd=tree,
            env=env,
            log_path=log_path,
            ui=ui,
            failure=f"合并片段失败: {fragment.name}",
        )
    # 片段只写需要改动的项，新增符号的值与依赖关系交给 olddefconfig 补齐
    _make(recipe, tree, ["olddefconfig"], env, make, log_path, jobs, name, ui)


def _check_kmi(recipe: Recipe, spec: dict, tree: Path, ui: Ui) -> dict | None:
    lists = [str(item) for item in spec.get("kmi", []) or []]
    if not lists:
        return None
    result = kmi_mod.check(tree, lists)
    ui.info(f"KMI 核对通过：{len(lists)} 份符号表，导出 {result['exported']} 个符号")
    return result


def _collect_modules(
    layout: Layout,
    recipe: Recipe,
    name: str,
    spec: dict,
    tree: Path,
    stage_dir: Path,
    ui: Ui,
) -> dict:
    declared = str(spec.get("list") or "")
    if not declared:
        raise RecipeError(f"ingredient/{name} 的 build.modules 缺少 list 字段")
    list_path = _resolve_source(layout, recipe, declared)
    names = modules_mod.read_names(list_path)
    if not names:
        raise RecipeError(f"模块清单为空: {list_path}")
    target = stage_dir / "artifacts" / name / "modules"
    if target.exists():
        shutil.rmtree(target)
    target.mkdir(parents=True)
    stats = modules_mod.collect(tree, target, names, ui)
    return {
        "ingredient": name,
        "path": target.relative_to(stage_dir).as_posix(),
        "tree": tree_digest(target, content=True),
        **stats,
    }


def _resolve_source(layout: Layout, recipe: Recipe, relative: str) -> Path:
    """files、fragments、模块清单的来源：先按配方目录，再按 pantry/<设备>/。"""
    return resolve_file(layout, recipe, relative)


def _make(
    recipe: Recipe,
    tree: Path,
    targets: list[str],
    env: dict[str, str],
    make: str,
    log_path: Path,
    jobs: int,
    name: str,
    ui: Ui,
) -> None:
    argv = [make, *targets]
    # 配置类目标（*config）无并行意义，其余目标追加 -j
    if not any(target.endswith("config") for target in targets):
        argv.append(f"-j{jobs}")
    command.run(
        argv,
        cwd=tree,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"编译失败: {name} {' '.join(targets)}",
    )


def _collect_artifacts(
    recipe: Recipe, name: str, tree: Path, stage_dir: Path, ui: Ui
) -> list[dict]:
    spec = recipe.inputs["ingredient"][name].get("build", {})
    outputs = spec.get("outputs", []) or []
    if not outputs:
        raise RecipeError(f"ingredient/{name} 的 build 未声明 outputs")
    artifacts = []
    target_dir = stage_dir / "artifacts" / name
    target_dir.mkdir(parents=True, exist_ok=True)
    for entry in outputs:
        source = tree / str(entry.get("from", ""))
        destination = target_dir / str(entry.get("to") or source.name)
        if source.is_dir():
            # 目录产物按整目录复制：GKI 的 modules/ 一类由它进 artifacts
            place.place_tree(source, destination)
            record = {
                "ingredient": name,
                "path": destination.relative_to(stage_dir).as_posix(),
                "tree": tree_digest(destination, content=True),
            }
        else:
            if not source.is_file():
                raise GlovesError(f"产物缺失: {source}")
            if entry.get("gzip"):
                destination.write_bytes(
                    gzip.compress(source.read_bytes(), compresslevel=9, mtime=0)
                )
            else:
                # reflink 复制保留权限位，产物不再被改动，后续阶段直接共享数据块
                place.place_file(source, destination)
            record = {
                "ingredient": name,
                "path": destination.relative_to(stage_dir).as_posix(),
                "sha256": sha256_file(destination),
                "bytes": destination.stat().st_size,
            }
        artifacts.append(record)
        ui.info(f"{destination.relative_to(stage_dir)}  {destination.stat().st_size} 字节")
    return artifacts
