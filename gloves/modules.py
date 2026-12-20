# SPDX-License-Identifier: GPL-3.0-or-later
"""配方模块：读取 ``<配方>/<模块根>/<id>/module.yaml`` 并合并进配方。

模块把单元的实现、构建声明与 vendor 伴随材料收在同一目录。加载后，模块成为
``inputs.ingredient`` 的一个角色，伴随材料的清单与文件并入 ``vendor`` 段；配方文本
只保留不属于模块的公共材料。模块目录自身的排布由这里解释，路径一律相对模块目录书写。

模块根按配方用途分开：内核基座配方使用 ``modules/`` 存放自编树外模块，共享内核模块基座
按内核系列分 ``ACK/`` 与 ``Linux/`` 两个独立模块根，Android 配方在配方根下分 ``hal/`` 与
``service/``，前者面向系统，后者面向用户。内核模块根与系统模块根不能在同一配方混用，
``modules/`` 也只能单独出现。

内核模块单元导入后成为消费配方的原料角色，由消费配方针对自身内核构建树编译；其它单元
只提供伴随文件与外部产物根，不重复编译。

模块内的文件不按设备路径分层：文件在模块目录里的落点由 ``module.yaml`` 的相对路径
给出，进 vendor 分区后的路径由条目的 ``to`` 字段给出。目录结构固定为 ``src/`` 实现、
``files/`` 附带文件、``selinux/`` 策略片段与根目录的清单。
"""

from __future__ import annotations

import os
import re
from dataclasses import dataclass
from pathlib import Path

import yaml

from .errors import RecipeError

MODULE_SCHEMA = 1
MODULE_ROOTS = ("modules", "hal", "service")
KERNEL_FAMILY_ROOTS = ("ACK", "Linux")
SYSTEM_ROOTS = ("hal", "service")
ALL_ROOTS = (*MODULE_ROOTS, *KERNEL_FAMILY_ROOTS)
MODULE_FILE = "module.yaml"
GENERATION_DIR = "gen"
TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
MODULE_TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+@-]*$")
GENERATION_TOKEN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
KINDS = ("hal", "app", "overlay", "kernel", "files")
INTERFACE_KINDS = ("aidl", "hidl", "kmi")
INGREDIENT_KEYS = (
    "source",
    "path",
    "url",
    "ref",
    "sha256",
    "hash",
    "patches",
    "submodules",
    "prebuilt",
    "build",
)
META_KEYS = (
    "schema",
    "name",
    "version",
    "kind",
    "description",
    "depends",
    "load_order",
    "interfaces",
    "firmware",
    "vendor",
    "generations",
)
VARIANT_FIXED_KEYS = ("schema", "name", "generations")
VENDOR_KEYS = ("lists", "files", "selinux", "links")
SELINUX_KEYS = ("sepolicy", "file_contexts")
FILE_CONTEXTS_TARGET = "etc/selinux/vendor_file_contexts"


@dataclass(frozen=True)
class Module:
    """一个已校验的模块；``path`` 是模块目录的绝对路径，``origin`` 是提供它的依赖配方。"""

    name: str
    version: str
    kind: str
    path: Path
    data: dict
    origin: str | None = None
    unit: str = ""
    generation: str | None = None
    variant: Path | None = None

    def resolve(self, relative: str) -> Path:
        """代际变体优先解析相对路径，缺项回落到单元根。"""
        path = Path(relative)
        if path.is_absolute():
            raise RecipeError(f"模块 {self.name} 的路径须为相对路径: {relative!r}")
        root = self.path.resolve()
        resolved = (root / path).resolve()
        if resolved != root and root not in resolved.parents:
            raise RecipeError(f"模块 {self.name} 的路径越出模块目录: {relative!r}")
        if self.variant is not None:
            override = (self.variant.resolve() / path).resolve()
            if (override == root or root in override.parents) and override.exists():
                return override
        return resolved


def load(
    root: Path,
    recipe_dir: Path,
    imports: list[tuple[str, Path, str | None, list[str] | None]] | None = None,
    sdk: str | None = None,
) -> list[Module]:
    """读取配方自己的模块与从依赖配方导入的模块，返回按依赖与加载顺序排好的列表。

    自己目录下的模块参与构建，成为 ``inputs.ingredient`` 的角色；从依赖配方导入的内核
    模块同样成为原料角色并由消费配方编译，其它导入模块只提供伴随文件与外部产物根。
    配方没有模块根且没有导入项时返回空表。
    """
    modules = _load_dir(root, recipe_dir, None)
    own = {module.name for module in modules}
    for origin, dependency, selected, selection in imports or []:
        roots = _roots(dependency, selected)
        if not roots:
            raise RecipeError(f"modules 导入的配方 {origin} 缺少模块目录")
        available = _load_dir(root, dependency, origin, selected)
        chosen = _select(origin, available, selection, sdk)
        modules.extend(module for module in chosen if module.name not in own)
    return _ordered(modules)


def _select(
    origin: str,
    available: list[Module],
    selection: list[str] | None,
    sdk: str | None,
) -> list[Module]:
    """按配方选择列表筛选依赖配方的模块；代际模块须显式写明，裸名按平台 SDK 回落。"""
    if selection is None:
        if any(module.generation for module in available):
            raise RecipeError(f"modules 导入 {origin} 时须逐项列出代际模块")
        return available
    by_name = {module.name: module for module in available}
    by_unit: dict[str, list[Module]] = {}
    for module in available:
        by_unit.setdefault(module.unit or module.name, []).append(module)
    selected: list[Module] = []
    seen: set[str] = set()
    for selector in selection:
        module = _resolve_selector(origin, selector, by_name, by_unit, sdk)
        if module.name in seen:
            raise RecipeError(f"modules 的 {origin} 选择重复: {module.name}")
        seen.add(module.name)
        selected.append(module)
    return selected


def _resolve_selector(
    origin: str,
    selector: str,
    by_name: dict[str, Module],
    by_unit: dict[str, list[Module]],
    sdk: str | None,
) -> Module:
    if "@" in selector:
        module = by_name.get(selector)
        if module is None:
            raise RecipeError(f"modules 的 {origin} 里没有模块 {selector}")
        return module
    direct = by_name.get(selector)
    if direct is not None and direct.generation is None:
        return direct
    candidates = by_unit.get(selector, [])
    if not candidates:
        raise RecipeError(f"modules 的 {origin} 里没有模块 {selector}")
    if len(candidates) == 1:
        return candidates[0]
    if sdk is not None:
        matched = [module for module in candidates if module.generation == sdk]
        if len(matched) == 1:
            return matched[0]
    names = "、".join(sorted(module.name for module in candidates))
    raise RecipeError(f"modules 的 {origin} 模块 {selector} 有多种代际，须写明: {names}")


def _roots(recipe_dir: Path, selected: str | None = None) -> list[Path]:
    """返回配方已有的模块根，可按名称取出其中一个独立模块根。

    ``modules/`` 与 ``ACK/``、``Linux/`` 按目录名识别；``hal/`` 与 ``service/`` 允许与
    其他材料目录重名，仅当目录下存在带 ``module.yaml`` 的子目录时作为模块根。
    """
    if selected is not None and selected not in ALL_ROOTS:
        allowed = "、".join(ALL_ROOTS)
        raise RecipeError(f"模块根未知: {selected!r}，可选 {allowed}")
    found: list[Path] = []
    for name in ALL_ROOTS:
        directory = recipe_dir / name
        if not directory.is_dir():
            continue
        if name in ("modules", *KERNEL_FAMILY_ROOTS) or any(
            (child / MODULE_FILE).is_file() for child in directory.iterdir() if child.is_dir()
        ):
            found.append(directory)
    names = {directory.name for directory in found}
    if "modules" in names and len(found) > 1:
        raise RecipeError(f"配方目录 {recipe_dir} 混用 modules/ 与其它模块根")
    if names & set(SYSTEM_ROOTS) and names & {"modules", *KERNEL_FAMILY_ROOTS}:
        raise RecipeError(f"配方目录 {recipe_dir} 混用内核模块根与 hal/、service/")
    if selected is None:
        return found
    chosen = [directory for directory in found if directory.name == selected]
    if not chosen:
        raise RecipeError(f"模块根缺失: {recipe_dir / selected}")
    return chosen


def _load_dir(
    root: Path, recipe_dir: Path, origin: str | None, selected: str | None = None
) -> list[Module]:
    modules: list[Module] = []
    for directory in _roots(recipe_dir, selected):
        for child in sorted(directory.iterdir()):
            if child.name.startswith("."):
                continue
            if not child.is_dir():
                raise RecipeError(f"模块根下只能放模块目录: {child}")
            manifest = child / MODULE_FILE
            if not manifest.is_file():
                raise RecipeError(f"模块目录缺少 {MODULE_FILE}: {child}")
            modules.extend(_read_unit(root, child, manifest, origin))
    return modules


def _read_yaml(manifest: Path, require_schema: bool = True) -> dict:
    try:
        data = yaml.safe_load(manifest.read_text(encoding="utf-8"))
    except yaml.YAMLError as exc:
        raise RecipeError(f"模块卡解析失败: {manifest}: {exc}") from exc
    if not isinstance(data, dict):
        raise RecipeError(f"模块卡顶层须为映射: {manifest}")
    unknown = set(data) - set(META_KEYS) - set(INGREDIENT_KEYS)
    if unknown:
        raise RecipeError(f"模块卡含未知字段 {', '.join(sorted(unknown))}: {manifest}")
    if (require_schema or "schema" in data) and data.get("schema") != MODULE_SCHEMA:
        raise RecipeError(f"模块卡 schema 版本未知: {data.get('schema')!r}: {manifest}")
    return data


def _merge(base: dict, overlay: dict) -> dict:
    """变体覆盖按映射递归合并，列表与标量整项替换。"""
    merged = dict(base)
    for key, value in overlay.items():
        if isinstance(value, dict) and isinstance(merged.get(key), dict):
            merged[key] = _merge(merged[key], value)
        else:
            merged[key] = value
    return merged


def _read_unit(root: Path, directory: Path, manifest: Path, origin: str | None) -> list[Module]:
    data = _read_yaml(manifest)
    name = data.get("name")
    if not isinstance(name, str) or not TOKEN.match(name):
        raise RecipeError(f"module.yaml 的 name 须为单一路径分量: {name!r}: {manifest}")
    if name != directory.name:
        raise RecipeError(f"module.yaml 的 name 与目录名不一致: {name} != {directory.name}")
    generations = data.get("generations")
    gen_dir = directory / GENERATION_DIR
    if generations is None:
        if gen_dir.exists():
            raise RecipeError(
                f"模块 {name} 存在 {GENERATION_DIR}/ 但未声明 generations: {manifest}"
            )
        return [_build(root, directory, None, None, dict(data), manifest, origin)]
    if not isinstance(generations, list) or not generations:
        raise RecipeError(f"模块 {name} 的 generations 须为非空字符串列表: {manifest}")
    tokens: list[str] = []
    for generation in generations:
        if not isinstance(generation, str) or not GENERATION_TOKEN.match(generation):
            raise RecipeError(
                f"模块 {name} 的 generations 须由字母、数字与 ._+- 组成: {generation!r}: {manifest}"
            )
        tokens.append(generation)
    if len(set(tokens)) != len(tokens):
        raise RecipeError(f"模块 {name} 的 generations 含重复项: {manifest}")
    if gen_dir.exists():
        if not gen_dir.is_dir():
            raise RecipeError(f"模块 {name} 的 {GENERATION_DIR} 须为目录: {gen_dir}")
        for entry in sorted(gen_dir.iterdir()):
            if entry.name.startswith("."):
                continue
            if not entry.is_dir():
                raise RecipeError(f"模块 {name} 的 {GENERATION_DIR}/ 下只能放代际目录: {entry}")
            if entry.name not in tokens:
                raise RecipeError(f"模块 {name} 未声明代际目录 {entry.name}: {manifest}")
    modules: list[Module] = []
    for generation in tokens:
        variant = gen_dir / generation
        merged = dict(data)
        if (variant / MODULE_FILE).is_file():
            overlay = _read_yaml(variant / MODULE_FILE, require_schema=False)
            for key in VARIANT_FIXED_KEYS:
                if key not in overlay:
                    continue
                if key == "schema" and overlay[key] == MODULE_SCHEMA:
                    continue
                if key == "name" and overlay[key] == name:
                    continue
                if key == "generations" and overlay[key] == generations:
                    continue
                raise RecipeError(
                    f"模块 {name}@{generation} 的变体清单不得改写 {key}: {variant / MODULE_FILE}"
                )
            merged = _merge(data, {k: v for k, v in overlay.items() if k not in VARIANT_FIXED_KEYS})
        canonical = f"{name}@{generation}"
        merged["name"] = canonical
        if isinstance(merged.get("prebuilt"), str):
            merged["prebuilt"] = merged["prebuilt"].replace("{generation}", generation)
        variant_path = variant if variant.is_dir() else None
        modules.append(_build(root, directory, variant_path, generation, merged, manifest, origin))
    return modules


def _read(root: Path, directory: Path, manifest: Path, origin: str | None) -> list[Module]:
    return _read_unit(root, directory, manifest, origin)


def _build(
    root: Path,
    directory: Path,
    variant: Path | None,
    generation: str | None,
    data: dict,
    manifest: Path,
    origin: str | None,
) -> Module:
    name = str(data["name"])
    if not MODULE_TOKEN.match(name):
        raise RecipeError(f"模块名不合法: {name!r}: {manifest}")
    version = data.get("version")
    if not isinstance(version, str) or not version:
        raise RecipeError(
            f"模块 {name} 的 version 须写成字符串（YAML 会把 2026.10 解析成数字）: {manifest}"
        )
    if not TOKEN.match(version):
        raise RecipeError(f"模块 {name} 的 version 只能由字母、数字与 ._+- 组成: {version!r}")
    kind = data.get("kind")
    if kind not in KINDS:
        raise RecipeError(f"模块 {name} 的 kind 须为 {'、'.join(KINDS)}: {kind!r}")
    if "description" in data and not isinstance(data["description"], str):
        raise RecipeError(f"模块 {name} 的 description 须为字符串")
    _check_depends(name, data.get("depends"), manifest)
    load_order = data.get("load_order", 0)
    if isinstance(load_order, bool) or not isinstance(load_order, int):
        raise RecipeError(f"模块 {name} 的 load_order 须为整数: {load_order!r}")
    if "load_order" not in data:
        data["load_order"] = 0
    _check_interfaces(name, data.get("interfaces"), manifest)
    _check_firmware(name, data.get("firmware"), manifest)
    source = data.get("source", "local")
    if not isinstance(source, str) or not source:
        raise RecipeError(f"模块 {name} 的 source 须为非空字符串: {source!r}")
    data["source"] = source
    if source == "local":
        _check_local_path(root, name, directory, variant, data)
    _check_vendor(name, directory, variant, data.get("vendor"))
    return Module(
        name=name,
        version=version,
        kind=kind,
        path=directory.resolve(),
        data=data,
        origin=origin,
        unit=name.split("@", 1)[0],
        generation=generation,
        variant=variant.resolve() if variant is not None else None,
    )


def _check_local_path(
    root: Path, name: str, directory: Path, variant: Path | None, data: dict
) -> None:
    declared = data.get("path")
    if not isinstance(declared, str) or not declared:
        raise RecipeError(f"模块 {name} 的 local 来源缺少 path")
    source = _inside(name, directory, variant, declared, "path")
    if not source.is_dir():
        raise RecipeError(f"模块 {name} 的源码目录缺失: {source}")
    data["path"] = source.relative_to(root.resolve()).as_posix()


def _check_depends(name: str, depends: object, manifest: Path) -> None:
    if depends is None:
        return
    if not isinstance(depends, list) or not all(isinstance(item, str) for item in depends):
        raise RecipeError(f"模块 {name} 的 depends 须为模块名列表: {manifest}")
    if name in depends:
        raise RecipeError(f"模块 {name} 的 depends 不能指向自身: {manifest}")
    if len(set(depends)) != len(depends):
        raise RecipeError(f"模块 {name} 的 depends 含重复项: {manifest}")
    for item in depends:
        if not MODULE_TOKEN.match(item):
            raise RecipeError(f"模块 {name} 的依赖名不合法: {item!r}")


def _check_interfaces(name: str, interfaces: object, manifest: Path) -> None:
    if interfaces is None:
        return
    if not isinstance(interfaces, list):
        raise RecipeError(f"模块 {name} 的 interfaces 须为列表: {manifest}")
    for index, item in enumerate(interfaces):
        where = f"模块 {name} 的 interfaces[{index}]"
        if not isinstance(item, dict):
            raise RecipeError(f"{where} 须为映射")
        unknown = set(item) - {"kind", "name", "version"}
        if unknown:
            raise RecipeError(f"{where} 含未知字段 {', '.join(sorted(unknown))}")
        if item.get("kind") not in INTERFACE_KINDS:
            raise RecipeError(f"{where} 的 kind 须为 {'、'.join(INTERFACE_KINDS)}")
        if not isinstance(item.get("name"), str) or not item["name"]:
            raise RecipeError(f"{where} 缺少 name")
        version = item.get("version")
        if version is not None and (
            isinstance(version, bool) or not isinstance(version, str | int)
        ):
            raise RecipeError(f"{where} 的 version 须为字符串或整数")
        if isinstance(version, int) and version < 0:
            raise RecipeError(f"{where} 的 version 不能为负数")


def _check_firmware(name: str, firmware: object, manifest: Path) -> None:
    if firmware is None:
        return
    if not isinstance(firmware, list) or not all(
        isinstance(item, str) and item for item in firmware
    ):
        raise RecipeError(f"模块 {name} 的 firmware 须为路径列表: {manifest}")


def _check_vendor(name: str, directory: Path, variant: Path | None, vendor: object) -> None:
    if vendor is None:
        return
    if not isinstance(vendor, dict):
        raise RecipeError(f"模块 {name} 的 vendor 须为映射")
    unknown = set(vendor) - set(VENDOR_KEYS)
    if unknown:
        raise RecipeError(f"模块 {name} 的 vendor 含未知字段 {', '.join(sorted(unknown))}")
    lists = vendor.get("lists") or []
    if not isinstance(lists, list):
        raise RecipeError(f"模块 {name} 的 vendor.lists 须为列表")
    for index, entry in enumerate(lists):
        where = f"模块 {name} 的 vendor.lists[{index}]"
        if isinstance(entry, str):
            path = _inside(name, directory, variant, entry, "vendor.lists")
            if not path.is_file():
                raise RecipeError(f"{where} 的清单缺失: {path}")
            continue
        if not isinstance(entry, dict) or set(entry) - {"list", "roots"}:
            raise RecipeError(f"{where} 须为路径或 {{list, roots}} 映射")
        listed = entry.get("list")
        if not isinstance(listed, str) or not listed:
            raise RecipeError(f"{where} 缺少 list")
        path = _inside(name, directory, variant, listed, "vendor.lists")
        if not path.is_file():
            raise RecipeError(f"{where} 的清单缺失: {path}")
        roots = entry.get("roots")
        if roots is not None and (
            not isinstance(roots, list) or not all(isinstance(root, str) and root for root in roots)
        ):
            raise RecipeError(f"{where} 的 roots 须为非空字符串列表")
    files = vendor.get("files") or []
    if not isinstance(files, list):
        raise RecipeError(f"模块 {name} 的 vendor.files 须为列表")
    for index, entry in enumerate(files):
        where = f"模块 {name} 的 vendor.files[{index}]"
        if not isinstance(entry, dict) or set(entry) - {"from", "to", "label"}:
            raise RecipeError(f"{where} 须为 {{from, to, label}} 映射")
        for key in ("from", "to", "label"):
            if not isinstance(entry.get(key), str) or not entry[key]:
                raise RecipeError(f"{where} 缺少 {key}")
        path = _inside(name, directory, variant, entry["from"], "vendor.files")
        if not path.is_file():
            raise RecipeError(f"{where} 的源文件缺失: {path}")
    links = vendor.get("links") or []
    if not isinstance(links, list):
        raise RecipeError(f"模块 {name} 的 vendor.links 须为列表")
    for index, entry in enumerate(links):
        where = f"模块 {name} 的 vendor.links[{index}]"
        if not isinstance(entry, dict) or set(entry) - {"to", "target", "label"}:
            raise RecipeError(f"{where} 须为 {{to, target, label}} 映射")
        for key in ("to", "target"):
            if not isinstance(entry.get(key), str) or not entry[key]:
                raise RecipeError(f"{where} 缺少 {key}")
    selinux = vendor.get("selinux")
    if selinux is None:
        return
    if not isinstance(selinux, dict):
        raise RecipeError(f"模块 {name} 的 vendor.selinux 须为映射")
    unknown = set(selinux) - set(SELINUX_KEYS)
    if unknown:
        raise RecipeError(f"模块 {name} 的 vendor.selinux 含未知字段 {', '.join(sorted(unknown))}")
    for key in SELINUX_KEYS:
        value = selinux.get(key)
        if value is None:
            continue
        if not isinstance(value, str) or not value:
            raise RecipeError(f"模块 {name} 的 vendor.selinux.{key} 须为路径")
        path = _inside(name, directory, variant, value, f"vendor.selinux.{key}")
        if not path.is_file():
            raise RecipeError(f"模块 {name} 的 vendor.selinux.{key} 缺失: {path}")


def _inside(name: str, directory: Path, variant: Path | None, relative: str, field: str) -> Path:
    """模块内引用只能指向模块目录之内，防止配方路径随模块漂移。"""
    path = Path(relative)
    if path.is_absolute():
        raise RecipeError(f"模块 {name} 的 {field} 须为相对路径: {relative!r}")
    root = directory.resolve()
    resolved = (root / path).resolve()
    if resolved != root and root not in resolved.parents:
        raise RecipeError(f"模块 {name} 的 {field} 越出模块目录: {relative!r}")
    if variant is not None:
        override = (variant.resolve() / path).resolve()
        if (override == root or root in override.parents) and override.exists():
            return override
    return resolved


def _ordered(modules: list[Module]) -> list[Module]:
    """按依赖优先排序，同一层按 load_order 与名称决定稳定顺序。"""
    by_name = {module.name: module for module in modules}
    if len(by_name) != len(modules):
        raise RecipeError("模块目录下存在同名模块")
    ordered: list[Module] = []
    done: set[str] = set()
    active: list[str] = []

    def visit(name: str) -> None:
        if name in done:
            return
        if name in active:
            cycle = " → ".join([*active[active.index(name) :], name])
            raise RecipeError(f"模块依赖成环: {cycle}")
        module = by_name.get(name)
        if module is None:
            raise RecipeError(f"模块依赖未声明: {name}")
        active.append(name)
        for dependency in module.data.get("depends") or []:
            target = dependency
            if (
                target not in by_name
                and module.generation
                and f"{dependency}@{module.generation}" in by_name
            ):
                target = f"{dependency}@{module.generation}"
            if target not in by_name:
                raise RecipeError(f"模块 {name} 依赖的模块不存在: {dependency}")
            visit(target)
        active.pop()
        done.add(name)
        ordered.append(module)

    for module in sorted(modules, key=lambda item: (item.data["load_order"], item.name)):
        visit(module.name)
    return ordered


def merge(recipe_dir: Path, data: dict, modules: list[Module], hal: str = "source") -> None:
    """把模块并入配方数据：原料角色与 vendor 伴随材料。"""
    if not modules:
        return
    inputs = data.get("inputs")
    if not isinstance(inputs, dict):
        raise RecipeError("配方缺少 inputs 映射，无法并入模块")
    ingredient = inputs.get("ingredient")
    if ingredient is None:
        ingredient = {}
        inputs["ingredient"] = ingredient
    if not isinstance(ingredient, dict):
        raise RecipeError("inputs.ingredient 须为映射")
    vendor = data.get("vendor")
    build_vendor = vendor is not None or bool(data.get("slices"))
    if vendor is None and build_vendor:
        vendor = {}
        data["vendor"] = vendor
    if vendor is not None and not isinstance(vendor, dict):
        raise RecipeError("vendor 须为映射，无法并入模块伴随材料")
    roots: dict = {}
    lists: list = []
    files: list = []
    links: list = []
    if build_vendor:
        assert vendor is not None
        raw_roots = vendor.get("roots")
        if raw_roots is None:
            raw_roots = {}
            vendor["roots"] = raw_roots
        if not isinstance(raw_roots, dict):
            raise RecipeError("vendor.roots 须为映射")
        roots = raw_roots
        raw_lists = vendor.get("lists")
        if raw_lists is None:
            raw_lists = []
            vendor["lists"] = raw_lists
        if not isinstance(raw_lists, list):
            raise RecipeError("vendor.lists 须为列表")
        lists = raw_lists
        raw_files = vendor.get("files")
        if raw_files is None:
            raw_files = []
            vendor["files"] = raw_files
        if not isinstance(raw_files, list):
            raise RecipeError("vendor.files 须为列表")
        files = raw_files
        raw_links = vendor.get("links")
        if raw_links is None:
            raw_links = []
            vendor["links"] = raw_links
        if not isinstance(raw_links, list):
            raise RecipeError("vendor.links 须为列表")
        links = raw_links

    for module in modules:
        if module.name in ingredient:
            raise RecipeError(f"模块 {module.name} 与配方 inputs.ingredient 的角色重名")
        if module.origin is None or module.kind == "kernel":
            ingredient[module.name] = _ingredient(module, recipe_dir)

    if not build_vendor:
        return
    for module in modules:
        attached = module.data.get("vendor") or {}
        rel = Path(os.path.relpath(module.path, recipe_dir.resolve())).as_posix()
        root_name = f"{module.name}-root"
        files_name = f"{module.name}-files"
        if module.origin is not None and hal == "prebuilt" and module.data.get("prebuilt"):
            artifact = str(module.data["prebuilt"])
        elif module.origin is None:
            artifact = f"@artifacts/{module.name}"
        else:
            artifact = f"@artifacts:{module.origin}@/{module.name}"
        _add_root(roots, root_name, artifact)
        default_roots = [root_name]
        module_files = module.path / "files"
        if module_files.is_dir():
            _add_root(roots, files_name, f"{rel}/files")
            default_roots.append(files_name)
        for entry in attached.get("lists") or []:
            declared = entry if isinstance(entry, str) else entry["list"]
            listed = _recipe_relative(module, recipe_dir, declared)
            chosen = entry.get("roots") if isinstance(entry, dict) else None
            chosen_roots = list(chosen) if chosen else list(default_roots)
            for name in chosen_roots:
                if name not in roots:
                    raise RecipeError(
                        f"模块 {module.name} 的 vendor 清单引用未声明的来源根: {name}"
                    )
            lists.append({"list": listed, "roots": chosen_roots})
        for entry in attached.get("files") or []:
            files.append(
                {
                    "from": _recipe_relative(module, recipe_dir, entry["from"]),
                    "to": entry["to"],
                    "label": entry["label"],
                }
            )
        for entry in attached.get("links") or []:
            links.append(dict(entry))
        selinux = attached.get("selinux") or {}
        contexts = selinux.get("file_contexts")
        if contexts:
            files.append(
                {
                    "from": _recipe_relative(module, recipe_dir, contexts),
                    "to": FILE_CONTEXTS_TARGET,
                    "label": "vendor_configs_file",
                    "append": True,
                }
            )


def _recipe_relative(module: Module, recipe_dir: Path, relative: str) -> str:
    actual = module.resolve(relative)
    return Path(os.path.relpath(actual, recipe_dir.resolve())).as_posix()


def _ingredient(module: Module, recipe_dir: Path) -> dict:
    spec: dict = {"version": module.version}
    for key in INGREDIENT_KEYS:
        if key in module.data:
            spec[key] = module.data[key]
    if "source" not in spec:
        spec["source"] = "local"
    build = spec.get("build")
    if isinstance(build, dict) and isinstance(build.get("script"), str):
        script = build["script"]
        if not Path(script).is_absolute():
            local = module.resolve(script)
            if local.is_file():
                rel = Path(os.path.relpath(local, recipe_dir.resolve())).as_posix()
                spec["build"] = {**build, "script": rel}
    return spec


def _add_root(roots: dict, name: str, value: str) -> None:
    existing = roots.get(name)
    if existing is not None and existing != value:
        raise RecipeError(f"vendor.roots.{name} 与模块自动登记的来源根冲突: {existing} != {value}")
    roots[name] = value
