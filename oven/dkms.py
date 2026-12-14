# SPDX-License-Identifier: GPL-3.0-or-later
"""dkms 构建单元：树外模块按 dkms.conf 交叉编译，源码与模块分两处交付。

Linux 侧不再自行编译内核，板级差异改为树外模块。包目录只放 ``dkms.conf``、``Makefile``
与取源清单，驱动源码在每轮构建时从内核源码原料里取出：板级补丁仍是唯一来源，仓库里
只保留一份驱动代码，发行版内核升版时也只改内核原料的版本与补丁。

编译对内核原料的构建树进行。那棵树由发行版 rootfs 的 ``.config``、``Module.symvers``
与 ``localversion`` 文件准备成 ``modules_prepare`` 形态，版本串与导出符号因此与设备上
运行的内核一致；头文件包本身只作设备侧 DKMS 重编的依赖，不参与主机侧编译。

产物分两份：``artifacts/<角色>/modules`` 是交叉编译出的 ``.ko``，装入
``/usr/lib/modules/<版本>/updates/dkms/``；``artifacts/<角色>/source`` 是清掉编译中间物
的包源码，装入 ``/usr/src/<包名>-<版本>/``，供设备侧在内核升版后重编。
"""

from __future__ import annotations

import shutil
from pathlib import Path

from gloves import command, place
from gloves.digest import tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars
from gloves.ui import Ui

from . import crumb as crumb_mod

# 包目录里的三个固定文件名
CONF = "dkms.conf"
MAKEFILE = "Makefile"
SOURCES = "sources"
# 内核原料的构建树准备完成的判据，由 ``make modules_prepare`` 写出
KDIR_MARKER = Path("include/config/kernel.release")
# 编译中间物：包源码入库与入镜像之前按这些模式清掉
PRODUCTS = ("*.o", "*.ko", "*.cmd", ".*.cmd", "*.mod", "*.mod.c", "modules.order", "Module.symvers")
# 树外构建不经过内核的 Kconfig 与 Makefile 注册，补丁里的登记段与绑定文档随排除项跳过。
# 包自己的 Makefile 就是构建入口，登记段在树外构建中不参与任何步骤。
# 模式按 git apply 的 pathspec 语义写：`*` 不跨目录、`**` 跨目录。
PATCH_EXCLUDES = ("*.yaml", "**/Kconfig", "**/Makefile")


def declared(recipe: Recipe) -> dict[str, dict]:
    """校验并返回各原料的 dkms 段，按角色索引。

    跨原料的两条约束在这里检查：被引用的内核角色须存在，且不能是自身。
    """
    units: dict[str, dict] = {}
    ingredient = recipe.inputs.get("ingredient") or {}
    for role, spec in ingredient.items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict) or "dkms" not in build:
            continue
        block = _check_block(str(role), build["dkms"])
        kernel = str(block["kernel"])
        if kernel == role:
            raise RecipeError(f"ingredient/{role} 的 build.dkms.kernel 不能指向自身")
        if kernel not in ingredient:
            raise RecipeError(f"ingredient/{role} 的 build.dkms.kernel 指向未声明的原料: {kernel}")
        units[str(role)] = block
    return units


def _check_block(role: str, block: object) -> dict:
    """dkms 段的静态字段：内核角色、补丁列表与缓存开关。"""
    if not isinstance(block, dict):
        raise RecipeError(f"ingredient/{role} 的 build.dkms 须为映射")
    kernel = block.get("kernel")
    if not isinstance(kernel, str) or not kernel:
        raise RecipeError(f"ingredient/{role} 的 build.dkms.kernel 须写成原料角色名")
    patches = block.get("patches", [])
    if isinstance(patches, str):
        patches = [patches]
    if not isinstance(patches, list) or not all(isinstance(item, str) and item for item in patches):
        raise RecipeError(f"ingredient/{role} 的 build.dkms.patches 须为路径列表")
    return {**block, "patches": patches}


def build(
    layout: Layout,
    recipe: Recipe,
    role: str,
    spec: dict,
    source: Path,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
    env: dict[str, str],
) -> list[dict]:
    """铺设源码、叠加补丁、交叉编译，产物写入 ``mix/artifacts/<角色>/``。"""
    kernel = str(spec["kernel"])
    env = _kernel_env(recipe, kernel, env, jobs)
    kdir = stage_dir / "build" / kernel
    release = _release_of(kdir, role)
    kernel_src = (
        crumb_mod.stage_dir(layout, recipe.name, "prepare")
        / "src"
        / kernel
        / recipe.ingredient_version(kernel)
    )
    if not kernel_src.is_dir():
        raise GlovesError(f"内核源码缺失: {kernel_src}")

    tree = stage_dir / "build" / role
    if tree.exists():
        shutil.rmtree(tree)
    tree.mkdir(parents=True)
    # 先铺设从内核源码取来的驱动源码，再铺设包目录：包目录里的 Makefile 与清单优先，
    # 镜像源码树的包因此可以用自己的 Makefile 覆盖上游那份
    _stage_sources(role, kernel_src, tree, source / SOURCES)
    place.place_tree(source, tree)
    _require_files(role, tree)
    package, version = _conf_values(tree, role)

    _apply_patches(recipe, role, spec, tree, stage_dir, ui)

    log_path = stage_dir / "log" / f"{role}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("", encoding="utf-8")
    ui.debug(f"树外模块编译 {package}/{version}，模块头 {kdir}")
    command.run(
        ["make", "-C", str(kdir), f"M={tree}", f"-j{jobs}", "modules"],
        cwd=tree,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"树外模块编译失败: {package}/{version}",
        label=f"树外模块 {package}/{version}",
    )

    modules = sorted(tree.rglob("*.ko"))
    if not modules:
        raise GlovesError(f"编译完成但没有产出 .ko: {package}/{version}（日志 {log_path}）")

    return _collect(role, tree, modules, package, version, release, stage_dir, ui)


def _kernel_env(recipe: Recipe, kernel: str, env: dict[str, str], jobs: int) -> dict[str, str]:
    """继承内核原料的编译环境。

    树外模块与内核是同一个目标架构，``ARCH`` 与 ``CROSS_COMPILE`` 写在内核单元的
    ``build.env`` 里。这两项缺席时 kbuild 静默改用宿主 gcc 与宿主头文件目录，
    直到编译阶段才以缺 ``asm/compiler.h`` 一类错误暴露。
    """
    spec = recipe.inputs["ingredient"][kernel]
    inherited = (spec.get("build") or {}).get("env") or {}
    merged = {str(key): expand_vars(recipe, str(value), jobs) for key, value in inherited.items()}
    merged.update(env)
    return merged


def _release_of(kdir: Path, role: str) -> str:
    """内核原料构建树里的版本串，即设备上 ``uname -r`` 的值。"""
    marker = kdir / KDIR_MARKER
    if not marker.is_file():
        raise GlovesError(
            f"内核原料的构建树未准备完成（缺 {marker}），"
            f"ingredient/{role} 的 build.dkms 依赖它的 modules_prepare 目标"
        )
    release = marker.read_text(encoding="utf-8").strip()
    if not release:
        raise GlovesError(f"{marker} 内容为空，模块头版本无从确定")
    return release


def _require_files(role: str, tree: Path) -> None:
    for name in (CONF, MAKEFILE):
        if not (tree / name).is_file():
            raise RecipeError(f"ingredient/{role} 的包目录缺 {name}: {tree}")


def _conf_values(tree: Path, role: str) -> tuple[str, str]:
    """按 shell 求值读取 dkms.conf 的包名与版本。

    dkms.conf 本身是 shell 赋值文件，交给 ``sh`` 求值比自写一份解析器更贴近 DKMS 的
    行为；两个值都是字面量，构建期变量在这里求值为空也不影响结果。
    """
    out = command.capture(
        ["sh", "-c", f'. ./{CONF} && printf "%s\\n%s\\n" "$PACKAGE_NAME" "$PACKAGE_VERSION"'],
        cwd=tree,
    )
    package, _, version = out.partition("\n")
    package = package.strip()
    version = version.strip()
    if not package or not version:
        raise RecipeError(f"ingredient/{role} 的 {CONF} 缺 PACKAGE_NAME 或 PACKAGE_VERSION")
    return package, version


def read_manifest(path: Path) -> list[tuple[str, str]]:
    """读取源清单：每行 ``<内核源码树里的路径> <包内落点>``，``#`` 之后是注释。

    落点写 ``.`` 表示按原路径复制到包根，目录与文件都按整棵复制；写别的路径时照写，
    因此镜像源码树路径的包（msm、音频）与平铺的包用同一份清单格式。
    """
    if not path.is_file():
        return []
    entries: list[tuple[str, str]] = []
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) != 2:
            raise RecipeError(f"{path}:{number} 须写成「源码路径 落点」两列: {line!r}")
        entries.append((parts[0], parts[1]))
    return entries


def _stage_sources(role: str, kernel_src: Path, tree: Path, manifest: Path) -> None:
    """按清单从内核源码树获取源码，落点按清单填写。"""
    for relative, target in read_manifest(manifest):
        origin = kernel_src / relative
        if not origin.exists():
            raise GlovesError(f"ingredient/{role} 的取源清单指向内核源码里不存在的路径: {relative}")
        destination = tree if target == "." else tree / target
        if origin.is_dir():
            place.place_tree(origin, destination)
        else:
            destination.parent.mkdir(parents=True, exist_ok=True)
            place.place_file(origin, destination)


def _apply_patches(
    recipe: Recipe,
    role: str,
    spec: dict,
    tree: Path,
    stage_dir: Path,
    ui: Ui,
) -> None:
    """把板级补丁叠加在获取的源码上：补丁仍是驱动改动的唯一来源。"""
    log_path = stage_dir / "log" / f"{role}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    for pattern in spec.get("patches", []):
        matches = sorted(recipe.path.parent.glob(str(pattern)))
        if not matches:
            raise RecipeError(f"补丁模式无匹配: {pattern}（相对 {recipe.path.parent}）")
        for patch in matches:
            command.run(
                [
                    "git",
                    "apply",
                    "-p1",
                    "--whitespace=nowarn",
                    *[f"--exclude={pattern}" for pattern in PATCH_EXCLUDES],
                    str(patch),
                ],
                cwd=tree,
                env=None,
                log_path=log_path,
                ui=ui,
                failure=f"补丁应用失败: {patch.name} → ingredient/{role}",
                label=f"git apply {patch.name} → {role}",
            )


def _collect(
    role: str,
    tree: Path,
    modules: list[Path],
    package: str,
    version: str,
    release: str,
    stage_dir: Path,
    ui: Ui,
) -> list[dict]:
    """整理成两份产物：模块目录与包源码目录。"""
    target = stage_dir / "artifacts" / role
    if target.exists():
        shutil.rmtree(target)
    module_dir = target / "modules" / "lib" / "modules" / release / "updates" / "dkms"
    module_dir.mkdir(parents=True)
    for module in modules:
        place.place_file(module, module_dir / module.name)
    source_dir = target / "source" / f"{package}-{version}"
    place.place_tree(tree, source_dir)
    _strip_products(source_dir)

    ui.info(
        f"树外包 {package}/{version}：{len(modules)} 个模块，"
        f"{len([item for item in source_dir.rglob('*') if item.is_file()])} 个源码文件，"
        f"模块 {release}"
    )
    return [
        {
            "ingredient": role,
            "path": f"artifacts/{role}/modules",
            "tree": tree_digest(target / "modules", content=True),
            "modules": len(modules),
            "release": release,
        },
        {
            "ingredient": role,
            "path": f"artifacts/{role}/source",
            "tree": tree_digest(source_dir, content=True),
            "package": package,
            "version": version,
            "release": release,
        },
    ]


def _strip_products(tree: Path) -> None:
    """清除编译中间物：目标机只需要源码，``.o`` 与 ``.ko`` 在这棵树之外。"""
    for pattern in PRODUCTS:
        for path in tree.rglob(pattern):
            if path.is_file():
                path.unlink()
