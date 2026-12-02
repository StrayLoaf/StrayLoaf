# SPDX-License-Identifier: GPL-3.0-or-later
"""EDL 按 LBA 写入：整分区写与 super 内部逻辑分区的局部写。

逻辑分区在 super 内的起点由 liblp 元数据现读现算，写入之后整段回读比对。局部写要求
目标分区是单一连续 extent；三处单位不同，换算集中在 ``plan`` 一处。
"""

from __future__ import annotations

import re
import tempfile
from dataclasses import dataclass
from pathlib import Path

from . import channel
from .digest import sha256_file
from .errors import GlovesError, RecipeError
from .ui import Ui

# edl 的扇区单位
LBA = 4096
# lpdump 的 extent 单位
SECTOR = 512
# liblp 元数据区
GEOMETRY_BYTES = 4 << 10
METADATA_SLOT = 64 << 10
METADATA_BYTES = GEOMETRY_BYTES + 2 * METADATA_SLOT
META_SECTORS = METADATA_BYTES // LBA

GPT_LINE = re.compile(
    r"^(?P<name>[A-Za-z0-9_.+-]+):\s+Offset (?P<offset>0x[0-9a-fA-F]+), "
    r"Length (?P<length>0x[0-9a-fA-F]+),"
)
LUN_LINE = re.compile(r"^Parsing Lun (?P<lun>\d+):")
NAME_LINE = re.compile(r"^\s+Name:\s+(?P<name>\S+)\s*$")
EXTENT_LINE = re.compile(
    r"^\s*(?P<first>\d+) \.\. (?P<last>\d+) linear (?P<device>\S+) (?P<start>\d+)\s*$"
)


@dataclass(frozen=True)
class GptEntry:
    """分区表里的一项：所在 LUN 与字节偏移、字节长度。"""

    name: str
    lun: int
    offset: int
    length: int


@dataclass(frozen=True)
class Extent:
    """逻辑分区在 super 内的一段连续映射，单位为 512 字节扇区。"""

    first: int
    last: int
    start: int

    @property
    def sectors(self) -> int:
        return self.last - self.first + 1


@dataclass(frozen=True)
class WritePlan:
    """一次局部写的换算结果，也是计划输出与失败提示的依据。"""

    partition: str
    super_offset: int
    super_length: int
    start_sector: int
    capacity: int
    image_bytes: int
    write_lba: int
    sectors: int


def parse_gpt(text: str) -> dict[str, GptEntry]:
    """解析 ``edl printgpt`` 的输出，按分区名索引。

    只认带 ``edl`` 字样与 ``Parsing Lun`` 分节的行，工具的其余打印会随版本变化。
    """
    entries: dict[str, GptEntry] = {}
    lun = 0
    for line in text.splitlines():
        lun_match = LUN_LINE.match(line)
        if lun_match:
            lun = int(lun_match.group("lun"))
            continue
        match = GPT_LINE.match(line)
        if not match:
            continue
        name = match.group("name")
        if name in entries:
            raise RecipeError(f"分区表里 {name} 出现多次，无法确定写入位置")
        entries[name] = GptEntry(
            name=name,
            lun=lun,
            offset=int(match.group("offset"), 16),
            length=int(match.group("length"), 16),
        )
    if not entries:
        raise RecipeError("分区表输出里没有可解析的条目，确认设备处于 EDL 模式且 programmer 匹配")
    return entries


def layout_map(text: str) -> dict[str, list[Extent]]:
    """把 ``lpdump`` 输出解析成 ``{成员名: extent 列表}``。"""
    result: dict[str, list[Extent]] = {}
    current: str | None = None
    for line in text.splitlines():
        name_match = NAME_LINE.match(line)
        if name_match:
            name = name_match.group("name")
            if name is None:
                continue
            current = name
            result.setdefault(name, [])
            continue
        match = EXTENT_LINE.match(line)
        if match and current is not None:
            result[current].append(
                Extent(
                    first=int(match.group("first")),
                    last=int(match.group("last")),
                    start=int(match.group("start")),
                )
            )
    return result


def layout_diff(device: dict[str, list[Extent]], local: dict[str, list[Extent]]) -> str:
    """列出两份布局的差异，供失败提示引用。"""
    parts: list[str] = []
    for name in sorted(set(device) | set(local)):
        before = device.get(name)
        after = local.get(name)
        if before == after:
            continue
        parts.append(f"{name}: 设备 {_spans(before)}，本地 {_spans(after)}")
    return "；".join(parts)


def _spans(extents: list[Extent] | None) -> str:
    if extents is None:
        return "缺少"
    if not extents:
        return "空"
    return "、".join(f"{item.first}..{item.last}@{item.start}" for item in extents)


def parse_lpdump(text: str, partition: str) -> list[Extent]:
    """读出目标分区的 extent 列表，顺序与 lpdump 的输出一致。"""
    extents = layout_map(text).get(partition, [])
    if not extents:
        raise RecipeError(
            f"super 元数据里没有 {partition} 的 extent，先确认设备上装的是同一份 super"
        )
    return extents


def plan(
    partition: str, image_bytes: int, super_entry: GptEntry, extents: list[Extent]
) -> WritePlan:
    """把 extent 换算成 edl 的写入 LBA，并核对容量与对齐。"""
    if len(extents) != 1:
        spans = "、".join(f"{item.first}..{item.last}" for item in extents)
        raise RecipeError(
            f"{partition} 在 super 内分成 {len(extents)} 段（{spans}），局部写只覆盖单段；"
            "改用整片写入 super"
        )
    extent = extents[0]
    if extent.first != 0:
        raise RecipeError(
            f"{partition} 的 extent 不从 0 起（{extent.first}），无法当作整块分区写入"
        )
    if super_entry.offset % LBA:
        raise RecipeError(f"super 的偏移 0x{super_entry.offset:x} 不是 {LBA} 的整数倍")
    if extent.start % (LBA // SECTOR):
        raise RecipeError(f"{partition} 的起点 {extent.start}（512 字节扇区）不是 {LBA} 的整数倍")
    if image_bytes % LBA:
        raise RecipeError(f"{partition} 的镜像体积 {image_bytes} 不是 {LBA} 的整数倍")
    capacity = extent.sectors * SECTOR
    if image_bytes > capacity:
        raise RecipeError(
            f"{partition} 的镜像 {image_bytes} 字节超过逻辑分区容量 {capacity} 字节，"
            "先用新的成员尺寸重做 super"
        )
    return WritePlan(
        partition=partition,
        super_offset=super_entry.offset,
        super_length=super_entry.length,
        start_sector=extent.start,
        capacity=capacity,
        image_bytes=image_bytes,
        write_lba=super_entry.offset // LBA + extent.start // (LBA // SECTOR),
        sectors=image_bytes // LBA,
    )


def describe(write_plan: WritePlan, image: Path) -> list[str]:
    return [
        f"super      偏移 0x{write_plan.super_offset:x}，长度 0x{write_plan.super_length:x}",
        f"{write_plan.partition}      起点 {write_plan.start_sector}（512 字节扇区），"
        f"容量 {write_plan.capacity} 字节",
        f"写入位置   LBA {write_plan.write_lba}（{LBA} 字节扇区），{write_plan.sectors} 个扇区",
        f"镜像       {image.name}，SHA-256 {sha256_file(image)}",
    ]


def _lpdump(ui: Ui, metadata: Path) -> str:
    result = channel.run(["lpdump", str(metadata)], purpose="解析 super 元数据", ui=ui, timeout=60)
    return channel.combine(result)


def super_entry(entries: dict[str, GptEntry], partition: str) -> GptEntry:
    if partition not in entries:
        names = "、".join(sorted(entries))
        raise RecipeError(f"分区表里没有 {partition}，现有: {names}")
    return entries[partition]


def write_partition(edl: channel.Edl, partition: str, image: Path, ui: Ui, *, tmp: Path) -> None:
    """整分区写入：读分区表求偏移，写完整镜像，回读比对。"""
    entries = parse_gpt(edl.printgpt())
    entry = super_entry(entries, partition)
    size = image.stat().st_size
    if size > entry.length:
        raise RecipeError(f"{partition} 的镜像 {size} 字节超过分区容量 {entry.length} 字节")
    if entry.offset % LBA or size % LBA:
        raise RecipeError(f"{partition} 的偏移或镜像体积不是 {LBA} 的整数倍")
    lba = entry.offset // LBA
    ui.info(f"{partition}: LBA {lba}，{size} 字节，LUN {entry.lun}")
    edl.write(lba, image, lun=entry.lun)
    readback(edl, lba, size // LBA, image, ui, lun=entry.lun, tmp=tmp)


def write_super_partition(
    edl: channel.Edl, partition: str, image: Path, ui: Ui, *, tmp: Path
) -> None:
    """super 内单个逻辑分区的局部写：读元数据、算 extent、写、回读。"""
    entries = parse_gpt(edl.printgpt())
    entry = super_entry(entries, "super")
    if entry.offset % LBA:
        raise RecipeError(f"super 的偏移 0x{entry.offset:x} 不是 {LBA} 的整数倍")

    tmp.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=tmp, prefix="super-meta.") as work:
        metadata = Path(work) / "super-meta.bin"
        ui.task(f"读取 super 元数据（{META_SECTORS} 个扇区）")
        edl.read(entry.offset // LBA, META_SECTORS, metadata, lun=entry.lun)
        extents = parse_lpdump(_lpdump(ui, metadata), partition)

    write_plan = plan(partition, image.stat().st_size, entry, extents)
    for line in describe(write_plan, image):
        ui.info(line)
    edl.write(write_plan.write_lba, image, lun=entry.lun)
    readback(edl, write_plan.write_lba, write_plan.sectors, image, ui, lun=entry.lun, tmp=tmp)


def write_super_metadata(edl: channel.Edl, image: Path, ui: Ui, *, tmp: Path) -> None:
    entries = parse_gpt(edl.printgpt())
    entry = super_entry(entries, "super")
    if entry.offset % LBA:
        raise RecipeError(f"super 的偏移 0x{entry.offset:x} 不是 {LBA} 的整数倍")
    if image.stat().st_size < METADATA_BYTES:
        raise RecipeError(
            f"super 镜像 {image} 只有 {image.stat().st_size} 字节，"
            f"小于元数据区 {METADATA_BYTES} 字节"
        )

    tmp.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=tmp, prefix="super-meta.") as work:
        local_meta = Path(work) / "local-meta.bin"
        with image.open("rb") as source, local_meta.open("wb") as target:
            target.write(source.read(METADATA_BYTES))

        device_meta = Path(work) / "device-meta.bin"
        lba = entry.offset // LBA
        ui.task(f"读取 super 元数据（{META_SECTORS} 个扇区）")
        edl.read(lba, META_SECTORS, device_meta, lun=entry.lun)
        device_layout = layout_map(_lpdump(ui, device_meta))
        local_layout = layout_map(_lpdump(ui, local_meta))
        if device_layout != local_layout:
            raise RecipeError(
                "super 元数据的成员布局与本地产物不一致（"
                + layout_diff(device_layout, local_layout)
                + "），局部写无法进行；改用整片写入 super"
            )

        ui.info(
            f"super      元数据 {METADATA_BYTES} 字节，{len(local_layout)} 个成员，"
            "布局与本地产物一致"
        )
        edl.write(lba, local_meta, lun=entry.lun)
        readback(edl, lba, META_SECTORS, local_meta, ui, lun=entry.lun, tmp=tmp)


def readback(
    edl: channel.Edl, lba: int, sectors: int, image: Path, ui: Ui, *, lun: int, tmp: Path
) -> None:
    """写入后整段回读，与本地镜像比对；不一致即终止。"""
    tmp.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=tmp, prefix="readback.") as work:
        out = Path(work) / "readback.img"
        ui.task(f"回读 {sectors} 个扇区")
        edl.read(lba, sectors, out, lun=lun)
        expected = sha256_file(image)
        observed = sha256_file(out)
        if expected != observed:
            raise GlovesError(f"回读内容与 {image.name} 不一致: {observed} != {expected}")
        ui.info(f"回读 SHA-256 {observed}，与镜像一致")
