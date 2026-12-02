# SPDX-License-Identifier: GPL-3.0-or-later
"""磁盘空间预检：开烤之前算出这一轮要写多少字节，与可用空间比一次。

估算按阶段分项，倍率按下限；reflink 能力以实际复制探测。
"""

from __future__ import annotations

import os
import stat
import subprocess
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

from .errors import GlovesError, RecipeError
from .layout import Layout
from .progress import human_size
from .recipe import DEFAULT_IMAGE_SIZE, Recipe, parse_size, slice_formats, slice_names
from .ui import Ui

# 编译树的实测倍率：内核源码约 1.8 GiB，编译产物与配置铺进树里之后约 4.5 GiB
BUILD_FACTOR = 2.5
# 归档体积按 payload 的一半估：稀疏 ext4 与已压缩的 ramdisk 都能压到这个量级
ARCHIVE_RATIO = 0.5


@dataclass(frozen=True)
class Estimate:
    """一次估算的结果：各分项字节数、可用空间与 reflink 判定。"""

    expand: int
    build: int
    baseline: int
    payload: int
    pack: int
    available: int
    reflink: bool
    unknown: tuple[str, ...] = field(default_factory=tuple)
    cache: int = 0
    cache_limit: int = 0

    @property
    def needed(self) -> int:
        return self.expand + self.build + self.baseline + self.payload + self.pack

    @property
    def shortfall(self) -> int:
        return max(0, self.needed - self.available)

    def breakdown(self) -> list[tuple[str, int]]:
        """非零分项，按写入顺序排列。"""
        items = [
            ("展开", self.expand),
            ("编译", self.build),
            ("基础", self.baseline),
            ("payload", self.payload),
            ("打包", self.pack),
        ]
        return [(label, value) for label, value in items if value]


def estimate(
    layout: Layout, recipe: Recipe, stages: tuple[str, ...], pinned: dict | None = None
) -> Estimate:
    """按要执行的阶段算出需要写入的字节数。

    ``pinned`` 给出 ``--answer`` 确定的交互数值，``format: "@键"`` 的切片据此定下
    格式；没有确定值时，候选全是 ext4/f2fs 一类按同一缺省尺寸计，候选跨类时不计入。
    """
    pinned = pinned or {}
    reflink = supports_reflink(layout.out)
    sizes = _source_bytes(layout, recipe) if _needs_sources(recipe, stages, reflink) else {}

    expand = 0
    if not reflink and "prepare" in stages:
        expand = sum(sizes.values())

    build = 0
    if "mix" in stages:
        sources = sum(sizes.get(role, 0) for role in _build_roles(recipe))
        # 有 reflink 时编译树里的源码部分与 prepare 产物共享，只有对象文件是新数据
        factor = BUILD_FACTOR - 1 if reflink else BUILD_FACTOR
        build = int(sources * factor)

    baseline = 0
    rootfs = recipe.data.get("rootfs")
    if not reflink and "mix" in stages and isinstance(rootfs, dict):
        baseline = sizes.get(str(rootfs.get("base", "")), 0)

    payload = 0
    pack = 0
    unknown: tuple[str, ...] = ()
    if "bake" in stages:
        payload, unknown = _payload(recipe, pinned)
        if "pack" in stages:
            pack = int(payload * ARCHIVE_RATIO) + (0 if reflink else payload)

    cache_bytes, cache_limit = cache_usage(layout)
    return Estimate(
        expand=expand,
        build=build,
        baseline=baseline,
        payload=payload,
        pack=pack,
        available=available_bytes(layout.out),
        reflink=reflink,
        unknown=unknown,
        cache=cache_bytes,
        cache_limit=cache_limit,
    )


def preflight(
    layout: Layout, recipe: Recipe, stages: tuple[str, ...], ui: Ui, pinned: dict | None = None
) -> Estimate:
    """开烤前核对空间，不足时列出分项与可回收的位置后终止。"""
    plan = estimate(layout, recipe, stages, pinned)
    if plan.shortfall:
        lines = [f"  {label:8} {human_size(value)}" for label, value in plan.breakdown()]
        lines.append("  可回收: gloves prune 清理 out/loaf，或删除 out/oven 下的旧阶段目录")
        raise GlovesError(
            f"磁盘空间不足: 预计写入 {human_size(plan.needed)}，"
            f"可用 {human_size(plan.available)}（差 {human_size(plan.shortfall)}）\n"
            + "\n".join(lines)
        )
    scale = "reflink 可用" if plan.reflink else "文件系统无 reflink"
    ui.info(
        f"磁盘: 预计写入 {human_size(plan.needed)}，可用 {human_size(plan.available)}（{scale}）"
    )
    if plan.cache:
        limit = human_size(plan.cache_limit) if plan.cache_limit else "未声明上限"
        ui.info(f"缓存: ccache 实占 {human_size(plan.cache)}，上限 {limit}")
    if plan.unknown:
        ui.debug("未计入估算的切片: " + "、".join(plan.unknown))
    return plan


def cache_usage(layout: Layout) -> tuple[int, int]:
    root = layout.cache / "ccache"
    if not root.is_dir():
        return 0, 0
    return allocated_bytes(root), _cache_limit(root / "ccache.conf")


def allocated_bytes(path: Path) -> int:
    total = 0
    for root, _directories, files in os.walk(path):
        for name in files:
            try:
                total += (Path(root) / name).lstat().st_blocks * 512
            except OSError:
                continue
    return total


def _cache_limit(conf: Path) -> int:
    try:
        text = conf.read_text(encoding="utf-8")
    except OSError:
        return 0
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if not sep or key.strip() != "max_size":
            continue
        try:
            return parse_size(value.strip())
        except RecipeError:
            return 0
    return 0


def available_bytes(directory: Path) -> int:
    """目标文件系统的可用字节数，用非特权用户实际能用的那一份。

    ``f_bavail`` 比 ``f_bfree`` 少掉 root 保留块，与随后真正写盘时的可用量一致。
    """
    info = os.statvfs(_existing(directory))
    return info.f_bavail * info.f_frsize


def supports_reflink(directory: Path) -> bool:
    """按真实行为判定 reflink：复制一个几字节的临时文件，不支持时 ``cp`` 返回非零。

    目录不存在时按它将要落在的文件系统上探测，探测文件随即删除。判定方式与
    ``place.py`` 的 ``cp -a --reflink=auto`` 一致。
    """
    with tempfile.TemporaryDirectory(dir=_existing(directory), prefix=".space-probe-") as scratch:
        origin = Path(scratch) / "origin"
        clone = Path(scratch) / "clone"
        origin.write_bytes(b"strayloaf")
        result = subprocess.run(
            ["cp", "--reflink=always", str(origin), str(clone)],
            capture_output=True,
            check=False,
        )
        return result.returncode == 0 and clone.is_file()


def tree_bytes(root: Path) -> int:
    """目录内常规文件的字节和；只做一次遍历，链接与目录项不计入复制后的体积。"""
    if not root.is_dir():
        return 0
    total = 0
    for path in root.rglob("*"):
        try:
            info = path.lstat()
        except OSError:
            # 悬空链接与读不到的条目在复制时同样只占一个目录项
            continue
        if stat.S_ISREG(info.st_mode):
            total += info.st_size
    return total


def _payload(recipe: Recipe, pinned: dict) -> tuple[int, tuple[str, ...]]:
    """切片声明的 payload 尺寸合计，以及尺寸无从估算的切片名。"""
    total = 0
    unknown: list[str] = []
    for spec in recipe.slices:
        if not isinstance(spec, dict):
            continue
        name = str(spec.get("name", "?"))
        size = _slice_size(recipe, spec, _format(recipe, spec, pinned))
        if size is None:
            unknown.append(name)
            continue
        # 声明 slots 的切片按槽位各产一片，两片的尺寸相同
        total += size * len(slice_names(spec))
    return total, tuple(unknown)


def _format(recipe: Recipe, spec: dict, pinned: dict) -> str | None:
    """切片格式；``@键`` 未定且候选跨类时返回 ``None``，该片不计入估算。"""
    declared = str(spec.get("format", ""))
    name = str(spec.get("name", "?"))
    if not declared.startswith("@"):
        return declared or None
    chosen = pinned.get(declared[1:])
    if isinstance(chosen, str):
        return chosen
    candidates = slice_formats(recipe, declared, name)
    if candidates <= {"ext4", "f2fs"}:
        return "ext4"
    return None


def _slice_size(recipe: Recipe, spec: dict, fmt: str | None) -> int | None:
    """单片 payload 的尺寸：AVB 补齐后的分区尺寸优先，其次是声明尺寸与格式缺省值。"""
    avb: dict = spec.get("avb") or {}
    if avb.get("size"):
        return parse_size(str(avb["size"]))
    declared = spec.get("size")
    if declared is not None:
        # size: auto 由 bake 按源目录内容推算，开烤前那份目录还没生成，该片不计入估算
        return None if str(declared) == "auto" else parse_size(str(declared))
    if fmt in ("ext4", "f2fs"):
        return parse_size(DEFAULT_IMAGE_SIZE)
    if fmt == "super":
        members = [item for item in spec.get("members") or [] if isinstance(item, dict)]
        if members and all(item.get("size") for item in members):
            return sum(parse_size(str(item["size"])) for item in members)
        limit = (recipe.hardware.get("partitions") or {}).get("super")
        if limit is not None:
            return parse_size(str(limit))
    return None


def _source_bytes(layout: Layout, recipe: Recipe) -> dict[str, int]:
    """各活跃角色的 ingredient 树字节数；尚未 fetch 的角色记为 0，缺失由 prepare 报出。"""
    sizes: dict[str, int] = {}
    for role in recipe.active_ingredients():
        tree = layout.ingredient_tree(role, recipe.ingredient_version(role))
        sizes[role] = tree_bytes(tree)
    return sizes


def _build_roles(recipe: Recipe) -> list[str]:
    """会在 ``out/oven`` 里编译出产物的角色；soong 单元在 AOSP 树里编译，不占这里。"""
    roles: list[str] = []
    for role, spec in recipe.active_ingredients().items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict) or isinstance(build.get("soong"), dict):
            continue
        roles.append(role)
    return roles


def _needs_sources(recipe: Recipe, stages: tuple[str, ...], reflink: bool) -> bool:
    """是否需要遍历 ingredient 树估算体积：有 reflink 时只有编译估算用得上它。"""
    if "mix" in stages and _build_roles(recipe):
        return True
    return not reflink and bool({"prepare", "mix"} & set(stages))


def _existing(path: Path) -> Path:
    """上溯到第一个存在的路径：``out/`` 尚未创建时，它落在根目录所在的文件系统上。"""
    current = path
    while not current.exists() and current != current.parent:
        current = current.parent
    return current
