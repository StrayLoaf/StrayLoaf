# SPDX-License-Identifier: GPL-3.0-or-later
"""soong 构建单元：在 AOSP 树里按 soong 的 ninja 只编译指定模块。

源码同步按内容比较，未变的文件保留旧 mtime；``Android.bp`` 的时间戳决定是否重新分析
整树。
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import time
from pathlib import Path

from gloves import command
from gloves.digest import sha256_bytes, sha256_file, tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars
from gloves.ui import Ui

from . import aosp, ninja, prebuilt
from . import crumb as crumb_mod

SOONG_VARIABLES = Path("out/soong/soong.aosp_arm64.variables")
SOONG_NINJA = "out/soong/build.aosp_arm64.ninja"
PATCHED_NINJA = "out/soong/build.patched.ninja"
BOOT_NINJA = "out/soong/bootstrap.ninja"
NINJA = Path("prebuilts/build-tools/linux-x86/bin/ninja")
HOST_BIN = Path("out/host/linux-x86/bin")
HOST_LIB64 = Path("out/host/linux-x86/lib64")
INTERMEDIATES = "out/soong/.intermediates"
POOL_HEADER = "pool highmem_pool\n  depth = 2\n"
RETRIES = 10
HOST_TOOLS = (
    "aconfig",
    "aprotoc",
    "dep_fixer",
    "protoc-gen-rust",
    "rustc_linker",
    "rustc_wrapper",
    "sysprop_cpp",
    "xsdc",
)
SOONG_ENV = {"GOGC": "10", "GOMEMLIMIT": "4GiB", "GOMAXPROCS": "2"}
TOOL_SUFFIXES = ("", ".so")


def declared(recipe: Recipe) -> dict[str, dict]:
    """校验并返回各原料的 soong 段，按角色索引。"""
    units: dict[str, dict] = {}
    for role, spec in (recipe.inputs.get("ingredient") or {}).items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict) or "soong" not in build:
            continue
        block = _check_block(str(role), build["soong"])
        prebuilt.require(recipe, str(role), "soong")
        units[str(role)] = block
    return units


def _check_block(role: str, block: object) -> dict:
    """soong 段的静态字段：阶段目录、模块与落点。"""
    if not isinstance(block, dict):
        raise RecipeError(f"ingredient/{role} 的 build.soong 须为映射")
    tree = block.get("tree")
    if tree is not None and (not isinstance(tree, str) or not tree):
        raise RecipeError(f"ingredient/{role} 的 build.soong.tree 须为非空路径")
    stage = block.get("stage")
    if stage is not None:
        if not isinstance(stage, str) or not stage:
            raise RecipeError(f"ingredient/{role} 的 build.soong.stage 须为非空相对路径")
        _check_relative(role, "stage", stage)
    for key in ("sources", "files"):
        entries = block.get(key) or []
        if not isinstance(entries, list):
            raise RecipeError(f"ingredient/{role} 的 build.soong.{key} 须为列表")
        for entry in entries:
            if not isinstance(entry, dict):
                raise RecipeError(f"ingredient/{role} 的 build.soong.{key} 条目须为映射")
            for field in ("from", "to"):
                value = entry.get(field)
                if not isinstance(value, str) or not value:
                    raise RecipeError(f"ingredient/{role} 的 build.soong.{key} 条目缺少 {field}")
                if field == "to":
                    _check_relative(role, "to", value)
    if block.get("sources") is not None and not stage:
        raise RecipeError(f"ingredient/{role} 的 build.soong.sources 需要 stage 指定落点")
    modules = block.get("modules")
    if not isinstance(modules, list) or not modules:
        raise RecipeError(f"ingredient/{role} 的 build.soong 需要 modules 列表")
    seen: set[str] = set()
    for entry in modules:
        if not isinstance(entry, dict):
            raise RecipeError(f"ingredient/{role} 的 build.soong.modules 条目须为映射")
        name = entry.get("name")
        if not isinstance(name, str) or not name:
            raise RecipeError(f"ingredient/{role} 的 build.soong.modules 条目缺少 name")
        if name in seen:
            raise RecipeError(f"ingredient/{role} 的 build.soong.modules 重复: {name}")
        seen.add(name)
        to = entry.get("to")
        if not isinstance(to, str) or not to:
            raise RecipeError(f"ingredient/{role} 的模块 {name} 缺少 to")
        _check_relative(role, "to", to)
    prepare = block.get("prepare") or []
    if not isinstance(prepare, list):
        raise RecipeError(f"ingredient/{role} 的 build.soong.prepare 须为命令列表")
    for argv in prepare:
        if not isinstance(argv, list) or not argv or not all(isinstance(a, str) for a in argv):
            raise RecipeError(f"ingredient/{role} 的 build.soong.prepare 每项须为 argv 列表")
    return block


def _check_relative(role: str, field: str, value: str) -> None:
    path = Path(value)
    if path.is_absolute() or ".." in path.parts:
        raise RecipeError(f"ingredient/{role} 的 build.soong.{field} 须在 AOSP 树内: {value}")


def tree_path(recipe: Recipe, spec: dict, ui: Ui | None = None) -> Path:
    """AOSP 树的根，解析顺序与询问逻辑见 ``oven.aosp``。"""
    return aosp.tree_path(recipe, spec, ui, marker=aosp.SOONG_MARKER)


def inputs(layout: Layout, recipe: Recipe, ui: Ui | None = None) -> list[dict]:
    """soong 一侧的输入指纹：构建途径、树状态或预制产物的内容。

    树动辄上百 GB，逐文件计算指纹不现实；``build_date.txt`` 由 soong 每次全量构建更新，
    ``soong.aosp_arm64.variables`` 记录 lunch 的数值。选 ``prebuilt`` 时不读取树，只计算
    预制目录的内容。
    """
    entries: list[dict] = []
    for role, spec in declared(recipe).items():
        if recipe.hal == "prebuilt":
            root = prebuilt.dir(layout, recipe, role)
            entries.append(
                {
                    "path": f"soong/{role}/pick",
                    "sha256": sha256_bytes(f"prebuilt:{root}".encode()),
                }
            )
            entries.append(crumb_mod.tree_input(root, label=f"soong/{role}/prebuilt", content=True))
            continue
        tree = tree_path(recipe, spec, ui)
        payload = {"tree": str(tree), "modules": spec.get("modules"), "pick": recipe.hal}
        entries.append(
            {
                "path": f"soong/{role}",
                "sha256": sha256_bytes(json.dumps(payload, sort_keys=True).encode()),
            }
        )
        for name, relative in (
            ("variables", SOONG_VARIABLES),
            ("build-date", Path("out/build_date.txt")),
        ):
            path = tree / relative
            if path.is_file():
                entries.append(crumb_mod.file_input(path, label=f"soong/{name}"))
    return entries


def _prepare_unit(
    recipe: Recipe,
    role: str,
    spec: dict,
    source: Path,
    tree: Path,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
) -> None:
    """执行一个 soong 单元的准备命令，结果写进 stage 的日志。"""
    log_path = stage_dir / "log" / f"{role}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("", encoding="utf-8")
    env = {**os.environ, "OUT_DIR": "out"}
    for argv in spec.get("prepare") or []:
        expanded = [
            expand_vars(recipe, arg, jobs)
            .replace("{src}", str(source))
            .replace("{tree}", str(tree))
            for arg in argv
        ]
        command.run(
            expanded,
            cwd=tree,
            env=env,
            log_path=log_path,
            ui=ui,
            failure=f"soong 准备步骤失败: {role}",
        )


def preanalyze(
    layout: Layout,
    recipe: Recipe,
    units: dict[str, dict],
    stage_dir: Path,
    ui: Ui,
    jobs: int,
) -> None:
    """把全部 soong 单元的源码一次铺设完成，只做一次整树分析。

    mix 逐个单元编译时，每个新 stage 目录都会让 ninja 图缺目标并触发一次 regen；
    整树分析在几十 GB 的图上要几分钟，逐单元重复代价很高。这里先统一执行准备
    命令并铺设源码，再分析一次，后续 build() 的 _targets 全部命中。多棵树时按树
    分组。
    """
    prepared_root = crumb_mod.stage_dir(layout, recipe.name, "prepare") / "src"
    by_tree: dict[Path, list[tuple[str, dict, Path]]] = {}
    for role, spec in units.items():
        prepared = prepared_root / role / recipe.ingredient_version(role)
        if not prepared.is_dir():
            raise GlovesError(f"prepare 产物缺失: {prepared}")
        tree = tree_path(recipe, spec, ui)
        _require_lunch(tree)
        _prepare_unit(recipe, role, spec, prepared, tree, stage_dir, ui, jobs)
        by_tree.setdefault(tree, []).append((role, spec, prepared))

    for tree, group in by_tree.items():
        for role, spec, prepared in group:
            _sync_sources(role, prepared, spec, tree, ui)
        for _role, spec, _prepared in group:
            _sync_bp_list(tree, spec.get("stage"), ui)
        missing = False
        for _role, spec, _prepared in group:
            local = _stage_modules(tree, spec.get("stage"))
            _, absent = _find_targets(tree, _modules(spec), spec.get("stage"), local)
            if absent:
                missing = True
                break
        if missing:
            ui.task(f"soong: 整树分析（一次覆盖 {len(group)} 个自编单元）")
            _regen(tree, ui)
        _prebuild_host_tools(tree, stage_dir, ui, jobs)


def build(
    layout: Layout,
    recipe: Recipe,
    role: str,
    spec: dict,
    source: Path,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
) -> list[dict]:
    """编译一个 soong 构建单元，产物写入 ``mix/artifacts/<角色>/``。"""
    tree = tree_path(recipe, spec, ui)
    _require_lunch(tree)
    _prepare_unit(recipe, role, spec, source, tree, stage_dir, ui, jobs)
    env = {**os.environ, "OUT_DIR": "out"}
    log_path = stage_dir / "log" / f"{role}.log"

    if spec.get("stage"):
        _sync_sources(role, source, spec, tree, ui)

    modules = _modules(spec)
    targets = _targets(tree, role, modules, spec.get("stage"), ui)
    patched = _patched_ninja(tree, ui)
    _host_libcxx(tree, ui)
    _build(tree, patched, list(targets.values()), env, log_path, ui, jobs, role)

    for name, to in modules.items():
        source_file = _locate(tree, targets[name], name)
        destination = stage_dir / "artifacts" / role / to
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_file, destination)
        destination.chmod(0o755 if to.startswith("bin/") else 0o644)
        ui.info(f"artifacts/{role}/{to}  {destination.stat().st_size} 字节")

    for entry in spec.get("files") or []:
        source_file = tree / str(entry["from"])
        if not source_file.is_file():
            raise GlovesError(f"Soong 静态文件缺失: {source_file}")
        destination = stage_dir / "artifacts" / role / str(entry["to"])
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source_file, destination)

    target = stage_dir / "artifacts" / role
    return [
        {
            "ingredient": role,
            "path": target.relative_to(stage_dir).as_posix(),
            "tree": tree_digest(target, content=True),
        }
    ]


def _modules(spec: dict) -> dict[str, str]:
    return {str(entry["name"]): str(entry["to"]) for entry in spec["modules"]}


def _require_lunch(tree: Path) -> None:
    if not (tree / SOONG_VARIABLES).is_file():
        raise GlovesError(
            f"AOSP 树还没有 lunch 过: {tree}（cd {tree} && source build/envsetup.sh && "
            "lunch aosp_arm64）"
        )
    if not (tree / NINJA).is_file():
        raise GlovesError(f"缺少 ninja: {tree / NINJA}，AOSP 树没有编过引导")


def _sync_sources(role: str, source: Path, spec: dict, tree: Path, ui: Ui) -> None:
    """把原料树同步进 AOSP 的阶段目录，按内容比较，改过的文件才更新 mtime。

    ``sources`` 省略时整棵树复制进 ``stage``；写成空列表时一份不复制，直接编译 AOSP 树里已有的模块。
    """
    stage = tree / str(spec["stage"])
    entries = spec.get("sources")
    if entries == []:
        return
    if entries is None:
        entries = [{"from": ".", "to": "."}]
    for entry in entries:
        origin = source / str(entry["from"])
        destination = stage / str(entry["to"])
        if origin.is_dir():
            _sync_tree(origin, destination, ui)
        elif origin.is_file():
            _sync_file(origin, destination)
        else:
            raise GlovesError(f"ingredient/{role} 的 soong 源码缺失: {origin}")
    ui.debug(f"源码已同步到 {stage}")


def _sync_tree(origin: Path, destination: Path, ui: Ui) -> None:
    """目录按内容同步：新增与改动的复制，内容相同的保持不动，多余的删除。"""
    destination.mkdir(parents=True, exist_ok=True)
    wanted: set[Path] = set()
    for path in origin.rglob("*"):
        relative = path.relative_to(origin)
        target = destination / relative
        wanted.add(target)
        if path.is_dir():
            target.mkdir(parents=True, exist_ok=True)
            continue
        if path.is_symlink():
            link = os.readlink(path)
            if target.is_symlink() and os.readlink(target) == link:
                continue
            if target.exists() or target.is_symlink():
                target.unlink()
            target.symlink_to(link)
            continue
        _sync_file(path, target)
    for path in sorted(destination.rglob("*"), reverse=True):
        if path in wanted:
            continue
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path, ignore_errors=True)
        elif path.exists() or path.is_symlink():
            path.unlink()


def _sync_file(origin: Path, destination: Path) -> None:
    """单文件同步：内容相同的保持时间戳不变，内容不同或缺失时复制并更新时间。"""
    same_size = destination.is_file() and origin.stat().st_size == destination.stat().st_size
    if same_size and sha256_file(origin) == sha256_file(destination):
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(origin, destination)
    now = time.time()
    os.utime(destination, (now, now))


def _targets(
    tree: Path,
    role: str,
    modules: dict[str, str],
    stage: str | None,
    ui: Ui,
) -> dict[str, str]:
    """在 soong 的 ninja 分片里找到每个模块的构建目标，缺目标时重新分析整树。"""
    local = _stage_modules(tree, stage)
    found, missing = _find_targets(tree, modules, stage, local)
    if missing:
        ui.task(f"soong: 重新分析整树，{len(missing)} 个模块不在 ninja 图里")
        _sync_bp_list(tree, stage, ui)
        _regen(tree, ui)
        found, missing = _find_targets(tree, modules, stage, local)
        if missing:
            raise GlovesError(
                "soong 的 ninja 图里找不到模块: "
                + "、".join(sorted(missing))
                + (f"（阶段目录 {stage}）" if stage else "")
            )
    return found


def _stage_modules(tree: Path, stage: str | None) -> set[str]:
    """阶段目录的 Android.bp 里声明了哪些模块名。

    这些模块的构建目标需落在阶段目录下；其余模块（AIDL 一类的树内公共库）
    在整棵树里找。
    """
    if not stage:
        return set()
    root = tree / stage
    names: set[str] = set()
    pattern = re.compile(r'^\s*name:\s*"([^"]+)"', re.M)
    for blueprint in sorted(root.rglob("Android.bp")):
        names.update(pattern.findall(blueprint.read_text(encoding="utf-8")))
    return names


def _find_targets(
    tree: Path, modules: dict[str, str], stage: str | None, local: set[str]
) -> tuple[dict[str, str], set[str]]:
    found: dict[str, str] = {}
    missing: set[str] = set()
    pools = ninja.candidates(tree, list(modules))
    for name, to in modules.items():
        hits = _grep_targets(tree, name, to, stage, scoped=name in local, paths=pools.get(name, []))
        if not hits:
            missing.add(name)
            continue
        found[name] = _choose_target(name, to, hits)
    return found, missing


def _abi(to: str) -> str:
    """落点目录定下二进制位数：``lib64/`` 是 64 位，``lib/`` 是 32 位。

    soong 把位数写进变体名（``android_[vendor_]arm64_armv8-a_shared_cfi``），
    所以落点决定匹配哪一个变体。其余落点（``bin/hw`` 一类）跟着设备的原生
    ABI，本项目只有 arm64。
    """
    if to.startswith("lib/"):
        return "arm_armv8-a"
    return "arm64_armv8-a"


def _variant(hit: str) -> str:
    """构建目标的变体目录名，即 ``.intermediates`` 里模块名之后的那一段。"""
    return hit.rstrip(":").split("/")[-2]


def _grep_targets(
    tree: Path, name: str, to: str, stage: str | None, scoped: bool, paths: list[str]
) -> list[str]:
    """按模块名获取候选目标：先阶段目录、再整棵树，先精确变体、再放宽变体。

    候选表来自 ``oven/ninja.py`` 的目标索引：字面量扫一遍分片得到
    ``…/<模块名>/<变体>/<模块名>[.so]`` 形状的路径，重复查询走本地缓存。
    ``ninja -t targets all`` 在 2.7 GB 的图上要几分钟，内存吃紧时还会返回空结果；
    索引的路径快得多。``scoped`` 为真时只接受阶段目录下的目标，不退回整棵树。
    """
    if not paths:
        return []
    abi = _abi(to)
    precise_variant = re.compile(rf"android_vendor_{re.escape(abi)}_shared[^/]*")
    suffix = ".so" if to.endswith(".so") else ""
    scopes: list[str | None] = [stage] if scoped else [stage, None] if stage else [None]
    for scope in scopes:
        inner = [path for path in paths if _in_scope(tree, path, scope)]
        if not inner:
            continue
        precise = [
            path
            for path in inner
            if path.rsplit("/", 1)[-1] == f"{name}{suffix}"
            and precise_variant.fullmatch(ninja.variant_of(path))
        ]
        return [_ninja_path(tree, hit) for hit in precise + inner]
    return []


def _in_scope(tree: Path, path: str, scope: str | None) -> bool:
    """产物是否落在阶段目录（或整棵树的 ``.intermediates``）之内。

    分片里的目标可能写成相对路径，也可能带树根前缀（整树分析用绝对 ``--out``
    时），两种都归一到相对树根再比。
    """
    prefix = f"{tree}/"
    relative = path[len(prefix) :] if path.startswith(prefix) else path.removeprefix("./")
    if not relative.startswith(ninja.PREFIX):
        return False
    if scope is None:
        return True
    return relative[len(ninja.PREFIX) :].startswith(f"{scope}/")


def _choose_target(name: str, to: str, hits: list[str]) -> str:
    """挑选要安装的那一份：位数、vendor 变体与共享库依次收窄。

    同一模块在 soong 里可能有多个变体（AOSP 与 vendor、32 与 64 位、cfi 与
    fuzzer），还会有 ``before_final_validations`` 一类中间产物；只接受「文件名就是
    模块名」的那些，再按落点的位数、vendor、非 apex、``_shared`` 收窄。每一步滤空
    后回退到上一步：只在某一种变体下存在的模块仍要能选出。
    """
    wanted = f"{name}.so" if to.endswith(".so") else name
    abi = _abi(to)
    pool = [
        hit
        for hit in hits
        if hit.rstrip(":").split("/")[-1] == wanted
        and "/before_final_validations/" not in hit
        and "/unstripped/" not in hit
        and "fuzzer" not in _variant(hit)
    ] or hits
    pool = [hit for hit in pool if abi in _variant(hit)] or pool
    pool = [hit for hit in pool if f"vendor_{abi}" in _variant(hit)] or pool
    pool = [hit for hit in pool if "apex" not in _variant(hit)] or pool
    if to.endswith(".so"):
        shared = [hit for hit in pool if re.search(r"_shared(?:_|$)", _variant(hit))]
        pool = shared or pool
    else:
        direct = [hit for hit in pool if not _variant(hit).endswith("_static")]
        pool = direct or pool
    return sorted(pool, key=len)[0]


def _soong_build(tree: Path) -> Path:
    """整树分析用的 soong_build：树里留有包装脚本时用它转交的真实二进制。"""
    binary = tree / HOST_BIN / "soong_build.real"
    if binary.is_file():
        return binary
    plain = tree / HOST_BIN / "soong_build"
    if not plain.is_file():
        raise GlovesError(f"缺少 soong_build: {plain}，AOSP 树没有编过引导")
    return plain


def _regen(tree: Path, ui: Ui) -> None:
    """重新分析整树，生成 soong 的 ninja。

    路径形式跟着 ``soong.aosp_arm64.variables`` 走：kati 会把
    ``CompatibilityTestcases`` 的落点写成绝对路径或相对 ``out`` 的形式，两种都出现过。
    ``--out`` 与它不匹配时，soong 在 ``setupTestSuites()`` 里对两者做
    ``filepath.Rel``，一边相对一边绝对时直接失败，csuite 的几个测试模块随即 panic。
    其余参数与 ``--out`` 用同一种形式，避免 ninja 图里混着两种写法。
    """
    binary = _soong_build(tree)
    ui.task("soong: 整树分析（几分钟）")
    absolute = _out_is_absolute(tree)
    top = str(tree) if absolute else "."
    out = str(tree / "out") if absolute else "out"
    soong_out = f"{out}/soong"
    paths = {
        "variables": f"{soong_out}/soong.aosp_arm64.variables",
        "ninja": f"{soong_out}/build.aosp_arm64.ninja",
        "listing": f"{out}/.module_paths/Android.bp.list",
        "available": f"{soong_out}/soong.environment.available",
        "used": f"{soong_out}/soong.environment.used.aosp_arm64.build",
    }
    argv = [
        str(binary),
        "--top",
        top,
        "--soong_out",
        soong_out,
        "--out",
        out,
        "--soong_variables",
        paths["variables"],
        "-o",
        paths["ninja"],
        "--kati_suffix",
        "-aosp_arm64",
        "--kati_enabled",
        "-l",
        paths["listing"],
        "--available_env",
        paths["available"],
        "--used_env",
        paths["used"],
        "Android.bp",
    ]
    result = subprocess.run(
        argv,
        cwd=tree,
        env={"PATH": os.environ.get("PATH", ""), **SOONG_ENV},
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()[-8:]
        raise GlovesError(
            f"soong 整树分析失败（退出码 {result.returncode}）:\n" + "\n".join(detail)
        )


def _out_form(tree: Path) -> bool | None:
    """变量文件里的落点是否写成绝对路径；没有变量文件时返回 ``None``。

    kati 会把 ``CompatibilityTestcases`` 的落点写进变量文件，形式可以是绝对或相对
    ``out``。没有这份文件时（单元测试的假树）由调用方决定如何处理。
    """
    path = tree / SOONG_VARIABLES
    if not path.is_file():
        return None
    data = json.loads(path.read_text(encoding="utf-8"))
    entries = data.get("CompatibilityTestcases") or {}
    if not entries:
        return True
    return any(
        isinstance(entry, dict) and str(entry.get("OutDir", "")).startswith("/")
        for entry in entries.values()
    )


def _out_is_absolute(tree: Path) -> bool:
    """整树分析要用哪种形式的 ``--out``：与变量文件不一致时 csuite 一类模块 panic。"""
    form = _out_form(tree)
    if form is None:
        raise GlovesError(f"缺少 soong 变量文件: {tree / SOONG_VARIABLES}，树没有 lunch 过")
    return form


def _sync_bp_list(tree: Path, stage: str | None, ui: Ui) -> None:
    """把阶段目录里的 Android.bp 补进 soong 的模块清单，并剔除失效条目。

    soong_build 用 ``-l`` 指定的清单决定要解析哪些 Android.bp：新增目录不在清单里时
    整棵树的解析看不到它，子目录里的 Android.bp 同样要逐份登记；反向地，清单里指向已
    移走的文件的条目会让解析直接终止（``open …: no such file or directory``）。
    清单末行不一定带换行，重写时统一按行拼接。
    """
    listing = tree / "out" / ".module_paths" / "Android.bp.list"
    if not listing.is_file():
        raise GlovesError(f"缺少 soong 的模块清单: {listing}")
    listed = listing.read_text(encoding="utf-8").splitlines()
    present = [line for line in listed if (tree / line).is_file()]
    if len(present) != len(listed):
        ui.task(f"soong: 模块清单移除 {len(listed) - len(present)} 条失效条目")
    known = set(present)
    added: list[str] = []
    if stage:
        for path in sorted((tree / stage).rglob("Android.bp")):
            relative = path.relative_to(tree).as_posix()
            if relative in known:
                continue
            ui.task(f"soong: 模块清单加入 {relative}")
            added.append(relative)
    if not added and len(present) == len(listed):
        return
    listing.write_text("".join(f"{line}\n" for line in present + added), encoding="utf-8")


def _patched_ninja(tree: Path, ui: Ui) -> Path:
    """补 highmem_pool 声明的 ninja：soong 的分片单独加载时报 unknown pool name。"""
    source = tree / SOONG_NINJA
    if not source.is_file():
        raise GlovesError(f"缺少 soong 的 ninja: {source}")
    target = tree / PATCHED_NINJA
    if target.is_file() and not source.stat().st_mtime > target.stat().st_mtime:
        return target
    ui.task(f"soong: 生成 {PATCHED_NINJA}")
    with target.open("w", encoding="utf-8") as handle:
        handle.write(POOL_HEADER)
        with source.open(encoding="utf-8") as origin:
            shutil.copyfileobj(origin, handle)
    return target


def _host_libcxx(tree: Path, ui: Ui) -> None:
    """host 二进制的 RUNPATH 是 ``$ORIGIN/../lib64``，跳过 kati 时要自己补 libc++。"""
    link = tree / "out" / "host" / "linux-x86" / "lib64" / "libc++.so"
    if link.exists():
        return
    libcxx = (
        tree
        / "prebuilts"
        / "clang"
        / "host"
        / "linux-x86"
        / "clang-stable"
        / "lib"
        / "x86_64-unknown-linux-gnu"
        / "libc++.so"
    )
    if not libcxx.is_file():
        raise GlovesError(f"缺少 clang 的 libc++.so: {libcxx}")
    link.parent.mkdir(parents=True, exist_ok=True)
    link.symlink_to(libcxx)
    ui.debug(f"已链入 host 侧 libc++.so: {link}")


def _build(
    tree: Path,
    ninja_file: Path,
    targets: list[str],
    env: dict[str, str],
    log_path: Path,
    ui: Ui,
    jobs: int,
    role: str,
) -> None:
    """执行 ninja；缺 host 工具时按分片里的构建目标补齐一轮，再重试。"""
    for attempt in range(RETRIES):
        result = _ninja(tree, ninja_file, targets, env, log_path, jobs)
        if result.returncode == 0:
            return
        missing = _missing_tools(result.stdout or "")
        if not missing:
            ui.warn(f"soong: {role} 首次失败，串行重试一次（AIDL 的生成目录会互相踩）")
            result = _ninja(tree, ninja_file, targets, env, log_path, 1)
            if result.returncode == 0:
                return
            raise GlovesError(
                f"soong 构建失败: {role}（日志 {log_path}）\n{command.tail(log_path)}"
            )
        _resolve_tools(tree, missing, env, log_path, ui, jobs)
        ui.task(
            f"soong: 补上 {'、'.join(path.rsplit('/', 1)[-1] for path in missing)} "
            f"后重试（{attempt + 1}/{RETRIES}）"
        )
    raise GlovesError(f"soong 构建重试 {RETRIES} 次仍失败: {role}（日志 {log_path}）")


def _ninja(
    tree: Path, ninja_file: Path, targets: list[str], env: dict[str, str], log_path: Path, jobs: int
) -> subprocess.CompletedProcess:
    argv = [str(tree / NINJA), "-f", str(ninja_file), f"-j{jobs}", *targets]
    with log_path.open("a", encoding="utf-8") as log:
        log.write(f"$ {' '.join(argv)}\n")
        log.flush()
        result = subprocess.run(
            argv,
            cwd=tree,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        log.write(result.stdout)
    return result


MISSING_RE = re.compile(r"ninja: error: '([^']*out/host/linux-x86/bin/[^']*)'")


def _missing_tools(output: str) -> list[str]:
    """从 ninja 的报错里读出缺失的 host 工具，一次能报出多条。"""
    return sorted(set(MISSING_RE.findall(output)))


def _resolve_tools(
    tree: Path, missing: list[str], env: dict[str, str], log_path: Path, ui: Ui, jobs: int
) -> None:
    """把一轮里缺的 host 工具按 ninja 文件分组，各编译一遍再统一装进 ``bin/``。

    逐个补齐时每次都要回溯整批依赖：一个 Rust 工具背后是 rustc 与整串 crate，
    icu 一类也要重跑一遍，一轮一两分钟。按目标一次编译完成，代价只有一遍。
    """
    groups: dict[Path, list[tuple[str, str, str]]] = {}
    prebuilts: list[tuple[str, str, str]] = []
    jars: list[tuple[str, str]] = []
    jar_targets: set[str] = set()
    for path_in_bin in missing:
        name = path_in_bin.rsplit("/", 1)[-1]
        spec = _tool_spec(tree, name)
        if spec is None:
            raise GlovesError(f"找不到 host 工具 {name} 的构建规则（ninja 要 {path_in_bin}）")
        kind, path = spec
        if kind == "prebuilt":
            prebuilts.append((name, path, path_in_bin))
            continue
        if kind == "jarbin":
            target = _ninja_path(tree, path)
            jars.append((name, target))
            jar_targets.add(target)
            groups.setdefault(tree / PATCHED_NINJA, []).append((name, target, path_in_bin))
            continue
        ninja_file = {
            "soong": tree / PATCHED_NINJA,
            "fragment": tree / PATCHED_NINJA,
            "bootstrap": tree / BOOT_NINJA,
        }[kind]
        groups.setdefault(ninja_file, []).append((name, _ninja_path(tree, path), path_in_bin))
    for ninja_file, items in groups.items():
        _build(
            tree,
            ninja_file,
            [target for _, target, _ in items],
            env,
            log_path,
            ui,
            jobs,
            "host/" + "、".join(name for name, _, _ in items),
        )
        for _name, target, path_in_bin in items:
            if target in jar_targets:
                continue
            _install_tool(tree, target, path_in_bin)
    for name, jar in jars:
        _install_jar_tool(tree, jar, name)
    for name, path, path_in_bin in prebuilts:
        _install_tool(tree, path, path_in_bin)
        ui.task(f"soong: 补预编译的 {name}")
    installed = [path_in_bin for _, _, path_in_bin in sum(groups.values(), [])]
    _resolve_host_libs(tree, installed, env, log_path, ui, jobs)


def _missing_libs(binary: Path) -> list[str]:
    """用 ldd 找运行时缺失的动态库：RUNPATH 已计入，系统库不会误报。"""
    result = subprocess.run(["ldd", str(binary)], capture_output=True, text=True, check=False)
    missing = [
        line.split()[0]
        for line in result.stdout.splitlines()
        if "not found" in line and line.split()
    ]
    return sorted(set(missing))


def _lib_spec(tree: Path, lib: str) -> str | None:
    """找 host 动态库的构建规则：soong 的共享库在 ``linux_glibc_x86_64_shared`` 下。"""
    escaped = re.escape(lib)
    for pattern in (
        rf"[^ :]*/linux_glibc_x86_64_shared/{escaped}: ",
        rf"[^ :]*/linux_glibc_x86_64/{escaped}: ",
        rf"[^ :]*/host/linux-x86/lib64/{escaped}: ",
    ):
        hit = _rg_first(tree, pattern)
        if hit:
            return hit.rstrip().removesuffix(":")
    return None


def _resolve_host_libs(
    tree: Path, binaries: list[str], env: dict[str, str], log_path: Path, ui: Ui, jobs: int
) -> None:
    """把 host 工具缺失的动态库编译完成并放进 ``out/host/linux-x86/lib64``。

    工具的 RUNPATH 是 ``$ORIGIN/../lib64``，但跳过 kati 时 soong 只编译目标模块，
    工具自己的动态依赖（``libprotobuf-cpp-full.so`` 一类）不会写入那里，运行时
    报 ``error while loading shared libraries``。库自己还有依赖（例如
    ``libprotobuf-cpp-full.so`` 要 ``libz-host.so``），因此要查询到闭包为止。
    """
    _host_libcxx(tree, ui)
    lib64 = tree / HOST_LIB64
    roots = [str(tree / binary) for binary in binaries]
    copied: list[str] = []
    for _round in range(RETRIES):
        targets: dict[str, str] = {}
        for path in [*roots, *copied]:
            if not Path(path).is_file():
                continue
            for lib in _missing_libs(Path(path)):
                if lib in targets or (lib64 / lib).exists():
                    continue
                target = _lib_spec(tree, lib)
                if target is None:
                    raise GlovesError(f"找不到 host 库 {lib} 的构建规则（{path} 需要它）")
                targets[lib] = _ninja_path(tree, target)
        if not targets:
            return
        _build(
            tree,
            tree / PATCHED_NINJA,
            list(targets.values()),
            env,
            log_path,
            ui,
            jobs,
            "host/libs",
        )
        lib64.mkdir(parents=True, exist_ok=True)
        for lib, target in targets.items():
            shutil.copyfile(tree / target, lib64 / lib)
            copied.append(str(lib64 / lib))
            ui.task(f"soong: 补 host 库 {lib}")
    raise GlovesError(f"host 库依赖链 {RETRIES} 轮仍未补齐")


def _install_jar_tool(tree: Path, jar: str, name: str) -> None:
    """把 java 工具装成 ``bin/<名>`` 与 ``framework/<名>.jar``。

    启动脚本是树里的 ``jar-wrapper.sh``，它先在同级目录找 jar，再退到
    ``../framework``；这两步就对应 soong ``InstallExecutable`` 的两个落点。
    """
    framework = tree / "out/host/linux-x86/framework"
    framework.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(tree / jar, framework / f"{name}.jar")
    wrapper = tree / "build/soong/scripts/jar-wrapper.sh"
    if not wrapper.is_file():
        raise GlovesError(f"缺少 java 启动脚本: {wrapper}")
    destination = tree / HOST_BIN / name
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(wrapper, destination)
    destination.chmod(0o755)


def _install_tool(tree: Path, source: str, path_in_bin: str) -> None:
    """复制到 ninja 需要的位置并设置可执行位：``copyfile`` 不保留权限。"""
    destination = tree / path_in_bin
    origin = tree / source
    if origin != destination:
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(origin, destination)
    destination.chmod(0o755)


def _prebuild_host_tools(tree: Path, stage_dir: Path, ui: Ui, jobs: int) -> None:
    """编译单元开始之前补齐 host 工具与它们的动态库。"""
    env = {**os.environ, "OUT_DIR": "out"}
    log_path = stage_dir / "log" / "host-tools.log"
    missing: list[str] = []
    names: list[str] = []
    present: list[str] = []
    for name in HOST_TOOLS:
        path = tree / HOST_BIN / name
        if path.is_file():
            present.append(str(path))
        else:
            missing.append(str(path))
            names.append(name)
    if missing:
        ui.task(f"soong: 预编 host 工具 {'、'.join(names)}")
        _patched_ninja(tree, ui)
        _resolve_tools(tree, missing, env, log_path, ui, jobs)
    _resolve_host_libs(tree, present, env, log_path, ui, jobs)


def _ninja_path(tree: Path, path: str) -> str:
    """把 ninja 目标写成整树分析那次生成的写法。

    图里的写法跟着 ``--out`` 走（见 ``_regen()``），ninja 只认相同写法：写成相对的
    目标在绝对图里报 ``unknown target``，反之也一样。没有变量文件时（单元测试的
    假树）按相对形式处理，与分片里默认的写法一致。
    """
    if _out_form(tree):
        return path if path.startswith("/") else str(tree / path.removeprefix("./"))
    if path.startswith("/"):
        return str(Path(path).relative_to(tree))
    return path.removeprefix("./")


def _tool_spec(tree: Path, name: str) -> tuple[str, str] | None:
    """按名字查找 host 工具的来源：分片目标、testcases、bootstrap 或预编译文件。

    ``testcases/<工具>/<工具>`` 是 ``build/make/tools`` 一类的 host 工具落点：完整
    构建时 kati 会把它们链接进 ``bin/``，跳过 kati 时需要自行补齐这一段。
    """
    escaped = re.escape(name)
    for pattern, kind in (
        (rf"[^ :]*/linux_glibc_x86_64/{escaped}: ", "fragment"),
        (rf"[^ :]*/host/linux-x86/bin/{escaped}: ", "fragment"),
        (rf"[^ :]*/bin/{escaped}: ", "fragment"),
        (rf"[^ :]*/testcases/{escaped}/{escaped}: ", "soong"),
        (rf"[^ :]*/{escaped}/linux_glibc_common/combined/{escaped}\.jar: ", "jarbin"),
    ):
        hit = _rg_first(tree, pattern)
        if hit:
            return kind, hit.rstrip().removesuffix(":")
    bootstrap = tree / BOOT_NINJA
    if bootstrap.is_file():
        head = f"build {tree / HOST_BIN / name}: "
        if head.encode() in bootstrap.read_bytes():
            return "bootstrap", str(tree / HOST_BIN / name)
    prebuilt = tree / "prebuilts" / "build-tools" / "linux-x86" / "bin" / name
    if prebuilt.is_file():
        return "prebuilt", str(prebuilt.relative_to(tree))
    return None


def _rg_first(tree: Path, pattern: str) -> str | None:
    files = _soong_files(tree)
    if not files:
        return None
    result = subprocess.run(
        ["rg", "--no-filename", "-o", "-m1", "-e", pattern, *files],
        capture_output=True,
        text=True,
        cwd=tree,
        check=False,
    )
    if result.returncode not in (0, 1):
        raise GlovesError(f"搜索 ninja 分片失败: {result.stderr.strip()}")
    line = result.stdout.strip().splitlines()
    return line[0] if line else None


def _soong_files(tree: Path) -> list[str]:
    """参与搜索的 ninja 文件：主图与各分片。主图里有 host 工具一类的顶层规则。"""
    directory = tree / "out" / "soong"
    main = directory / "build.aosp_arm64.ninja"
    files = sorted(directory.glob("build.aosp_arm64.*.ninja"))
    return [str(path) for path in ([main] if main.is_file() else []) + files]


def _locate(tree: Path, target: str, name: str) -> Path:
    """ninja 目标写成绝对路径或相对树根两种，都归一到实际文件。"""
    path = Path(target)
    candidates = [path] if path.is_absolute() else [tree / path]
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise GlovesError(f"模块 {name} 的构建目标未产出文件: {target}")
