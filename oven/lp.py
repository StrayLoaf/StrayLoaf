# SPDX-License-Identifier: GPL-3.0-or-later
"""liblp：super 动态分区的成员尺寸推算。

每个分区在元数据里预先占定空间，容量上限由 ``hardware.partitions.super`` 给出。尺寸写错
要到设备上首次写入才暴露，因此单列一层。
"""

from __future__ import annotations

from collections.abc import Iterable
from dataclasses import dataclass

from gloves.errors import RecipeError
from gloves.recipe import parse_margin, parse_size

# 成员尺寸需要按逻辑块舍入，extent 才能按块描述
BLOCK = 4 << 10
# 两个元数据槽各 64 KiB，记录分区表与 extent 布局
METADATA_SLOT = 64 << 10
# 每组的分区与 super 总长都按 1 MiB 舍入
GROUP_ALIGN = 1 << 20
SUPER_ALIGN = 1 << 20
# AVB hashtree 与 FEC 的尾部开销
HASHTREE_RATIO = 128
HASHTREE_TAIL = 64 << 10
# 缺省余量：选百分比与固定值中较大者
DEFAULT_PERCENT = 10.0
DEFAULT_BYTES = 128 << 20


def round_up(value: int, unit: int) -> int:
    return (value + unit - 1) // unit * unit


def hashtree_bytes(image_bytes: int) -> int:
    return round_up(image_bytes // HASHTREE_RATIO + HASHTREE_TAIL, BLOCK)


def margin_bytes(base: int, margin: str | None) -> int:
    if margin is None:
        return max(int(base * DEFAULT_PERCENT / 100), DEFAULT_BYTES)
    kind, value = parse_margin(margin)
    if kind == "percent":
        return int(base * value / 100)
    return int(value)


@dataclass(frozen=True)
class Member:
    """一个成员分区的尺寸推导结果，字段即 bake crumb 里留痕的那几项。"""

    partition: str
    group: str
    image_bytes: int
    margin: int
    size: int
    # readonly 对应 liblp 元数据的分区属性：为 False 时写成 none，dm 设备因此可写。
    # 缺省保持 readonly，与 Android 的发布形态一致。
    readonly: bool = True

    def record(self, source: str, sha256: str) -> dict:
        return {
            "partition": self.partition,
            "group": self.group,
            "source": source,
            "sha256": sha256,
            "image_bytes": self.image_bytes,
            "margin": self.margin,
            "size": self.size,
            "readonly": self.readonly,
        }


@dataclass(frozen=True)
class Layout:
    members: tuple[Member, ...]
    groups: dict[str, int]
    metadata: int
    size: int

    def total_members(self) -> int:
        return sum(member.size for member in self.members)


def derive_member(
    partition: str,
    group: str,
    image_bytes: int,
    margin: str | None = None,
    *,
    readonly: bool = True,
) -> Member:
    if image_bytes <= 0:
        raise RecipeError(f"成员 {partition} 的来源镜像为空")
    base = image_bytes + hashtree_bytes(image_bytes)
    extra = margin_bytes(base, margin)
    return Member(
        partition=partition,
        group=group,
        image_bytes=image_bytes,
        margin=extra,
        size=round_up(base + extra, BLOCK),
        readonly=readonly,
    )


def derive(
    entries: Iterable[dict],
    *,
    margin: str | None = None,
    size: str | int | None = None,
) -> Layout:
    """按成员声明算出 super 的布局。

    每项给出 ``partition``、``group``、``image_bytes``，可选 ``margin``、``size`` 与
    ``readonly``；``size`` 已指定时跳过推算。
    """
    members: list[Member] = []
    for entry in entries:
        partition = str(entry.get("partition", ""))
        if not partition:
            raise RecipeError("super 成员缺少 partition")
        group = str(entry.get("group") or "main")
        image_bytes = int(entry.get("image_bytes") or 0)
        readonly = bool(entry.get("readonly", True))
        if entry.get("size") is not None:
            declared = parse_size(str(entry["size"]))
            members.append(
                Member(
                    partition,
                    group,
                    image_bytes,
                    0,
                    round_up(declared, BLOCK),
                    readonly,
                )
            )
            continue
        members.append(
            derive_member(
                partition,
                group,
                image_bytes,
                entry.get("margin") or margin,
                readonly=readonly,
            )
        )

    totals: dict[str, int] = {}
    for member in members:
        totals[member.group] = totals.get(member.group, 0) + member.size
    groups = {name: round_up(total, GROUP_ALIGN) for name, total in totals.items()}

    metadata = 2 * METADATA_SLOT
    derived = round_up(sum(groups.values()) + metadata, SUPER_ALIGN)
    if size is not None:
        derived = parse_size(str(size))
    return Layout(tuple(members), groups, metadata, derived)


def check_capacity(layout: Layout, limit: str | int, recipe: str) -> None:
    capacity = limit if isinstance(limit, int) else parse_size(str(limit))
    if layout.size > capacity:
        raise RecipeError(
            f"{recipe} 的 super 尺寸超出设备容量: "
            f"{layout.size} > {capacity} 字节（超出 {layout.size - capacity} 字节）"
        )
