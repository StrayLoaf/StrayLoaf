# SPDX-License-Identifier: GPL-3.0-or-later
"""树外内核模块：按 kbuild 的 M= 方式对同一配方里的内核构建树交叉编译。

Android 侧的板级驱动从内核补丁搬到模块目录：源码与 kbuild Makefile 都在模块的
``src/`` 里，编译复用内核单元已经准备好的构建树与 ``Module.symvers``。产物先按角色
收集，再由 mix 汇总成一份可放进 vendor_dlkm 分区的模块树。
"""

from __future__ import annotations

import json
import os
import shutil
from pathlib import Path

from gloves import command, place
from gloves import signing as signing_mod
from gloves.digest import tree_digest
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars
from gloves.ui import Ui

from . import modules as modules_mod

KDIR_MARKER = Path("include/config/kernel.release")
SYMVERS = "Module.symvers"
SIGNATURE_MARKER = b"~Module signature appended~\n"
CACHE_ROOT = "kernel-module"
CACHE_SCHEMA = 1
CACHE_META = "meta.json"
CACHE_TREE = "modules"


def declared(recipe: Recipe) -> dict[str, dict]:
    """校验并返回各原料的 kbuild 段，按角色索引。"""
    ingredient = recipe.inputs.get("ingredient") or {}
    units: dict[str, dict] = {}
    for role, spec in ingredient.items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict) or "kbuild" not in build:
            continue
        block = _check_block(str(role), build["kbuild"])
        kernel = str(block["kernel"])
        if kernel == role:
            raise RecipeError(f"ingredient/{role} 的 build.kbuild.kernel 不能指向自身")
        if kernel not in ingredient:
            raise RecipeError(
                f"ingredient/{role} 的 build.kbuild.kernel 指向未声明的原料: {kernel}"
            )
        units[str(role)] = block

    for role, block in units.items():
        for extra in block.get("extra", []):
            if extra == role:
                raise RecipeError(f"ingredient/{role} 的 build.kbuild.extra 不能指向自身")
            if extra not in units:
                raise RecipeError(
                    f"ingredient/{role} 的 build.kbuild.extra 指向未声明的 kbuild 单元: {extra}"
                )
    return units


def _check_block(role: str, block: object) -> dict:
    if not isinstance(block, dict):
        raise RecipeError(f"ingredient/{role} 的 build.kbuild 须为映射")
    unknown = set(block) - {"kernel", "modules", "extra"}
    if unknown:
        raise RecipeError(
            f"ingredient/{role} 的 build.kbuild 含未知字段 {', '.join(sorted(unknown))}"
        )
    kernel = block.get("kernel")
    if not isinstance(kernel, str) or not kernel:
        raise RecipeError(f"ingredient/{role} 的 build.kbuild.kernel 须写成原料角色名")
    modules = block.get("modules", [])
    if not isinstance(modules, list) or not all(isinstance(item, str) and item for item in modules):
        raise RecipeError(f"ingredient/{role} 的 build.kbuild.modules 须为模块名列表")
    extra = block.get("extra", [])
    if not isinstance(extra, list) or not all(isinstance(item, str) and item for item in extra):
        raise RecipeError(f"ingredient/{role} 的 build.kbuild.extra 须为 kbuild 角色列表")
    return {**block, "modules": modules, "extra": extra}


def kernel_env(recipe: Recipe, kernel: str, env: dict[str, str], jobs: int) -> dict[str, str]:
    """继承内核单元的编译环境，保证 ARCH、LLVM 与工具链选项一致。"""
    spec = recipe.inputs["ingredient"][kernel]
    inherited = (spec.get("build") or {}).get("env") or {}
    merged = {str(key): expand_vars(recipe, str(value), jobs) for key, value in inherited.items()}
    merged.update(env)
    return merged


def build(
    layout: Layout,
    recipe: Recipe,
    role: str,
    block: dict,
    prepared: Path,
    stage_dir: Path,
    ui: Ui,
    jobs: int,
    env: dict[str, str],
) -> list[dict]:
    """编译单个树外模块单元，产物写入 ``mix/artifacts/<角色>/modules``。"""
    kernel = str(block["kernel"])
    kdir = stage_dir / "build" / kernel
    release = _release_of(kdir, role)
    key = _kernel_signing(layout, recipe, kernel)
    symvers = kdir / SYMVERS
    if not symvers.is_file():
        raise GlovesError(f"内核构建树缺少 {symvers}，无法编译树外模块 {role}")
    env = kernel_env(recipe, kernel, env, jobs)

    tree = stage_dir / "build" / role
    if tree.exists():
        shutil.rmtree(tree)
    place.place_tree(prepared, tree)

    extra = [str(item) for item in block.get("extra", [])]
    if extra:
        paths = [str(stage_dir / "build" / item / SYMVERS) for item in extra]
        missing = [path for path in paths if not Path(path).is_file()]
        if missing:
            raise GlovesError(f"树外模块 {role} 的依赖符号表缺失: {'、'.join(missing)}")
        env["KBUILD_EXTRA_SYMBOLS"] = " ".join(paths)

    log_path = stage_dir / "log" / f"{role}.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)
    log_path.write_text("", encoding="utf-8")
    ui.debug(f"树外模块编译 {role}，内核构建树 {kdir}")
    command.run(
        ["make", "-C", str(kdir), f"M={tree}", f"-j{jobs}", "modules"],
        cwd=tree,
        env=env,
        log_path=log_path,
        ui=ui,
        failure=f"树外模块编译失败: {role}",
        label=f"树外模块 {role}",
    )

    produced = sorted(tree.rglob("*.ko"))
    if not produced:
        raise GlovesError(f"树外模块 {role} 编译完成但没有产出 .ko（日志 {log_path}）")
    for path in produced:
        _verify_module(path, release, role)
    if key is not None:
        _sign_modules(produced, kdir, key, tree, env, log_path, role, ui)
    actual = {path.stem: path for path in produced}
    declared = [str(item) for item in block.get("modules", [])]
    lacking = [name for name in declared if name not in actual]
    if lacking:
        raise GlovesError(
            f"树外模块 {role} 缺少声明的产物: {'、'.join(lacking)}（日志 {log_path}）"
        )
    ordered = [actual[name] for name in declared if name in actual]
    ordered += [path for name, path in sorted(actual.items()) if name not in declared]

    out = stage_dir / "artifacts" / role / "modules"
    if out.exists():
        shutil.rmtree(out)
    flat = out / "lib" / "modules" / release
    flat.mkdir(parents=True)
    for path in ordered:
        place.place_file(path, flat / path.name)
    return [
        {
            "ingredient": role,
            "path": f"artifacts/{role}/modules",
            "tree": tree_digest(out, content=True),
            "release": release,
            "modules": [path.stem for path in ordered],
        }
    ]


def _kernel_signing(layout: Layout, recipe: Recipe, kernel: str) -> signing_mod.SigningKey | None:
    """内核单元声明的签名密钥；未声明时树外模块保持未签名。"""
    spec = (recipe.inputs.get("ingredient") or {}).get(kernel)
    build = spec.get("build") if isinstance(spec, dict) else None
    declared = build.get("signing_key") if isinstance(build, dict) else None
    if not isinstance(declared, str):
        return None
    return signing_mod.resolve(layout, recipe.device, declared)


def _sign_modules(
    paths: list[Path],
    kdir: Path,
    key: signing_mod.SigningKey,
    tree: Path,
    env: dict[str, str],
    log_path: Path,
    role: str,
    ui: Ui,
) -> None:
    """用内核构建树的 sign-file 与证书给全部树外模块签名并逐份复核。"""
    sign_file = kdir / "scripts" / "sign-file"
    certificate = kdir / "certs" / "signing_key.x509"
    if not sign_file.is_file():
        raise GlovesError(f"内核构建树缺少签名工具 {sign_file}，无法签名树外模块 {role}")
    if not certificate.is_file():
        raise GlovesError(f"内核构建树缺少签名证书 {certificate}，无法签名树外模块 {role}")
    for path in paths:
        command.run(
            [str(sign_file), "sha256", str(key.path), str(certificate), str(path)],
            cwd=tree,
            env=env,
            log_path=log_path,
            ui=ui,
            failure=f"树外模块签名失败: {role}/{path.name}",
            label=f"签名 {path.name}",
        )
        _verify_signature(path, key, role)


def _verify_signature(path: Path, key: signing_mod.SigningKey, role: str) -> None:
    data = path.read_bytes()[-256:]
    if SIGNATURE_MARKER not in data:
        raise GlovesError(f"树外模块缺少签名标记: {role}/{path.name}")
    signer = command.execute(["modinfo", "-F", "signer", str(path)])
    subject = command.execute(
        ["openssl", "x509", "-in", str(key.certificate), "-noout", "-subject"]
    )
    if not signer.ok or not subject.ok:
        raise GlovesError(f"模块签名核对失败: {role}/{path.name}")
    signer_text = signer.stdout.strip()
    subject_text = subject.stdout.strip()
    if not signer_text or signer_text not in subject_text:
        raise GlovesError(
            f"模块签名证书不符: {role}/{path.name} 的 signer {signer_text!r} "
            f"与证书 {subject_text!r} 不对应"
        )


def _verify_module(path: Path, release: str, role: str) -> None:
    result = command.execute(["modinfo", "-F", "vermagic", str(path)])
    if not result.ok:
        raise GlovesError(f"模块 vermagic 读取失败: {role}/{path.name}")
    vermagic = result.stdout.strip()
    if vermagic != release and not vermagic.startswith(f"{release} "):
        raise GlovesError(
            f"树外模块 vermagic 与内核版本不一致: {role}/{path.name}: {vermagic!r} "
            f"（期望 {release!r}）"
        )


def _cache_dir(layout: Layout, recipe: Recipe, role: str, release: str, digest: str) -> Path:
    """预制缓存目录：``pantry/<设备>/kernel-module/<版本>/<指纹>/<角色>``。"""
    if not release or release in {".", ".."} or "/" in release or "\\" in release:
        raise GlovesError(f"内核版本无法用作预制缓存目录名: {release!r}")
    if not digest or "/" in digest or "\\" in digest or digest in {".", ".."}:
        raise GlovesError(f"单元指纹无法用作预制缓存目录名: {digest!r}")
    return layout.pantry_dir(recipe.device) / CACHE_ROOT / release / digest / role


def restore_cache(
    layout: Layout,
    recipe: Recipe,
    role: str,
    block: dict,
    stage_dir: Path,
    digest: str,
    ui: Ui,
) -> list[dict] | None:
    """按内核版本与单元输入指纹命中 pantry 预制模块树；缺失时返回 ``None``。"""
    kernel = str(block["kernel"])
    release = _release_of(stage_dir / "build" / kernel, role)
    unit = _cache_dir(layout, recipe, role, release, digest)
    meta_path = unit / CACHE_META
    tree = unit / CACHE_TREE
    if not meta_path.is_file() or not tree.is_dir():
        return None
    try:
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise GlovesError(f"pantry 树外模块预制缓存元数据无法读取: {meta_path}: {exc}") from exc
    if not isinstance(meta, dict) or meta.get("schema") != CACHE_SCHEMA:
        raise GlovesError(f"pantry 树外模块预制缓存 schema 未知: {meta_path}")
    if meta.get("release") != release or meta.get("role") != role:
        raise GlovesError(f"pantry 树外模块预制缓存与目标不符: {unit}")
    modules = meta.get("modules")
    if not isinstance(modules, list) or not all(isinstance(item, str) and item for item in modules):
        raise GlovesError(f"pantry 树外模块预制缓存模块清单不合法: {meta_path}")
    expected = meta.get("tree")
    actual = tree_digest(tree, content=True)
    if not isinstance(expected, str) or expected != actual:
        raise GlovesError(f"pantry 树外模块预制缓存内容被改动: {unit}")
    out = stage_dir / "artifacts" / role / "modules"
    if out.exists():
        shutil.rmtree(out)
    place.place_tree(tree, out)
    ui.debug(f"命中 pantry 树外模块预制缓存 {role}: {release}/{digest[:12]}")
    return [
        {
            "ingredient": role,
            "path": f"artifacts/{role}/modules",
            "tree": expected,
            "release": release,
            "modules": [str(item) for item in modules],
        }
    ]


def store_cache(
    layout: Layout,
    recipe: Recipe,
    role: str,
    stage_dir: Path,
    records: list[dict],
    digest: str,
    ui: Ui,
) -> None:
    """把刚编译完成的模块树写入 pantry 预制缓存，供同内核版本与同输入的后续编译复用。"""
    record = next((item for item in records if item.get("ingredient") == role), None)
    if record is None:
        raise GlovesError(f"树外模块 {role} 缺少产物记录，无法写入预制缓存")
    release = str(record.get("release", ""))
    modules = [str(item) for item in record.get("modules", [])]
    unit = _cache_dir(layout, recipe, role, release, digest)
    if unit.exists():
        return
    source = stage_dir / "artifacts" / role / "modules"
    unit.parent.mkdir(parents=True, exist_ok=True)
    temporary = unit.parent / f".{role}.{os.getpid()}.tmp"
    if temporary.exists():
        shutil.rmtree(temporary)
    place.place_tree(source, temporary / CACHE_TREE)
    meta = {
        "schema": CACHE_SCHEMA,
        "release": release,
        "role": role,
        "modules": modules,
        "tree": tree_digest(temporary / CACHE_TREE, content=True),
    }
    (temporary / CACHE_META).write_text(
        json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    try:
        os.replace(temporary, unit)
    except OSError as exc:
        shutil.rmtree(temporary, ignore_errors=True)
        raise GlovesError(f"写入 pantry 树外模块预制缓存失败: {unit}: {exc}") from exc
    ui.debug(f"写入 pantry 树外模块预制缓存 {role}: {release}/{digest[:12]}")


def aggregate(
    layout: Layout,
    recipe: Recipe,
    blocks: dict[str, dict],
    stage_dir: Path,
    ui: Ui,
) -> dict | None:
    """把各 kbuild 单元的 .ko 汇总成 vendor_dlkm 使用的模块树与加载清单。"""
    root = stage_dir / "artifacts" / "dlkm" / "modules"
    if not blocks:
        if root.exists():
            shutil.rmtree(root.parent)
        return None
    if root.exists():
        shutil.rmtree(root)
    release = ""
    names: list[str] = []
    for role, block in blocks.items():
        kernel = str(block["kernel"])
        release = release or _release_of(stage_dir / "build" / kernel, role)
        source = stage_dir / "artifacts" / role / "modules" / "lib" / "modules" / release
        if not source.is_dir():
            raise GlovesError(f"树外模块产物缺失: {source}")
        flat = root / "lib" / "modules" / release
        flat.mkdir(parents=True, exist_ok=True)
        for ko in sorted(source.glob("*.ko")):
            place.place_file(ko, flat / ko.name)
        declared = [str(item) for item in block.get("modules", [])]
        names.extend(declared or [path.stem for path in sorted(source.glob("*.ko"))])

    flat = root / "lib" / "modules" / release
    _depmod(root, release, ui)
    ordered = modules_mod.closure(flat / "modules.dep", names)
    (flat / "modules.load").write_text(
        "".join(f"{Path(entry).name}\n" for entry in ordered), encoding="utf-8"
    )
    ui.info(f"vendor_dlkm: 模块 {len(ordered)} 个，内核版本 {release}")
    return {
        "ingredient": "dlkm",
        "path": "artifacts/dlkm/modules",
        "tree": tree_digest(root, content=True),
        "release": release,
        "modules": len(ordered),
    }


def _release_of(kdir: Path, role: str) -> str:
    marker = kdir / KDIR_MARKER
    if not marker.is_file():
        raise GlovesError(
            f"内核单元的构建树未完成（缺 {marker}），ingredient/{role} 的树外模块依赖它"
        )
    release = marker.read_text(encoding="utf-8").strip()
    if not release:
        raise GlovesError(f"{marker} 内容为空，模块版本无从确定")
    return release


def _depmod(root: Path, release: str, ui: Ui) -> None:
    result = command.execute(
        ["depmod", "-b", str(root), release],
        label=f"depmod {release}",
    )
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"vendor_dlkm 的 depmod 失败: {release}: {detail}")
    ui.debug(f"vendor_dlkm depmod {release}")
