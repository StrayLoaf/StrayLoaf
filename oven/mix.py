# SPDX-License-Identifier: GPL-3.0-or-later
"""mix 阶段：编译器把源码变成产物，并收集成 artifacts。

产物落到 ``mix/artifacts/<种类>/``，编译日志落 ``log/``。
"""

from __future__ import annotations

import gzip
import json
import os
import shutil
import time
from pathlib import Path

from gloves import command, place
from gloves import placeholders as placeholder_mod
from gloves import signing as signing_mod
from gloves import toolchain as toolchain_mod
from gloves.digest import sha256_bytes, sha256_file, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.progress import human_duration
from gloves.recipe import DEFAULT_PROFILE, Recipe, expand_vars, resolve_file, resolve_repo_file
from gloves.ui import Ui

from . import apk as apk_mod
from . import crumb as crumb_mod
from . import dkms as dkms_mod
from . import kbuild as kbuild_mod
from . import kmi as kmi_mod
from . import material as material_mod
from . import modules as modules_mod
from . import rootfs as rootfs_mod
from . import soong as soong_mod
from . import vendor as vendor_mod

UNITS_CRUMB = "units.json"
CCACHE_NAMES = ("cc", "c++", "gcc", "g++", "clang", "clang++")
CCACHE_CONFIG = """\
# StrayLoaf 生成的编译缓存默认值，按 ccache 的配置项改写即可
max_size = 20G
compression = true
"""
CCACHE_HITS = ("direct_cache_hit", "preprocessed_cache_hit")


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
    cache: bool = True,
    profile: str = DEFAULT_PROFILE,
) -> bool:
    jobs = jobs or os.cpu_count() or 1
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
        recipe.profile(profile)
        reusable = stage.plan(
            _collect_inputs(
                layout, recipe, resolved, values, ui, refresh=not reuse, profile=profile
            )
        )
        if reuse and reusable:
            ui.task(f"mix: 输入与工具链未变化，复用 {stage.dir}")
            return True

        units = _build_units(recipe)
        dkms_mod.declared(recipe)
        kbuild_blocks = kbuild_mod.declared(recipe)
        if recipe.hal == "prebuilt":
            ui.info("构建途径 prebuilt：自编 HAL 用预制产物，不在 AOSP 树里编译")
        if (
            not units
            and spec is None
            and not _has_prebuilt(recipe)
            and vendor_mod.declared(recipe) is None
        ):
            raise RecipeError("配方未声明任何 build 单元或 rootfs 段")

        for path in (stage.dir / "build", stage.dir / "artifacts", stage.dir / "log"):
            path.mkdir(parents=True, exist_ok=True)

        artifacts: list[dict] = []
        kmi: dict[str, dict] = {}
        prepare_units = _prepare_units(layout, recipe)
        done = _read_units(stage.dir) if reuse else {}
        cached = sorted(role for role, spec in units.items() if spec.get("cache"))
        before_stats = _ccache_stats(layout) if cache and cached else {}
        soong_units = {
            name: unit["soong"]
            for name, unit in units.items()
            if isinstance(unit.get("soong"), dict)
        }
        built: list[dict] = []
        reused_units = 0
        if soong_units:
            soong_mod.preanalyze(layout, recipe, soong_units, stage.dir, ui, jobs)
        for role, spec_unit in units.items():
            digest = _unit_digest(
                layout, recipe, role, spec_unit, prepare_units, values, chain, profile
            )
            previous = done.get(role)
            if (
                reuse
                and isinstance(previous, dict)
                and previous.get("digest") == digest
                and _artifacts_kept(stage.dir, previous.get("artifacts") or [])
            ):
                ui.task(f"mix: 复用 ingredient/{role}（单元输入未变化）")
                previous_artifacts = previous.get("artifacts") or []
                if isinstance(spec_unit.get("kbuild"), dict):
                    kbuild_mod.store_cache(
                        layout, recipe, role, stage.dir, previous_artifacts, digest, ui
                    )
                artifacts.extend(previous_artifacts)
                if previous.get("kmi"):
                    kmi[role] = previous["kmi"]
                reused_units += 1
                continue
            if isinstance(spec_unit.get("kbuild"), dict):
                restored = kbuild_mod.restore_cache(
                    layout, recipe, role, spec_unit["kbuild"], stage.dir, digest, ui
                )
                if restored is not None:
                    ui.task(f"mix: ingredient/{role} 命中 pantry 预制缓存")
                    artifacts.extend(restored)
                    done[role] = {
                        "digest": digest,
                        "artifacts": restored,
                        "kmi": None,
                        "elapsed_s": 0.0,
                    }
                    reused_units += 1
                    _write_units(stage.dir, done)
                    continue
            target = stage.dir / "artifacts" / role
            if target.exists():
                shutil.rmtree(target)
            ui.task(f"mix: 编译 ingredient/{role}/{recipe.ingredient_version(role)}（-j{jobs}）")
            started = time.monotonic()
            stats_before = _ccache_stats(layout) if cache and role in cached else {}
            found, check = _build_one(
                layout, recipe, role, spec_unit, stage.dir, ui, jobs, chain, values, cache, profile
            )
            if isinstance(spec_unit.get("kbuild"), dict):
                kbuild_mod.store_cache(layout, recipe, role, stage.dir, found, digest, ui)
            elapsed = round(time.monotonic() - started, 1)
            entry: dict = {
                "digest": digest,
                "artifacts": found,
                "kmi": check,
                "elapsed_s": elapsed,
            }
            if stats_before:
                entry["cache"] = _cache_delta(stats_before, _ccache_stats(layout))
            artifacts.extend(found)
            if check is not None:
                kmi[role] = check
            done[role] = entry
            built.append({"unit": role, "elapsed_s": elapsed, "cache": entry.get("cache")})
            _write_units(stage.dir, done)

        dlkm = kbuild_mod.aggregate(layout, recipe, kbuild_blocks, stage.dir, ui)
        if dlkm is not None:
            artifacts.append(dlkm)
        _prune_units(stage.dir, set(units) | ({"dlkm"} if dlkm is not None else set()))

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
        build_record = _build_record(layout, recipe, profile)
        if build_record is not None:
            extra["build"] = build_record
        if vendor_mod.declared(recipe) is not None:
            extra["vendor"] = vendor_mod.assemble(layout, recipe, ui)
        if soong_mod.declared(recipe) or apk_mod.declared(recipe):
            extra["hal"] = recipe.hal
        record = _cache_record(layout, cached, cache, before_stats) if cached else {}
        if record:
            extra["cache"] = record
        _report_units(ui, built, reused_units)
        payload = stage.finish(**extra)
        message = f"mix: 完成，{len(artifacts)} 个产物，用时 {payload['elapsed_s']} 秒"
        if "hits" in record:
            total = record["hits"] + record["misses"]
            message += f"（编译缓存 命中 {record['hits']}/{total}）"
        elif record:
            message += "（编译缓存已按 --no-cache 关闭）"
        ui.task(message)
        return False


def _tools(recipe: Recipe, ui: Ui, chain: toolchain_mod.Toolchain | None = None) -> dict:
    snapshot = crumb_mod.tools_snapshot()
    if rootfs_mod.declared(recipe) is not None:
        snapshot |= crumb_mod.tool_versions(("pacman", "qemu-aarch64-static"), flag="--version")
    if apk_mod.declared(recipe):
        snapshot |= crumb_mod.tool_versions(apk_mod.TOOLS, flag="version")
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


def _ccache_env(layout: Layout, cross: str, env: dict[str, str], ui: Ui) -> dict[str, str]:
    """把 ccache 置于 PATH 前面，编译缓存放在仓库的 cache/ 下由所有单元与配方共用。

    借助伪装目录：``<cache>/ccache-bin`` 里放指回 ccache 的符号链接，链接名就是编译器名，
    Makefile 里写死的 ``CC`` 与 ``HOSTCC`` 因此照常生效，省去逐项目修改命令行。Makefile
    内的赋值优先于环境变量，仅靠设置 ``CC`` 无法更换编译器，伪装目录因此有必要存在。

    缓存目录首次使用时写入一份 ``ccache.conf`` 默认值，上限与压缩留给使用者改那份文件；
    工具只通过环境变量告知 ccache 缓存目录的位置。只有配方写了 ``build.cache`` 的单元
    进入这里，声明了 cache 而宿主缺少 ccache 属于配置错误，直接终止。
    """
    path = env.get("PATH", os.environ.get("PATH", ""))
    ccache = shutil.which("ccache", path=path)
    if ccache is None:
        raise GlovesError("配方声明了 build.cache，但宿主没有安装 ccache")
    cache_dir = layout.cache / "ccache"
    bin_dir = layout.cache / "ccache-bin"
    cache_dir.mkdir(parents=True, exist_ok=True)
    bin_dir.mkdir(parents=True, exist_ok=True)
    conf = cache_dir / "ccache.conf"
    if not conf.is_file():
        conf.write_text(CCACHE_CONFIG, encoding="utf-8")
    names = list(CCACHE_NAMES)
    if cross:
        names += [f"{cross}gcc", f"{cross}g++"]
    target = Path(ccache).resolve()
    for name in names:
        link = bin_dir / name
        if link.is_symlink() and link.resolve() == target:
            continue
        link.unlink(missing_ok=True)
        link.symlink_to(target)
    env = dict(env)
    env["PATH"] = os.pathsep.join([str(bin_dir), path])
    env["CCACHE_DIR"] = str(cache_dir)
    ui.debug(f"编译缓存 {cache_dir}")
    return env


def _ccache_stats(layout: Layout) -> dict[str, int]:
    """ccache 的计数器快照；宿主没有 ccache 时返回空表。"""
    ccache = shutil.which("ccache")
    if ccache is None:
        return {}
    text = command.capture([ccache, "--dir", str(layout.cache / "ccache"), "--print-stats"])
    stats: dict[str, int] = {}
    for line in text.splitlines():
        key, sep, value = line.partition("\t")
        if not sep:
            continue
        try:
            stats[key] = int(value)
        except ValueError:
            continue
    return stats


def _cache_delta(before: dict[str, int], after: dict[str, int]) -> dict[str, int]:
    """两次快照之间的命中与未命中数；分不出归属时记 0。"""
    hits = sum(after.get(name, 0) for name in CCACHE_HITS) - sum(
        before.get(name, 0) for name in CCACHE_HITS
    )
    return {"hits": hits, "misses": after.get("cache_miss", 0) - before.get("cache_miss", 0)}


def _report_units(ui: Ui, built: list[dict], reused: int) -> None:
    """单元耗时排序：只在 ``-v`` 下输出，完整记录在 mix 目录的 ``units.json``。

    一次烘焙的耗时集中在少数几个单元上，按耗时降序输出前几项。
    """
    if not ui.verbose or not (built or reused):
        return
    ui.debug("单元度量")
    for item in sorted(built, key=lambda entry: entry["elapsed_s"], reverse=True)[:5]:
        line = f"  {item['unit']:<18} {human_duration(item['elapsed_s']).rjust(7)}"
        cache = item.get("cache")
        if cache:
            total = cache["hits"] + cache["misses"]
            line += f"  编译缓存 命中 {cache['hits']}/{total}"
        ui.debug(line)
    if reused:
        ui.debug(f"  复用 {reused} 个单元")


def _cache_record(layout: Layout, roles: list[str], enabled: bool, before: dict[str, int]) -> dict:
    """写进 mix crumb 的缓存记录：开关、目录、本轮命中与当前占用。"""
    record: dict = {"units": roles, "dir": "cache/ccache"}
    if not enabled:
        record["skipped"] = "--no-cache"
        return record
    after = _ccache_stats(layout)
    record |= _cache_delta(before, after)
    record["size"] = after.get("cache_size_kibibyte", 0) << 10
    return record


def _prepare_units(layout: Layout, recipe: Recipe) -> dict[str, str]:
    """prepare 产物按原料的内容指纹：mix 的输入与单元复用判定都以它为准。

    粒度为单个原料：只改一个单元的源码时，别的单元的指纹不变，构建树与产物继续复用。
    """
    prepare_dir = crumb_mod.stage_dir(layout, recipe.name, "prepare")
    prepare_crumb = crumb_mod.read_crumb(prepare_dir / crumb_mod.CRUMB_NAME)
    if not prepare_crumb or prepare_crumb.get("status") != "ok":
        raise GlovesError(f"prepare 阶段未完成，先执行 gloves bake {recipe.name} --stage prepare")
    output = prepare_crumb.get("output", {})
    recorded = output.get("units")
    if isinstance(recorded, dict) and recorded:
        return {str(role): str(digest) for role, digest in recorded.items()}
    src = prepare_dir / str(output.get("path", "src"))
    return {
        role: tree_digest(src / role / recipe.ingredient_version(role), content=True)
        for role in recipe.active_ingredients()
    }


def _unit_sources(layout: Layout, recipe: Recipe, spec: dict, profile: str) -> dict[str, str]:
    """单元自己引用的外部文件：内容指纹按配方里写的相对路径索引。

    build 段的 files、fragments 与 modules.list 是路径，只把路径字符串放进指纹时，
    内容改了单元依旧被判为未变：改一条 Kconfig 片段、换一份设备树之后内核继续复用
    上一轮的产物，这正是「改片段未生效」问题的来源。指纹记录归一化后的内容哈希，按材料
    类型去掉注释与空行，索引采用配方里写的相对路径，与仓库位置无关。
    """
    sources: dict[str, str] = {}
    for item in spec.get("files", []) or []:
        relative = str(item.get("from", ""))
        sources[f"file/{relative}"] = material_mod.digest(_resolve_source(layout, recipe, relative))
    fragments = spec.get("fragments", []) or []
    for fragment in [fragments] if isinstance(fragments, str) else fragments:
        relative = str(fragment)
        sources[f"fragment/{relative}"] = material_mod.digest(
            _resolve_source(layout, recipe, relative), kind="kconfig"
        )
    for fragment in recipe.profile_fragments(profile):
        sources[f"profile-fragment/{fragment}"] = material_mod.digest(
            _resolve_source(layout, recipe, fragment), kind="kconfig"
        )
    modules = spec.get("modules")
    if isinstance(modules, dict) and modules.get("list"):
        relative = str(modules["list"])
        sources[f"modules/{relative}"] = material_mod.digest(
            _resolve_source(layout, recipe, relative), kind="lines"
        )
    kbuild = spec.get("kbuild")
    if isinstance(kbuild, dict):
        for extra in kbuild.get("extra", []):
            target = (recipe.inputs["ingredient"].get(extra) or {}).get("build")
            sources[f"extra/{extra}"] = sha256_bytes(
                json.dumps(target, sort_keys=True, ensure_ascii=False).encode()
            )
    script = spec.get("script")
    if isinstance(script, str):
        sources[f"script/{script}"] = sha256_file(resolve_repo_file(layout, recipe, script))
    dkms = spec.get("dkms")
    if isinstance(dkms, dict):
        patterns = dkms.get("patches") or []
        for pattern in [patterns] if isinstance(patterns, str) else patterns:
            for patch in sorted(recipe.path.parent.glob(str(pattern))):
                sources[f"patch/{patch.name}"] = sha256_file(patch)
    return sources


def _unit_digest(
    layout: Layout,
    recipe: Recipe,
    role: str,
    spec: dict,
    units: dict[str, str],
    values: dict[str, str],
    chain: toolchain_mod.Toolchain | None,
    profile: str,
) -> str:
    """单元的输入指纹。

    只统计该单元自身相关的输入（配方段、它引用的文件内容、它自己的 prepare 指纹、
    占位值与工具链版本），不含手套自身的源码：改了构建链实现时内核继续复用。代价是
    构建链修复对已完成的单元不会重新生效；需要整体重编时移除 ``units.json`` 或更换
    一个占位值。

    sources 只在单元引用外部文件时出现在载荷里：没有这类引用的单元指纹保持不变，
    避免因新增字段而随之重编。
    """
    payload = {
        "role": role,
        "version": recipe.ingredient_version(role),
        "build": spec,
        "prepare": units[role],
        "values": values,
        "toolchain": dict(chain.versions) if chain is not None else {},
        "hal": recipe.hal,
        "profile": {"name": profile, "block": recipe.profile(profile)},
    }
    key = _unit_signing(layout, recipe, spec)
    if key is not None:
        payload["signing_key"] = {
            "sha256": key.key_sha256,
            "certificate_sha256": key.certificate_sha256,
        }
    sources = _unit_sources(layout, recipe, spec, profile)
    if sources:
        payload["sources"] = sources
    dkms = spec.get("dkms")
    if isinstance(dkms, dict):
        kernel = dkms.get("kernel")
        if isinstance(kernel, str) and kernel in units:
            payload["kernel_prepare"] = units[kernel]
    kbuild = spec.get("kbuild")
    if isinstance(kbuild, dict):
        kernel = kbuild.get("kernel")
        if isinstance(kernel, str) and kernel in units:
            payload["kernel_prepare"] = units[kernel]
            kernel_spec = recipe.inputs["ingredient"].get(kernel) or {}
            payload["kernel_build"] = kernel_spec.get("build")
        for extra in kbuild.get("extra", []):
            if extra in units:
                payload[f"extra_prepare/{extra}"] = units[extra]
    for item in spec.get("requires", []) or []:
        if item in units:
            payload[f"requires_prepare/{item}"] = units[item]
    return sha256_bytes(json.dumps(payload, sort_keys=True, ensure_ascii=False).encode())


def _units_path(stage_dir: Path) -> Path:
    return stage_dir / UNITS_CRUMB


def _read_units(stage_dir: Path) -> dict[str, dict]:
    path = _units_path(stage_dir)
    if not path.is_file():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    return {str(role): entry for role, entry in data.items() if isinstance(entry, dict)}


def _write_units(stage_dir: Path, done: dict[str, dict]) -> None:
    """原子写入，行尾带换行，与阶段 crumb 保持同一种格式。"""
    crumb_mod.write_crumb(_units_path(stage_dir), done)


def _artifacts_kept(stage_dir: Path, records: list) -> bool:
    """记录的产物仍在磁盘上才判定可复用：产物目录可能被手工清除过。"""
    if not records:
        return False
    return all((stage_dir / str(item.get("path", ""))).exists() for item in records)


def _prune_units(stage_dir: Path, roles: set[str]) -> None:
    """配方里已经移除的单元：产物与构建树一并清除，避免旧产物混进镜像。"""
    for parent in (stage_dir / "artifacts", stage_dir / "build"):
        if not parent.is_dir():
            continue
        for entry in parent.iterdir():
            if entry.name not in roles:
                if entry.is_dir():
                    shutil.rmtree(entry)
                else:
                    entry.unlink()
    done = _read_units(stage_dir)
    trimmed = {role: entry for role, entry in done.items() if role in roles}
    if trimmed != done:
        _write_units(stage_dir, trimmed)


def _collect_inputs(
    layout: Layout,
    recipe: Recipe,
    answers: dict,
    values: dict[str, str],
    ui: Ui,
    *,
    refresh: bool = False,
    profile: str = DEFAULT_PROFILE,
) -> list[dict]:
    units = _prepare_units(layout, recipe)
    inputs = [*_recipe_inputs(layout, recipe, values, profile)]
    inputs += [
        {"path": f"prepare/unit/{role}", "tree": digest} for role, digest in sorted(units.items())
    ]
    inputs += rootfs_mod.inputs(layout, recipe, answers, ui, refresh=refresh)
    inputs += vendor_mod.inputs(layout, recipe, ui)
    inputs += soong_mod.inputs(layout, recipe, ui)
    inputs += apk_mod.inputs(layout, recipe, ui)
    labeled = "、".join(f"{role}={digest[:12]}" for role, digest in units.items())
    ui.debug(f"prepare 产物指纹 {labeled}")
    return inputs


def _recipe_inputs(
    layout: Layout, recipe: Recipe, values: dict[str, str], profile: str = DEFAULT_PROFILE
) -> list[dict]:
    """mix 实际消费的配方内容：build 段、工具链声明与 rootfs 段。

    只挑 mix 读到的字段，并把 build 引用到的文件（铺入源码树的配置、Kconfig 片段、
    模块清单）一并计入；文本材料按类型去掉注释与空行，整体配方的哈希会让无关修改
    使编译缓存失效。
    """
    consumed = {
        "hardware": recipe.data.get("hardware") or {},
        "ingredient": recipe.inputs.get("ingredient") or {},
        "toolchain": recipe.inputs.get("toolchain") or {},
        "rootfs": recipe.data.get("rootfs") or {},
        "placeholders": values,
    }
    payload = json.dumps(consumed, sort_keys=True, ensure_ascii=False).encode()
    entries: list[dict] = [{"path": "recipe/mix", "sha256": sha256_bytes(payload)}]
    profile_block = recipe.profile(profile)
    profile_payload = json.dumps(
        {"name": profile, "block": profile_block}, sort_keys=True, ensure_ascii=False
    ).encode()
    entries.append({"path": "recipe/profile", "sha256": sha256_bytes(profile_payload)})
    for fragment in recipe.profile_fragments(profile):
        source = _resolve_source(layout, recipe, fragment)
        entries.append(
            crumb_mod.material_input(
                source, label=f"mix/profile-fragment/{source.name}", kind="kconfig"
            )
        )
    declarations = signing_mod.recipe_declarations(recipe.inputs.get("ingredient") or {})
    key = signing_mod.resolve_recipe(layout, recipe.device, declarations)
    if key is not None:
        entries.append(crumb_mod.file_input(key.path, label="mix/signing-key"))
        entries.append(crumb_mod.file_input(key.certificate, label="mix/signing-certificate"))
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        build = spec.get("build") if isinstance(spec, dict) else None
        if not isinstance(build, dict):
            continue
        for item in build.get("files", []) or []:
            source = _resolve_source(layout, recipe, str(item.get("from", "")))
            entries.append(crumb_mod.material_input(source, label=f"mix/file/{role}/{source.name}"))
        fragments = build.get("fragments", []) or []
        for fragment in [fragments] if isinstance(fragments, str) else fragments:
            source = _resolve_source(layout, recipe, str(fragment))
            entries.append(
                crumb_mod.material_input(
                    source, label=f"mix/fragment/{role}/{source.name}", kind="kconfig"
                )
            )
        modules = build.get("modules")
        if isinstance(modules, dict) and modules.get("list"):
            source = _resolve_source(layout, recipe, str(modules["list"]))
            entries.append(
                crumb_mod.material_input(source, label=f"mix/modules/{role}", kind="lines")
            )
        script = build.get("script")
        if isinstance(script, str):
            source = resolve_repo_file(layout, recipe, script)
            entries.append(crumb_mod.file_input(source, label=f"mix/script/{role}/{source.name}"))
    return entries


def _has_prebuilt(recipe: Recipe) -> bool:
    """配方里是否有预制型原料：目录已在 ingredient/ 里，mix 没有可编译的内容。"""
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        if not isinstance(spec, dict):
            continue
        if spec.get("source") == "prebuilt" or spec.get("prebuilt"):
            return True
    return False


def _build_units(recipe: Recipe) -> dict[str, dict]:
    units = {}
    for name, spec in recipe.active_ingredients().items():
        if isinstance(spec, dict) and isinstance(spec.get("build"), dict):
            units[name] = spec["build"]
    return _ordered(units)


def _ordered(units: dict[str, dict]) -> dict[str, dict]:
    """把被引用的单元排到引用的单元前面。

    dkms 与 kbuild 单元以另一个单元的构建树为模块头，顺序颠倒时编出来的模块头版本
    无法匹配，这里按 ``build.dkms.kernel`` 与 ``build.kbuild.kernel`` 执行一次拓扑排序；
    kbuild 的 ``extra`` 额外符号表同样要先编完。其余单元保持配方里的声明顺序。
    """
    ordered: dict[str, dict] = {}

    def visit(role: str, chain: tuple[str, ...]) -> None:
        if role in ordered:
            return
        block = units[role].get("dkms") or units[role].get("kbuild")
        kernel = block.get("kernel") if isinstance(block, dict) else None
        if isinstance(kernel, str) and kernel in units:
            if kernel in chain:
                raise RecipeError(f"构建单元互相引用: {' → '.join([*chain, kernel])}")
            visit(kernel, (*chain, role))
        extras = block.get("extra") if isinstance(block, dict) else None
        for extra in extras or []:
            if extra in units:
                if extra in chain:
                    raise RecipeError(f"构建单元互相引用: {' → '.join([*chain, extra])}")
                visit(extra, (*chain, role))
        ordered[role] = units[role]

    for role in units:
        visit(role, ())
    return ordered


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
    cache: bool,
    profile: str = DEFAULT_PROFILE,
) -> tuple[list[dict], dict | None]:
    prepared = (
        crumb_mod.stage_dir(layout, recipe.name, "prepare")
        / "src"
        / name
        / recipe.ingredient_version(name)
    )
    if not prepared.is_dir():
        raise GlovesError(f"prepare 产物缺失: {prepared}")

    if isinstance(spec.get("soong"), dict):
        records = soong_mod.build(
            layout, recipe, name, spec["soong"], prepared, stage_dir, ui, jobs
        )
        return records, None

    if isinstance(spec.get("apk"), dict):
        records = apk_mod.build(layout, recipe, name, spec["apk"], prepared, stage_dir, ui, jobs)
        return records, None

    if isinstance(spec.get("dkms"), dict):
        env = _unit_env(layout, recipe, spec, chain, jobs, cache, ui, profile)
        records = dkms_mod.build(
            layout, recipe, name, spec["dkms"], prepared, stage_dir, ui, jobs, env
        )
        return records, None

    if isinstance(spec.get("kbuild"), dict):
        env = _unit_env(layout, recipe, spec, chain, jobs, cache, ui, profile)
        records = kbuild_mod.build(
            layout, recipe, name, spec["kbuild"], prepared, stage_dir, ui, jobs, env
        )
        return records, None

    tree = stage_dir / "build" / name
    if isinstance(spec.get("script"), str) and tree.exists():
        shutil.rmtree(tree)
    place.place_tree(prepared, tree)

    for entry in spec.get("files", []) or []:
        source = _resolve_source(layout, recipe, str(entry.get("from", "")))
        target = tree / str(entry.get("to", ""))
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        ui.debug(f"铺设 {source} → {target.relative_to(tree)}")

    for fragment in recipe.profile_fragments(profile):
        source = _resolve_source(layout, recipe, fragment)
        target = tree / fragment
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        ui.debug(f"铺设 profile 片段 {source} → {target.relative_to(tree)}")

    replaced = placeholder_mod.apply(tree, recipe, values, ui)
    ui.debug(f"占位值已写进 {replaced} 个文件")

    env = _unit_env(layout, recipe, spec, chain, jobs, cache, ui, profile)

    log_path = stage_dir / "log" / f"{name}.log"
    script = spec.get("script")
    if isinstance(script, str):
        _run_script(layout, recipe, name, script, spec, tree, env, log_path, ui)
    else:
        make = str(spec.get("make", "make"))
        defconfig = spec.get("defconfig")
        if defconfig:
            _make(recipe, tree, [str(defconfig)], env, make, log_path, jobs, name, ui)
        fragments = [str(item) for item in spec.get("fragments", []) or []]
        fragments += recipe.profile_fragments(profile)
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


def _unit_env(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    chain: toolchain_mod.Toolchain,
    jobs: int,
    cache: bool,
    ui: Ui,
    profile: str = DEFAULT_PROFILE,
) -> dict[str, str]:
    """编译环境：可复现的构建时刻、声明过的工具链目录、配方、profile 与 ccache 预设。"""
    env = crumb_mod.kernel_env(recipe.device)
    env.update(chain.env())
    for key, value in (spec.get("env", {}) or {}).items():
        env[str(key)] = expand_vars(recipe, str(value), jobs)
    for key, value in (recipe.profile(profile).get("env") or {}).items():
        env[str(key)] = expand_vars(recipe, str(value), jobs)
    env["BUILD_PROFILE"] = profile
    env["BUILD_PROFILE_FRAGMENTS"] = " ".join(recipe.profile_fragments(profile))
    key = _unit_signing(layout, recipe, spec)
    if key is not None:
        env["KBUILD_SIGNING_KEY"] = str(key.path)
        env["KBUILD_SIGNING_CERT"] = str(key.certificate)
    cross = str((recipe.inputs.get("toolchain") or {}).get("cross", ""))
    if cache and spec.get("cache"):
        env = _ccache_env(layout, cross, env, ui)
    return env


def _unit_signing(layout: Layout, recipe: Recipe, spec: dict) -> signing_mod.SigningKey | None:
    """单元的签名密钥：自身声明优先，树外模块继承内核单元的声明。"""
    declared = spec.get("signing_key")
    if not isinstance(declared, str):
        block = spec.get("kbuild") or spec.get("dkms")
        kernel = block.get("kernel") if isinstance(block, dict) else None
        if isinstance(kernel, str):
            kernel_spec = (recipe.inputs.get("ingredient") or {}).get(kernel) or {}
            build = kernel_spec.get("build") if isinstance(kernel_spec, dict) else None
            if isinstance(build, dict) and isinstance(build.get("signing_key"), str):
                declared = build["signing_key"]
    if not isinstance(declared, str):
        return None
    return signing_mod.resolve(layout, recipe.device, declared)


def _build_record(layout: Layout, recipe: Recipe, profile: str) -> dict | None:
    """mix crumb 的构建身份记录：profile、构建者与公钥证书指纹。"""
    block = recipe.profile(profile)
    env = block.get("env") or {}
    user = str(env.get("KBUILD_BUILD_USER", crumb_mod.KERNEL_BUILD_USER))
    host = str(env.get("KBUILD_BUILD_HOST", recipe.device))
    record: dict = {"profile": profile, "identity": f"{user}@{host}"}
    declarations = signing_mod.recipe_declarations(recipe.inputs.get("ingredient") or {})
    key = signing_mod.resolve_recipe(layout, recipe.device, declarations)
    if key is not None:
        record["signing_key"] = key.summary()
    return record


def _run_script(
    layout: Layout,
    recipe: Recipe,
    name: str,
    declared: str,
    spec: dict,
    tree: Path,
    env: dict[str, str],
    log_path: Path,
    ui: Ui,
) -> None:
    """构建脚本后端：在铺好的源码树里执行配方给的脚本。

    源码铺设、files、占位值与环境均与 make 单元一致，脚本自己完成配置、编译与安装，
    mix 只在它退出之后收集 outputs。脚本路径先按配方目录、再按仓库根解析，仓库里共用
    的构建脚本因此只需一份。

    调用方的环境在脚本里继续可见：脚本是一份普通的 shell 程序，cargo 与 NDK 这类工具
    靠 HOME、CARGO_HOME、ANDROID_NDK_HOME 找自己的东西。混合顺序让 env 里定下的值生效，
    可复现的构建时刻与工具链 PATH 因此仍然盖过调用方的那一份。
    """
    script = resolve_repo_file(layout, recipe, declared)
    args = [str(item) for item in (spec.get("args", []) or [])]
    ui.debug(f"构建脚本 {script} {' '.join(args)}".rstrip())
    command.run(
        ["bash", str(script), *args],
        cwd=tree,
        env={**os.environ, **env},
        log_path=log_path,
        ui=ui,
        failure=f"构建脚本失败: {name} {declared}",
        label=f"构建脚本 {name}",
    )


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
            label=f"合并片段 {fragment.name}",
        )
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
    installed = tree / "modules-install"
    stats = modules_mod.collect(installed if installed.is_dir() else tree, target, names, ui)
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
    if not any(target.endswith("config") for target in targets):
        argv.append(f"-j{jobs}")
    command.run(
        argv,
        cwd=tree,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"编译失败: {name} {' '.join(targets)}",
        label=f"{name} {' '.join(targets)}",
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
