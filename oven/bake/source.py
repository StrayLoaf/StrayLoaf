# SPDX-License-Identifier: GPL-3.0-or-later
"""打包源定位：占位符展开、切片与原料引用、ramdisk 与 super 成员的指向解析。

配方里的来源字段有多种写法（配方目录内的相对位置、``@rootfs``、``@slice:``、
``@ingredient:``、``file:``、``@ramdisk@``），在这里统一换成绝对路径，打包各分支只面对
``Path``；``@键`` 形式的格式名也按交互结果解析。
"""

from __future__ import annotations

from pathlib import Path

from gloves.errors import GlovesError, NotAvailable, RecipeError
from gloves.layout import Layout
from gloves.recipe import SLICE_FORMATS, Recipe
from oven import crumb as crumb_mod
from oven import ramdisk as ramdisk_mod


def expand(layout: Layout, recipe: Recipe, text: str) -> str:
    """展开打包期的占位符：产物目录、阶段目录、跨配方产物与设备标识。"""
    text = crumb_mod.external_artifacts(layout, recipe, text)
    mix = crumb_mod.stage_dir(layout, recipe.name, "mix")
    prepare = crumb_mod.stage_dir(layout, recipe.name, "prepare")
    return (
        text.replace("@artifacts@", str(mix / "artifacts"))
        .replace("@vendor@", str(mix / "vendor"))
        .replace("@mix@", str(mix))
        .replace("@prepare@", str(prepare / "src"))
        .replace("@recipe@", recipe.name)
        .replace("@device@", recipe.device)
        .replace("@system@", recipe.system)
    )


def resolve(recipe: Recipe, relative: str, what: str) -> Path:
    path = (recipe.path.parent / relative).expanduser()
    if not path.exists():
        raise RecipeError(f"{what}缺失: {path}")
    return path.resolve()


def is_ramdisk_ref(text: str) -> bool:
    """``@ramdisk@`` 与 ``@ramdisk:lz4``：字节全由 ramdisk 段决定。"""
    return text == "@ramdisk@" or text.startswith(ramdisk_mod.REFERENCE)


def ramdisk_payload(layout: Layout, recipe: Recipe, mode: str | None = None) -> Path:
    """``@ramdisk@``：bake 合成的 ramdisk 归档，供 fit、boot 与 vendor_boot 直接引用。

    形态缺省为 ramdisk 段的 ``compress``。位置直接算出而不读 bake crumb：crumb 在阶段
    末尾才写，切片执行时还读不到它。
    """
    spec = ramdisk_mod.declared(recipe)
    if spec is None:
        raise GlovesError("配方未声明 ramdisk 段，@ramdisk@ 无可用产物")
    mode = mode or str(spec.get("compress", ramdisk_mod.DEFAULT_COMPRESS))
    if mode not in ramdisk_mod.COMPRESS_SUFFIX:
        raise RecipeError(
            f"ramdisk 压缩形态未知: {mode!r}，可选 {', '.join(ramdisk_mod.COMPRESS_SUFFIX)}"
        )
    path = (
        crumb_mod.stage_dir(layout, recipe.name, "bake")
        / f"ramdisk.cpio{ramdisk_mod.COMPRESS_SUFFIX[mode]}"
    )
    if not path.is_file():
        raise GlovesError(f"ramdisk 归档缺失: {path}，先执行 bake 阶段合成")
    return path


def material_path(layout: Layout, recipe: Recipe, relative: str) -> Path:
    """材料定位：先查 ``pantry/<设备>/``，再查仓库根。"""
    candidate = layout.pantry / recipe.device / relative
    return candidate if candidate.exists() else layout.root / relative


def source_path(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    key: str = "source",
    built: dict[str, Path] | None = None,
) -> Path:
    """打包源单文件：切片 payload、原料目录、pantry 材料或配方目录内的相对位置。"""
    declared = spec.get(key)
    name = spec.get("name", "?")
    if not declared:
        raise RecipeError(f"slice {name} 缺少 {key}")
    text = expand(layout, recipe, str(declared))
    if is_ramdisk_ref(text):
        mode = (
            text[len(ramdisk_mod.REFERENCE) :] if text.startswith(ramdisk_mod.REFERENCE) else None
        )
        return ramdisk_payload(layout, recipe, mode)
    if text.startswith("@slice:"):
        return built_payload(text, name, key, built)
    if text.startswith("@ingredient:"):
        role, _, member = text[len("@ingredient:") :].partition("/")
        if role not in (recipe.inputs.get("ingredient") or {}):
            raise RecipeError(f"slice {name} 引用的原料未声明: {role}")
        base = (
            crumb_mod.stage_dir(layout, recipe.name, "prepare")
            / "src"
            / role
            / recipe.ingredient_version(role)
        )
        path = base / member if member else base
    elif text.startswith("file:"):
        path = material_path(layout, recipe, text[len("file:") :])
    elif text.startswith("/"):
        # 跨配方产物标记展开成绝对路径，直接使用
        path = Path(text)
    elif text.startswith("@"):
        raise NotAvailable(f"slice {name} 的 {key} {declared!r} 尚未接入")
    else:
        path = recipe.path.parent / text
    if not path.exists():
        raise RecipeError(f"slice {name} 的 {key} 缺失: {path}")
    return path.resolve()


def source_paths(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    key: str,
    built: dict[str, Path] | None = None,
) -> list[Path]:
    """多值来源字段：``dtb`` 一类按声明顺序读一串，单值写法同样接受。"""
    declared = spec.get(key)
    if not isinstance(declared, list):
        return [source_path(layout, recipe, spec, key, built=built)]
    return [
        source_path(layout, recipe, {"name": spec.get("name"), key: item}, key, built=built)
        for item in declared
    ]


def source_dir(layout: Layout, recipe: Recipe, spec: dict) -> Path:
    """打包源目录：``@rootfs`` 指 mix 组装的根文件系统，``file:``/``dir:`` 指 pantry 材料，
    其余按配方目录解析。
    """
    declared = spec.get("source")
    if not declared:
        raise RecipeError(f"slice {spec.get('name')} 缺少 source 目录")
    if str(declared) == "@rootfs":
        directory = crumb_mod.stage_dir(layout, recipe.name, "mix") / "rootfs"
        if not directory.is_dir():
            raise GlovesError(f"rootfs 目录缺失: {directory}，先执行 mix 阶段")
        return directory
    text = expand(layout, recipe, str(declared))
    # 引导介质一类的原料整棵树由 pantry 提供，形状与单文件材料相同，定位规则共用一处
    if text.startswith(("file:", "dir:")):
        _, _, argument = text.partition(":")
        directory = material_path(layout, recipe, argument)
        if not directory.is_dir():
            raise RecipeError(f"slice {spec.get('name')} 的 source 不是目录: {directory}")
        return directory.resolve()
    return resolve(recipe, text, "打包源目录")


def format_of(spec: dict, answers: dict) -> str:
    """解析 slice 格式，``@键`` 从交互结果中读数。"""
    name = str(spec.get("name", "?"))
    declared = str(spec.get("format", ""))
    if declared.startswith("@"):
        key = declared[1:]
        if key not in answers:
            raise RecipeError(f"slice {name} 的格式 {declared} 没有对应的交互结果，先执行 mix 阶段")
        declared = str(answers[key])
    if declared not in SLICE_FORMATS:
        raise NotAvailable(
            f"slice {name} 的格式 {declared!r} 尚未接入，可选：{', '.join(SLICE_FORMATS)}"
        )
    return declared


def chain_payload(text: str, name: str, built: dict[str, Path]) -> Path:
    """vbmeta 的 chain 按槽位对称解析：``vbmeta_a`` 的 ``@slice:boot`` 为 ``boot_a``。

    槽位只在 slices 段写一次，chain 里的后缀由槽位推出；同名的未展开片排在槽位片之后。
    """
    target = text[len("@slice:") :]
    slot = name[-2:] if name.endswith(("_a", "_b")) else ""
    candidates = [f"{target}{slot}", target] if slot else [target]
    for candidate in candidates:
        if candidate in built:
            return built[candidate]
    raise RecipeError(
        f"slice {name} 的 chain 引用的切片尚未产出: {text}（已产出 {', '.join(sorted(built))}）"
    )


def built_payload(text: str, name: str, key: str, built: dict[str, Path] | None) -> Path:
    """``@slice:<名>``：引用本次构建已产出的 payload。"""
    target = text[len("@slice:") :]
    if not built:
        raise RecipeError(f"slice {name} 的 {key} {text!r} 需要先产出被引用的切片")
    if target in built:
        return built[target]
    raise RecipeError(
        f"slice {name} 的 {key} 引用的切片尚未产出: {target}（已产出 {', '.join(sorted(built))}）"
    )
