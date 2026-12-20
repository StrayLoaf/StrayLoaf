# SPDX-License-Identifier: GPL-3.0-or-later
"""vendor 段：把分散的切片来源组装成一棵 /vendor 树，并生成标签映射。

``file_contexts`` 与 ``labels`` 出自同一份声明；权限与属主由 e2fsdroid 按 libcutils 的
fs_config 表决定。
"""

from __future__ import annotations

import json
import os
import re
import shutil
from pathlib import Path

from gloves import pantry
from gloves.digest import sha256_bytes, sha256_file, tree_digest
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe
from gloves.ui import Ui

from . import crumb as crumb_mod
from . import prebuilt as prebuilt_mod

BASE_CONTEXTS = (
    ("/vendor", "vendor_file"),
    ("/vendor(/.*)?", "vendor_file"),
    ("/vendor/etc(/.*)?", "vendor_configs_file"),
)
MOUNT = "/vendor"
RELATIVE_RE = re.compile(r"^[A-Za-z0-9_@./+-]+/?$")
METACHARS = re.compile(r"([][\\.^$*+?(){}|])")


def declared(recipe: Recipe) -> dict | None:
    """校验并返回 vendor 段；未声明时返回 None。"""
    spec = recipe.data.get("vendor")
    if spec is None:
        return None
    if not isinstance(spec, dict):
        raise RecipeError("vendor 段须为映射")
    mount = spec.get("mount", MOUNT)
    if mount != MOUNT:
        raise RecipeError(f"vendor.mount 只能是 {MOUNT}（基础标签来自 vendor 策略）")
    roots = spec.get("roots") or {}
    if not isinstance(roots, dict):
        raise RecipeError("vendor.roots 须为「名字: 目录」映射")
    for name, value in roots.items():
        if not isinstance(value, str) or not value:
            raise RecipeError(f"vendor.roots.{name} 须为非空路径")
    for key in ("lists", "files", "trees", "links", "globs"):
        entries = spec.get(key) or []
        if not isinstance(entries, list):
            raise RecipeError(f"vendor.{key} 须为列表")
        for entry in entries:
            if not isinstance(entry, dict):
                raise RecipeError(f"vendor.{key} 的条目须为映射")
            if key == "files" and "append" in entry and not isinstance(entry["append"], bool):
                raise RecipeError(f"vendor.files 的 append 须为布尔值: {entry.get('append')!r}")
    return spec


def inputs(layout: Layout, recipe: Recipe, ui: Ui) -> list[dict]:
    """vendor 段消费的内容：来源根、清单、单文件与整树。

    来源根按整棵树算指纹：清单只挑其中一部分，根的增删同样可能改变挑到的内容。本阶段自己
    产出的根（``@artifacts/<角色>``）不计入输入，其内容已在 ``output`` 指纹里；选
    ``prebuilt`` 时那个根在 pantry 里，照常计入。
    """
    spec = declared(recipe)
    if spec is None:
        return []
    stage = crumb_mod.stage_dir(layout, recipe.name, "mix")
    entries = [
        {
            "path": "recipe/vendor",
            "sha256": sha256_bytes(json.dumps(spec, sort_keys=True).encode()),
        }
    ]
    referenced = _referenced_roots(spec)
    for name, value in (spec.get("roots") or {}).items():
        if referenced is not None and name not in referenced:
            continue
        root = _by_prefix(layout, recipe, value)
        if _produced_here(root, stage):
            continue
        if not root.is_dir():
            raise RecipeError(f"vendor.roots.{name} 不是目录: {root}")
        entries.append(crumb_mod.tree_input(root, label=f"vendor/root/{name}", content=True))
    for entry in spec.get("lists") or []:
        manifest = _path(layout, recipe, entry, "list")
        entries.append(
            crumb_mod.material_input(manifest, label=f"vendor/list/{manifest.name}", kind="lines")
        )
    for entry in spec.get("files") or []:
        source = _by_prefix(layout, recipe, _field(entry, "from", "files"))
        if _produced_here(source, stage):
            continue
        if not source.is_file():
            raise RecipeError(f"vendor.files 的源文件缺失: {source}")
        entries.append(crumb_mod.file_input(source, label=f"vendor/file/{source.name}"))
    for entry in spec.get("trees") or []:
        for source in _tree_sources(layout, recipe, entry):
            if _produced_here(source, stage):
                continue
            entries.append(
                crumb_mod.tree_input(source, label=f"vendor/tree/{source.name}", content=True)
            )
        if entry.get("list"):
            manifest = _path(layout, recipe, entry, "list")
            entries.append(
                crumb_mod.material_input(
                    manifest, label=f"vendor/tree/list/{manifest.name}", kind="lines"
                )
            )
    for entry in spec.get("globs") or []:
        source = _by_prefix(layout, recipe, _field(entry, "from", "globs"))
        if _produced_here(source, stage):
            continue
        entries.append(
            crumb_mod.tree_input(source, label=f"vendor/glob/{source.name}", content=True)
        )
    ui.debug(f"vendor 输入 {len(entries)} 项")
    return entries


def _referenced_roots(spec: dict) -> set[str] | None:
    """清单实际会读取的来源根；有任一清单省略 roots 时返回 None，表示全部参与。"""
    used: set[str] = set()
    for entry in spec.get("lists") or []:
        chosen = entry.get("roots")
        if not chosen:
            return None
        used.update(str(name) for name in chosen)
    return used


def assemble(layout: Layout, recipe: Recipe, ui: Ui) -> dict:
    """组装目录树并生成映射文件，返回 mix crumb 里的记录。"""
    spec = declared(recipe)
    if spec is None:
        raise RecipeError("配方未声明 vendor 段")
    out = crumb_mod.stage_dir(layout, recipe.name, "mix") / "vendor"
    tree = out / "tree"
    if out.exists():
        shutil.rmtree(out)
    tree.mkdir(parents=True)

    roots = {
        name: _by_prefix(layout, recipe, value) for name, value in (spec.get("roots") or {}).items()
    }
    labels: dict[str, str] = {}
    for entry in spec.get("lists") or []:
        _read_list(layout, recipe, tree, roots, entry, labels)
    for entry in spec.get("files") or []:
        source = _by_prefix(layout, recipe, _field(entry, "from", "files"))
        relative = _relative(entry, "to", "files")
        label = _field(entry, "label", "files")
        if entry.get("append"):
            _append(source, tree, relative, label, labels)
        else:
            _put(source, tree, relative, label, labels)
    for entry in spec.get("trees") or []:
        _read_tree(layout, recipe, tree, entry, labels)
    for entry in spec.get("globs") or []:
        _read_glob(layout, recipe, tree, entry, labels)
    for entry in spec.get("links") or []:
        _put_link(tree, entry, labels)

    contexts = out / "file_contexts"
    labels_file = out / "labels"
    _write_mappings(contexts, labels_file, labels)
    files = sum(1 for path in tree.rglob("*") if path.is_file() or path.is_symlink())
    ui.task(f"vendor: {files} 个文件，{len(labels)} 条标签规则")

    return {
        "path": "vendor/tree",
        "tree": tree_digest(tree, content=True),
        "file_contexts": sha256_file(contexts),
        "labels": sha256_file(labels_file),
        "files": files,
        "rules": len(labels),
    }


def _read_list(
    layout: Layout,
    recipe: Recipe,
    tree: Path,
    roots: dict[str, Path],
    entry: dict,
    labels: dict[str, str],
) -> None:
    """读一份「路径 标签 [来源根]」清单，路径相对 vendor 分区根。

    末字符是 / 的条目是目录，按标签建出来。来源根按 ``roots`` 的顺序找，清单第三列写了
    名字时只在该根下找。
    """
    manifest = _path(layout, recipe, entry, "list")
    chosen = entry.get("roots") or list(roots)
    if not chosen:
        raise RecipeError(f"vendor.lists 的 {manifest.name} 需要至少一个来源根")
    unknown = [name for name in chosen if name not in roots]
    if unknown:
        raise RecipeError(f"vendor.lists 的 {manifest.name} 引用了未声明的来源根: {unknown}")
    for index, line in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        parts = _strip(line).split()
        if not parts:
            continue
        if len(parts) not in (2, 3):
            raise RecipeError(f"{manifest}:{index} 须为「路径 标签 [来源根]」: {line!r}")
        relative, label = parts[0], parts[1]
        tag = parts[2] if len(parts) == 3 else None
        if tag is not None and tag not in roots:
            raise RecipeError(f"{manifest}:{index} 标了未知的来源根: {tag}")
        _check_relative(relative, manifest, index)
        if relative.endswith("/"):
            (tree / relative).mkdir(parents=True, exist_ok=True)
            labels[relative.rstrip("/")] = label
            continue
        order = [tag] if tag is not None else chosen
        source = next(
            (roots[name] / relative for name in order if (roots[name] / relative).is_file()),
            None,
        )
        if source is None:
            where = "、".join(f"{name}（{roots[name]}）" for name in order)
            raise RecipeError(f"{manifest}:{index} 的 {relative} 在 {where} 下都找不到")
        _put(source, tree, relative, label, labels)


def _read_tree(
    layout: Layout, recipe: Recipe, tree: Path, entry: dict, labels: dict[str, str]
) -> None:
    """铺一棵目录：``list`` 给出相对路径清单时只用其中几项，否则整目录复制。

    ``from`` 写多个根时按同一个目标合并：单文件用第一个命中的根，目录用各根的并集。
    ramdisk 的固件分成三棵覆盖层，而 vendor 镜像里它们同处一棵 /lib/firmware，合并只能
    在这里做。清单里末字符是 / 的条目按目录递归，逐文件打标签。
    """
    sources = _tree_sources(layout, recipe, entry)
    target = _relative(entry, "to", "trees")
    label = _field(entry, "label", "trees")
    listing = entry.get("list")
    if listing is None:
        pairs = [(relative, source) for source in sources for relative in _all_files(source)]
    else:
        pairs = _expand_list(sources, _path(layout, recipe, entry, "list"))
    for relative, root in pairs:
        _put(root / relative, tree, f"{target}/{relative}", label, labels)


def _produced_here(path: Path, stage: Path) -> bool:
    """路径是否落在本阶段目录里：那里面的内容为本轮产物。"""
    try:
        path.resolve().relative_to(stage.resolve())
    except ValueError:
        return False
    return True


def _tree_sources(layout: Layout, recipe: Recipe, entry: dict) -> list[Path]:
    """``trees.from`` 的源目录列表：写一个路径或一组路径。"""
    declared = entry.get("from")
    values = declared if isinstance(declared, list) else [declared]
    if not values:
        raise RecipeError("vendor.trees 的条目缺少 from")
    sources = []
    for value in values:
        source = _by_prefix(layout, recipe, str(value))
        if not source.is_dir():
            raise RecipeError(f"vendor.trees 的 {source} 不是目录")
        sources.append(source)
    return sources


def _read_glob(
    layout: Layout, recipe: Recipe, tree: Path, entry: dict, labels: dict[str, str]
) -> None:
    """按通配符挑目录里的几个文件，文件名照旧：同名 XML 与 JSON 常按名字加载。"""
    source = _by_prefix(layout, recipe, _field(entry, "from", "globs"))
    pattern = _field(entry, "pattern", "globs")
    target = _relative(entry, "to", "globs")
    label = _field(entry, "label", "globs")
    if not source.is_dir():
        raise RecipeError(f"vendor.globs 的 {source} 不是目录")
    matches = sorted(path for path in source.glob(pattern) if path.is_file())
    if not matches:
        raise RecipeError(f"vendor.globs 在 {source} 下无匹配: {pattern}")
    for path in matches:
        _put(path, tree, f"{target}/{path.name}", label, labels)


def _expand_list(sources: list[Path], manifest: Path) -> list[tuple[str, Path]]:
    """把「路径（目录以 / 结尾）」清单展开成「相对路径与所属根」，顺序稳定。

    文件用第一个命中的根；目录用各根的并集，同名文件以先出现的根为准。
    """
    pairs: dict[str, Path] = {}
    for index, line in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        relative = _strip(line)
        if not relative:
            continue
        _check_relative(relative, manifest, index)
        if relative.endswith("/"):
            roots = [item for item in sources if (item / relative).is_dir()]
            if not roots:
                raise RecipeError(f"{manifest}:{index} 的目录在任何一个根下都不存在: {relative}")
            for root in roots:
                for name in _all_files(root / relative, prefix=relative):
                    pairs.setdefault(name, root)
            continue
        source = next((item for item in sources if (item / relative).is_file()), None)
        if source is None:
            raise RecipeError(f"{manifest}:{index} 的文件在任何一个根下都不存在: {relative}")
        pairs[relative] = source
    return list(pairs.items())


def _all_files(root: Path, prefix: str = "") -> list[str]:
    found: list[str] = []
    for path in sorted(root.rglob("*")):
        if path.is_file():
            found.append(prefix + path.relative_to(root).as_posix())
    return found


def _put_link(tree: Path, entry: dict, labels: dict[str, str]) -> None:
    target = _relative(entry, "to", "links")
    path = tree / target
    path.parent.mkdir(parents=True, exist_ok=True)
    os.symlink(_field(entry, "target", "links"), path)
    label = entry.get("label")
    if label is not None:
        labels[target] = str(label)


def _put(source: Path, tree: Path, relative: str, label: str, labels: dict[str, str]) -> None:
    if not source.is_file():
        raise RecipeError(f"vendor 声明里的源文件缺失: {source}")
    target = tree / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    target.chmod(source.stat().st_mode & 0o777)
    labels[relative] = label


def _append(source: Path, tree: Path, relative: str, label: str, labels: dict[str, str]) -> None:
    """把多个片段并成一个目标文件；先出现的条目建立目标，后续条目依次追加。"""
    if not source.is_file():
        raise RecipeError(f"vendor 声明里的源文件缺失: {source}")
    target = tree / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    data = source.read_bytes()
    if data and not data.endswith(b"\n"):
        data += b"\n"
    with target.open("ab") as handle:
        handle.write(data)
    labels[relative] = label


def _write_mappings(contexts: Path, labels_file: Path, labels: dict[str, str]) -> None:
    """写 e2fsdroid 的上下文文件与供核对用的线性表。"""
    lines = [f"{pattern} u:object_r:{label}:s0" for pattern, label in BASE_CONTEXTS]
    for relative, label in labels.items():
        lines.append(f"{MOUNT}/{_escape(relative)} u:object_r:{label}:s0")
    contexts.write_text("\n".join(lines) + "\n", encoding="utf-8")
    rows = [f"{relative}\t{label}" for relative, label in labels.items()]
    labels_file.write_text("\n".join(rows) + "\n", encoding="utf-8")


def _escape(text: str) -> str:
    """转义正则元字符：HAL 库名里的点号会被当成任意字符。"""
    return METACHARS.sub(r"\\\1", text)


def _strip(line: str) -> str:
    return line.split("#", 1)[0].strip()


def _check_relative(relative: str, manifest: Path, index: int) -> None:
    if not RELATIVE_RE.match(relative) or relative.startswith("/"):
        raise RecipeError(f"{manifest}:{index} 的路径不合法: {relative!r}")


def _field(entry: dict, key: str, section: str) -> str:
    value = entry.get(key)
    if not isinstance(value, str) or not value:
        raise RecipeError(f"vendor.{section} 的条目缺少 {key}")
    return value


def _relative(entry: dict, key: str, section: str) -> str:
    value = _field(entry, key, section).rstrip("/")
    _check_relative(value, Path(f"vendor.{section}"), 0)
    return value


def _path(layout: Layout, recipe: Recipe, entry: dict, key: str) -> Path:
    path = _by_prefix(layout, recipe, _field(entry, key, "lists"))
    if not path.is_file():
        raise RecipeError(f"vendor 声明引用的文件不存在: {path}")
    return path


def _expand(layout: Layout, recipe: Recipe, value: str) -> str:
    """展开阶段目录占位符，让来源可以指向同一轮 mix 产出的内容。"""
    mix = crumb_mod.stage_dir(layout, recipe.name, "mix")
    prepare = crumb_mod.stage_dir(layout, recipe.name, "prepare")
    return (
        value.replace("@artifacts", str(mix / "artifacts"))
        .replace("@mix", str(mix))
        .replace("@prepare", str(prepare / "src"))
    )


def _by_prefix(layout: Layout, recipe: Recipe, value: str) -> Path:
    """解析来源：``pantry:``、``ingredient:``，其余先当配方目录、再当 pantry 目录。

    ``@artifacts/<角色>`` 为本轮自编单元的产物根；选 ``prebuilt`` 时换成该角色的预制
    目录，vendor 段的清单与根保持原样。
    """
    if recipe.hal == "prebuilt":
        role, _, member = value[len("@artifacts/") :].partition("/")
        if value.startswith("@artifacts/") and role in recipe.prebuilt_units():
            root = prebuilt_mod.dir(layout, recipe, role)
            return root / member if member else root
    value = crumb_mod.external_artifacts(layout, recipe, value)
    value = _expand(layout, recipe, value)
    if value.startswith("pantry:"):
        return layout.pantry_dir(recipe.device) / value[len("pantry:") :]
    if value.startswith("material:"):
        key, _, sub = value[len("material:") :].partition("/")
        for base in pantry.material_roots(layout, recipe, key):
            if (base / sub).exists():
                return base / sub
        raise RecipeError(f"材料 {key} 下没有 {sub}")
    if value.startswith("ingredient:"):
        rest = value[len("ingredient:") :]
        role, _, member = rest.partition("/")
        version = recipe.ingredient_version(role)
        base = crumb_mod.stage_dir(layout, recipe.name, "prepare") / "src" / role / version
        return base / member if member else base
    candidate = recipe.path.parent / Path(value).expanduser()
    if candidate.exists():
        return candidate
    return layout.pantry_dir(recipe.device) / Path(value).expanduser()
