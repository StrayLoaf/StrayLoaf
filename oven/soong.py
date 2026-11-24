# SPDX-License-Identifier: GPL-3.0-or-later
"""soong 构建单元：在 AOSP 树里按 soong 的 ninja 只编指定模块。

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

from . import aosp, prebuilt
from . import crumb as crumb_mod

# soong 的产物目录与 ninja 文件位置：与 AOSP 的 lunch aosp_arm64 一一对应
SOONG_VARIABLES = Path("out/soong/soong.aosp_arm64.variables")
SOONG_NINJA = "out/soong/build.aosp_arm64.ninja"
PATCHED_NINJA = "out/soong/build.patched.ninja"
BOOT_NINJA = "out/soong/bootstrap.ninja"
NINJA = Path("prebuilts/build-tools/linux-x86/bin/ninja")
HOST_BIN = Path("out/host/linux-x86/bin")
INTERMEDIATES = "out/soong/.intermediates"
# 只加载 soong 的 ninja 时缺 highmem_pool 的定义，补一条同名的空池声明
POOL_HEADER = "pool highmem_pool\n  depth = 2\n"
# 补齐 host 工具时的重试上限：缺一个补一个，一轮补不齐说明另有原因
RETRIES = 10
# soong_build 的环境：GOGC 只决定 GC 频率，峰值上限由 GOMEMLIMIT 给出；soong_ui 用
# ``env -i`` 拉起 soong_build，GOGC 传不进去，这里直接给它环境
SOONG_ENV = {"GOGC": "30", "GOMEMLIMIT": "8GiB", "GOMAXPROCS": "4"}
# 补 host 工具时能识别的几种来源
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
        # 两条途径并存：现场编译与预制需同时声明，--hal 才可从中选择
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

    树动辄上百 GB，逐文件算指纹不现实；``build_date.txt`` 由 soong 每次全量构建更新，
    ``soong.aosp_arm64.variables`` 记着 lunch 的数值。选 ``prebuilt`` 时不碰树，算预制目录的
    内容。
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
        # 同一棵树、同一批模块、同一条途径：换途径后旧产物不能当这一轮的输入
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
    """编一个 soong 构建单元，产物落 ``mix/artifacts/<角色>/``。"""
    tree = tree_path(recipe, spec, ui)
    _require_lunch(tree)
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
        # 落点决定权限：bin/ 下的服务可执行，库与配置不可执行（与 e2fsdroid 的
        # fs_config 表一致，镜像里的权限由路径重写，这里只保证镜像外可读）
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

    ``sources`` 省略时整棵树铺进 ``stage``；写成空列表时一份不铺，直接编 AOSP 树里已有的模块。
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
    """单文件同步：内容相同的不碰时间戳，内容不同或缺失时复制并更新时间。"""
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
    # 阶段目录自己声明的模块只能在阶段目录下找：树里可能还留着别处同名模块的
    # 旧目标（同一份源码曾铺在另一个暂存路径），不限范围会编出旧代码再拷进产物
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
    for name, to in modules.items():
        hits = _grep_targets(tree, name, to, stage, scoped=name in local)
        if not hits:
            missing.add(name)
            continue
        found[name] = _choose_target(name, to, hits)
    return found, missing


def _grep_targets(tree: Path, name: str, to: str, stage: str | None, scoped: bool) -> list[str]:
    """按模块名搜 ninja 分片，优先 vendor 变体的直接产出。

    ``ninja -t targets all`` 在 2.7 GB 的图上要几分钟，内存吃紧时还会返回空结果；
    直接读文件比它快得多。一个模块在 soong 里有 AOSP 与 vendor 两个变体、还有
    ``before_final_validations`` 与 ``unstripped`` 一类中间产物，先按 vendor 变体的
    直接产出精确搜一次，再泛指一遍其余目标。``scoped`` 为真时只认阶段目录下的
    目标，不退回整棵树。
    """
    shards = sorted((tree / "out" / "soong").glob("build.aosp_arm64.*.ninja"))
    if not shards:
        raise GlovesError(f"soong 的 ninja 分片缺失: {tree / 'out' / 'soong'}")
    escaped = re.escape(name)
    prefix = r"out/soong/\.intermediates"
    variant = (
        "android_vendor_arm64_armv8-a_shared"
        if to.endswith(".so")
        else ("android_vendor_arm64_armv8-a")
    )
    suffix = r"\.so" if to.endswith(".so") else ""
    scopes = ([re.escape(stage)] if stage else []) + ([] if scoped else [None])
    for scope in scopes:
        head = f"{prefix}/{scope}" if scope else prefix
        middle = f"{escaped}/[^ :]+/{escaped}"
        # 不限定 stage 时，模块目录前面还隔着若干层 AOSP 路径
        lead = "" if scope else "[^ :]*/"
        exact = rf"{head}/{lead}{escaped}/{variant}/{escaped}{suffix}:"
        loose = rf"{head}/{middle}(?:\.so)?:" if scope else rf"{head}/{lead}{middle}(?:\.so)?:"
        hits = _rg(tree, shards, exact) + _rg(tree, shards, loose)
        if hits:
            return hits
    return []


def _rg(tree: Path, shards: list[Path], pattern: str) -> list[str]:
    result = subprocess.run(
        # 每个文件截出前几条：同一个模块有 AOSP 与 vendor 两个变体，还有
        # before_final_validations 一类中间产物，只看前几条会挑到不合适的那一份
        ["rg", "--no-filename", "-o", "-m16", "-e", pattern, *map(str, shards)],
        capture_output=True,
        text=True,
        cwd=tree,
        check=False,
    )
    if result.returncode not in (0, 1):
        raise GlovesError(f"搜索 ninja 分片失败: {result.stderr.strip()}")
    hits = [line.rstrip().removesuffix(":") for line in result.stdout.splitlines() if line]
    # 分片里的目标写成绝对路径，主 ninja 写成相对路径；ninja 只认绝对的那种
    return [hit if hit.startswith("/") else str(tree / hit.removeprefix("./")) for hit in hits]


def _choose_target(name: str, to: str, hits: list[str]) -> str:
    """挑要装的那一份：优先 vendor 变体，共享库为 ``_shared``。

    同一模块在 soong 里可能有多个变体（AOSP 与 vendor、静态与共享），还会有
    ``before_final_validations`` 一类中间产物；只认「文件名就是模块名」的那些，
    再按 vendor 与 ``_shared`` 收窄。
    """
    wanted = f"{name}.so" if to.endswith(".so") else name
    pool = [
        hit
        for hit in hits
        if hit.rstrip(":").split("/")[-1] == wanted
        and "/before_final_validations/" not in hit
        and "/unstripped/" not in hit
    ] or hits
    vendor = [hit for hit in pool if "android_vendor_arm64_armv8-a" in hit]
    pool = vendor or pool
    if to.endswith(".so"):
        shared = [hit for hit in pool if hit.rstrip(":").split("/")[-2].endswith("_shared")]
        pool = shared or pool
    else:
        direct = [hit for hit in pool if not hit.rstrip(":").split("/")[-2].endswith("_static")]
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
    """重新分析整树，生成 soong 的 ninja。"""
    binary = _soong_build(tree)
    ui.task("soong: 整树分析（几分钟）")
    argv = [
        str(binary),
        "--top",
        str(tree),
        "--soong_out",
        str(tree / "out" / "soong"),
        "--out",
        str(tree / "out"),
        "--soong_variables",
        str(tree / SOONG_VARIABLES),
        "-o",
        str(tree / SOONG_NINJA),
        "--kati_suffix",
        "-aosp_arm64",
        "--kati_enabled",
        "-l",
        str(tree / "out" / ".module_paths" / "Android.bp.list"),
        "--available_env",
        str(tree / "out" / "soong" / "soong.environment.available"),
        "--used_env",
        str(tree / "out" / "soong" / "soong.environment.used.aosp_arm64.build"),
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
        missing = _missing_tool(result.stdout or "")
        if missing is None:
            ui.warn(f"soong: {role} 首次失败，串行重试一次（AIDL 的生成目录会互相踩）")
            result = _ninja(tree, ninja_file, targets, env, log_path, 1)
            if result.returncode == 0:
                return
            raise GlovesError(
                f"soong 构建失败: {role}（日志 {log_path}）\n{command.tail(log_path)}"
            )
        _resolve_tool(tree, missing, env, log_path, ui)
        ui.task(f"soong: 补上 {missing} 后重试（{attempt + 1}/{RETRIES}）")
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


def _missing_tool(output: str) -> str | None:
    """从 ninja 的报错里读出缺失的 host 工具的树内路径。"""
    match = MISSING_RE.search(output)
    return match.group(1) if match else None


def _resolve_tool(tree: Path, missing: str, env: dict[str, str], log_path: Path, ui: Ui) -> None:
    """找到缺失 host 工具的构建规则，编出来拷到 ninja 要的位置。"""
    name = missing.rsplit("/", 1)[-1]
    spec = _tool_spec(tree, name)
    if spec is None:
        raise GlovesError(f"找不到 host 工具 {name} 的构建规则（ninja 要 {missing}）")
    kind, path = spec
    if kind == "prebuilt":
        destination = tree / missing
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(tree / path, destination)
        _make_host_tool(destination)
        ui.task(f"soong: 补预编译的 {name}")
        return
    ninja_file = {
        "soong": tree / PATCHED_NINJA,
        "fragment": tree / PATCHED_NINJA,
        "bootstrap": tree / BOOT_NINJA,
    }[kind]
    target = _absolute(tree, path)
    _build(tree, ninja_file, [target], env, log_path, ui, 1, f"host/{name}")
    destination = tree / missing
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(target, destination)
    _make_host_tool(destination)


def _make_host_tool(path: Path) -> None:
    """host 工具需可执行：``copyfile`` 不保留权限位，ninja 会报「权限不够」。"""
    path.chmod(0o755)


def _absolute(tree: Path, path: str) -> str:
    """ninja 的目标要绝对路径：分片里的规则按绝对路径登记。"""
    return path if path.startswith("/") else str(tree / path.removeprefix("./"))


def _tool_spec(tree: Path, name: str) -> tuple[str, str] | None:
    """按名字找 host 工具的来源：分片目标、testcases、bootstrap 或预编译文件。

    ``testcases/<工具>/<工具>`` 是 ``build/make/tools`` 一类的 host 工具落点：完整
    构建时 kati 会把它们链进 ``bin/``，跳过 kati 时要自己补这一段。
    """
    escaped = re.escape(name)
    for pattern, kind in (
        (rf"^build [^ :]*/linux_glibc_x86_64/{escaped}: ", "fragment"),
        (rf"^build [^ :]*/host/linux-x86/bin/{escaped}: ", "fragment"),
        (rf"^build [^ :]*/bin/{escaped}: ", "fragment"),
        (rf"^build [^ :]*/testcases/{escaped}/{escaped}: ", "soong"),
    ):
        hit = _rg_first(tree, pattern)
        if hit:
            return kind, hit.removeprefix("build ").rstrip().removesuffix(":")
    bootstrap = tree / BOOT_NINJA
    if bootstrap.is_file():
        pattern = re.escape(f"build {tree / HOST_BIN / name}: ")
        if pattern.encode() in bootstrap.read_bytes():
            return "bootstrap", str(tree / HOST_BIN / name)
    prebuilt = tree / "prebuilts" / "build-tools" / "linux-x86" / "bin" / name
    if prebuilt.is_file():
        return "prebuilt", str(prebuilt.relative_to(tree))
    return None


def _rg_first(tree: Path, pattern: str) -> str | None:
    result = subprocess.run(
        ["rg", "--no-filename", "-o", "-m1", "-e", pattern, *_soong_files(tree)],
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
