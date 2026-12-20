# SPDX-License-Identifier: GPL-3.0-or-later
"""esp 表与条目：多套系统共用一块 EFI 系统分区时的几何、归属与文件清单。

ESP 上放着引导固件的启动配置、Android 的 boot.img 与 Windows 的 ``/EFI/`` 目录，每套系统
的配方各自下发自己那一份。表的归属写在引导固件那一侧的配方目录（``esp.yaml``），其余配方
用 ``depends`` 或 ``esp.table`` 引用它。

三件事在这里定下来：分区名与卷标（serve 据此定位并核对读回结果）、目录归属（两个系统写到
同一位置时在开写之前终止）、本系统的条目（写入哪些文件、来源指向哪一份）。表是文本，
不依赖任何配方烤出的 loaf；新增系统时引导固件一侧的配置因此保持不变。
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

import yaml

from .errors import RecipeError
from .layout import Layout
from .recipe import TOKEN, Recipe, load_recipe, parse_size, slice_names

SCHEMA = 1
TABLE_NAME = "esp.yaml"
MODES = ("replace", "keep", "merge")
DEFAULT_MODE = "replace"
MAX_VOLUME = 11
NAME = re.compile(r"^/(?:[A-Za-z0-9][A-Za-z0-9._+-]*/?)*$")


@dataclass(frozen=True)
class Owner:
    """一处目录（或以 ``/`` 结尾的前缀）的归属，以及登记它的系统。"""

    prefix: str
    system: str

    @property
    def is_dir(self) -> bool:
        return self.prefix.endswith("/")

    def matches(self, target: str) -> bool:
        if self.is_dir:
            return target.startswith(self.prefix)
        return target == self.prefix


@dataclass(frozen=True)
class Table:
    """esp 的规范声明：分区名、卷标、容量与目录归属。"""

    path: Path
    partition: str
    volume: str
    capacity: int
    default_mode: str
    owners: tuple[Owner, ...]

    def owner_of(self, target: str) -> Owner:
        """按最长匹配定出归属：完整文件名优先于它所在的目录。"""
        matches = [owner for owner in self.owners if owner.matches(target)]
        if not matches:
            raise RecipeError(
                f"esp 条目 {target} 没有登记归属；在 {self.path.name} 的 owners 段补一条"
            )
        return max(matches, key=lambda owner: len(owner.prefix))


@dataclass(frozen=True)
class Entry:
    """本系统要写进 esp 的一项：镜像内位置、来源与写入方式。"""

    to: str
    source: str
    mode: str

    @property
    def slice(self) -> str | None:
        """来源引用本次 loaf 的切片时返回切片名。"""
        if self.source.startswith("@slice:"):
            return self.source[len("@slice:") :]
        return None


def spec(recipe: Recipe) -> dict:
    """配方里的 esp 段，未声明时为空映射。"""
    declared = recipe.data.get("esp")
    if declared is None:
        return {}
    if not isinstance(declared, dict):
        raise RecipeError("esp 段须为映射")
    return declared


def table_path(layout: Layout, recipe: Recipe) -> Path:
    """表的落点：显式声明的 esp.table 优先，其次 depends 指向的配方，最后是本配方目录。"""
    declared = spec(recipe).get("table")
    if declared is not None:
        text = str(declared)
        candidates = [recipe.path.parent / text, layout.root / text]
        for candidate in candidates:
            if candidate.is_file():
                return candidate
        raise RecipeError(f"esp.table 指向的表缺失: {text}（先按配方目录、再按仓库根解析）")

    found: list[Path] = []
    for name in recipe.depends:
        device, _, system = name.partition("/")
        candidate = layout.recipe_dir(device, system) / TABLE_NAME
        if candidate.is_file():
            found.append(candidate)
    if len(found) > 1:
        seen = "、".join(path.parent.name for path in found)
        raise RecipeError(f"depends 里有多个配方带 {TABLE_NAME}（{seen}），用 esp.table 指定一处")
    if found:
        return found[0]

    own = recipe.path.parent / TABLE_NAME
    if own.is_file():
        return own
    raise RecipeError(
        f"配方 {recipe.name} 声明了 esp 段，但找不到 {TABLE_NAME}："
        "写 esp.table，或把 depends 指向带表的配方，或把表放在本配方目录"
    )


def load_table(layout: Layout, recipe: Recipe) -> Table:
    """读取并校验表；字段错误在这里一次报全。"""
    path = table_path(layout, recipe)
    try:
        data = yaml.safe_load(path.read_text(encoding="utf-8"))
    except yaml.YAMLError as exc:
        raise RecipeError(f"esp 表解析失败: {path}: {exc}") from exc
    if not isinstance(data, dict):
        raise RecipeError(f"esp 表顶层须为映射: {path}")
    if data.get("schema") != SCHEMA:
        raise RecipeError(f"esp 表的 schema 版本未知: {data.get('schema')!r}")

    partition = data.get("partition")
    if not isinstance(partition, str) or not TOKEN.match(partition):
        raise RecipeError(f"esp 表的 partition 须为单一路径分量: {partition!r}")
    volume = data.get("volume")
    if not isinstance(volume, str) or not volume:
        raise RecipeError(f"esp 表的 volume 须为非空串: {volume!r}")
    if len(volume.encode("utf-8")) > MAX_VOLUME:
        raise RecipeError(f"esp 表的 volume 超过 {MAX_VOLUME} 字节: {volume!r}")
    if data.get("capacity") is None:
        raise RecipeError("esp 表缺少 capacity（分区容量）")
    capacity = parse_size(str(data["capacity"]))
    if capacity % 4096:
        raise RecipeError(f"esp 表的 capacity 须为 4096 的整数倍: {data['capacity']!r}")
    default_mode = str(data.get("default_mode", DEFAULT_MODE))
    if default_mode not in MODES:
        raise RecipeError(f"esp 表的 default_mode 须为 {'/'.join(MODES)}: {default_mode!r}")

    owners = data.get("owners")
    if not isinstance(owners, list) or not owners:
        raise RecipeError("esp 表的 owners 须为非空列表")
    seen: dict[str, str] = {}
    parsed: list[Owner] = []
    for index, item in enumerate(owners):
        if not isinstance(item, dict):
            raise RecipeError(f"esp 表的 owners[{index}] 须为映射")
        prefix = item.get("prefix")
        system = item.get("system")
        if not isinstance(system, str) or not TOKEN.match(system.split("/")[-1]):
            raise RecipeError(f"esp 表的 owners[{index}] 的 system 须为系统名: {system!r}")
        if not isinstance(prefix, str) or not prefix.startswith("/"):
            raise RecipeError(f"esp 表的 owners[{index}] 的 prefix 须为绝对路径: {prefix!r}")
        if ".." in PurePosixPath(prefix).parts:
            raise RecipeError(f"esp 表的 owners[{index}] 的 prefix 含 ..: {prefix!r}")
        if prefix in seen:
            raise RecipeError(
                f"esp 表的 owners 里 {prefix} 登记了两次（{seen[prefix]} 与 {system}）；"
                "同一位置只能归一个系统"
            )
        seen[prefix] = system
        parsed.append(Owner(prefix=prefix, system=system))

    return Table(
        path=path,
        partition=partition,
        volume=volume,
        capacity=capacity,
        default_mode=default_mode,
        owners=tuple(parsed),
    )


def entries(recipe: Recipe, table: Table) -> tuple[Entry, ...]:
    """本系统声明要写入 esp 的条目，逐条核对形状与归属。"""
    declared = spec(recipe).get("entries")
    if declared is None:
        raise RecipeError(f"配方 {recipe.name} 的 esp 段缺少 entries")
    if not isinstance(declared, list) or not declared:
        raise RecipeError(f"配方 {recipe.name} 的 esp.entries 须为非空列表")

    seen: dict[str, int] = {}
    parsed: list[Entry] = []
    for index, item in enumerate(declared):
        where = f"esp.entries[{index}]"
        if not isinstance(item, dict):
            raise RecipeError(f"{where} 须为映射")
        target = item.get("to")
        if not isinstance(target, str) or not NAME.match(target) or target.endswith("/"):
            raise RecipeError(f"{where} 的 to 须为卷内绝对文件路径: {target!r}")
        if ".." in PurePosixPath(target).parts:
            raise RecipeError(f"{where} 的 to 含 ..: {target!r}")
        if target in seen:
            raise RecipeError(f"{where} 的 to 与 esp.entries[{seen[target]}] 重复: {target}")
        seen[target] = index
        source = item.get("from")
        if not isinstance(source, str) or not source:
            raise RecipeError(f"{where} 缺少 from")
        mode = str(item.get("mode", table.default_mode))
        if mode not in MODES:
            raise RecipeError(f"{where} 的 mode 须为 {'/'.join(MODES)}: {mode!r}")

        owner = table.owner_of(target)
        if owner.system != recipe.system:
            raise RecipeError(
                f"{where} 的 to {target} 归 {owner.system}，配方 {recipe.name} 只能写自己的位置；"
                f"需要让步时改 {table.path.name} 的 owners 段"
            )
        parsed.append(Entry(to=target, source=source, mode=mode))
    return tuple(parsed)


def declared_table(recipe: Recipe) -> bool:
    """配方是否声明了 esp 段。serve 的 sync 步骤据此判断是否展开。"""
    return isinstance(recipe.data.get("esp"), dict)


def owner_recipe(layout: Layout, table: Table) -> Recipe | None:
    """表所在目录的配方卡；表放在仓库根或目录缺少配方卡时返回 None。"""
    parent = table.path.parent
    if not (parent / "recipe.yaml").is_file():
        return None
    try:
        relative = parent.relative_to(layout.recipes)
    except ValueError:
        return None
    if len(relative.parts) != 2:
        return None
    return load_recipe(layout, f"{relative.parts[0]}/{relative.parts[1]}")


def shared_entries(
    layout: Layout, recipe: Recipe, table: Table
) -> tuple[tuple[Recipe, Entry], ...]:
    """本次同步的条目：本配方条目加上表所在配方显式登记的条目。

    表所在目录带配方卡时加载该配方，其 esp.entries 一并纳入；当前配方即表所在配方时
    只展开一次。
    """
    own = [(recipe, item) for item in entries(recipe, table)]
    owner = owner_recipe(layout, table)
    if owner is None or owner.name == recipe.name:
        return tuple(own)
    if not declared_table(owner):
        return tuple(own)
    seen = {item.to for _, item in own}
    combined = list(own)
    for item in entries(owner, table):
        if item.to in seen:
            raise RecipeError(f"共享表条目 {item.to} 在 {recipe.name} 与 {owner.name} 重复登记")
        combined.append((owner, item))
        seen.add(item.to)
    return tuple(combined)


def validate(layout: Layout, recipe: Recipe) -> None:
    """开写之前的静态核对：表可读、条目形状与归属成立、切片来源在本地声明里。"""
    if not declared_table(recipe):
        return
    table = load_table(layout, recipe)
    items = entries(recipe, table)
    known = {name for spec in recipe.slices for name in slice_names(spec)}
    for entry in items:
        name = entry.slice
        if name is not None and name not in known:
            raise RecipeError(
                f"esp 条目 {entry.to} 引用了未声明的切片 {name}；"
                f"现有切片 {'、'.join(sorted(known))}"
            )
