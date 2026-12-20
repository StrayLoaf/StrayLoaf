# SPDX-License-Identifier: GPL-3.0-or-later
"""EDL 按 LBA 写入：整分区写、super 内部逻辑分区的局部写与 ESP 的差异写。

逻辑分区在 super 内的起点由 liblp 元数据即时读取并推算，写入之后整段回读比对。局部写要求
目标分区是单一连续 extent；三处单位不同，换算集中在 ``plan`` 一处。ESP 里的文件要在设备
已有的 FAT32 上追加或更新，数据因此从设备读回、在本地组装、只把变更段写回去。
"""

from __future__ import annotations

import re
import shutil
import struct
import tempfile
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

from . import channel, simpleinit
from .digest import sha256_file
from .errors import GlovesError, RecipeError
from .ui import Ui

LBA = 4096
SECTOR = 512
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

    只匹配带 ``edl`` 字样与 ``Parsing Lun`` 分节的行，工具的其余打印会随版本变化。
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
    """super 元数据的局部写：只覆盖 4 KiB 几何头与两个 64 KiB 槽。

    成员属性（readonly 与 none）允许与本地产物不同，extent 布局则要求一致：元数据里的
    extent 决定各逻辑分区落在 super 内的什么位置，布局差异说明本地产物对应设备上的
    另一块 super，写入后要改成员尺寸时整片写 super。
    """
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


SYNC_UNIT = LBA
SYNC_GAP = 128
SYNC_SEGMENTS = 32
SYNC_FULL_RATIO = 0.7
SYNC_MARGIN_RATIO = 32
SYNC_MARGIN_FLOOR = 1 << 20
SYNC_BLOCK = 4 << 20
BPB_SECTOR_SIZE = 11
BPB_RESERVED = 14
BPB_FATS = 16
BPB_FAT_SECTORS = 36
BPB_LABEL = 71
FAT_SIGNATURE = b"\x55\xaa"


@dataclass(frozen=True)
class SyncFile:
    """一项目标文件：卷内绝对路径、来源与写入方式。"""

    to: str
    source: Path
    mode: str


@dataclass(frozen=True)
class FatGeometry:
    """FAT32 引导扇区的参数：卷标与三个区域的分界。"""

    label: str
    bytes_per_sector: int
    sectors_per_cluster: int
    reserved: int
    fats: int
    fat_sectors: int

    @property
    def boot_end(self) -> int:
        """引导扇区与保留区的结束位置，单位为字节。"""
        return self.reserved * self.bytes_per_sector

    @property
    def fat_end(self) -> int:
        """两份 FAT 的结束位置，单位为字节。"""
        return self.boot_end + self.fats * self.fat_sectors * self.bytes_per_sector

    def region(self, offset: int) -> str:
        """字节偏移落在哪个区域：``boot``、``fat`` 或 ``data``。"""
        if offset < self.boot_end:
            return "boot"
        if offset < self.fat_end:
            return "fat"
        return "data"


def read_fat_geometry(image: Path) -> FatGeometry | None:
    """读引导扇区；不是 FAT32 时返回 None，由调用方提示改用 ``--init-esp``。"""
    with image.open("rb") as handle:
        head = handle.read(512)
    if len(head) < 512 or head[510:512] != FAT_SIGNATURE:
        return None
    bytes_per_sector = struct.unpack_from("<H", head, BPB_SECTOR_SIZE)[0]
    sectors_per_cluster = head[13]
    if bytes_per_sector not in (512, 1024, 2048, 4096) or sectors_per_cluster not in (
        1,
        2,
        4,
        8,
        16,
        32,
        64,
        128,
    ):
        return None
    return FatGeometry(
        label=head[BPB_LABEL : BPB_LABEL + 11].decode("latin-1").rstrip(),
        bytes_per_sector=bytes_per_sector,
        sectors_per_cluster=sectors_per_cluster,
        reserved=struct.unpack_from("<H", head, BPB_RESERVED)[0],
        fats=head[BPB_FATS],
        fat_sectors=struct.unpack_from("<I", head, BPB_FAT_SECTORS)[0],
    )


def diff_sectors(before: Path, after: Path, unit: int = SYNC_UNIT) -> list[int]:
    """逐 unit 比较两份同长镜像，返回内容不同的起点编号。"""
    total = before.stat().st_size
    if after.stat().st_size != total:
        raise GlovesError(f"两份镜像体积不同（{total} 与 {after.stat().st_size}），无法逐段比较")
    changed: list[int] = []
    with before.open("rb") as lhs, after.open("rb") as rhs:
        offset = 0
        while offset < total:
            block = min(SYNC_BLOCK, total - offset)
            left = lhs.read(block)
            right = rhs.read(block)
            if left != right:
                for start in range(0, block, unit):
                    if left[start : start + unit] != right[start : start + unit]:
                        changed.append((offset + start) // unit)
            offset += block
    return changed


def plan_segments(changed: Sequence[int], *, gap: int = SYNC_GAP) -> list[tuple[int, int]]:
    """把散落的变更扇区并成连续段，返回 ``(起点扇区, 扇区数)``。

    空隙小于 ``gap`` 时把中间那一段一并与写：多写几 KiB 换掉一次 edl ws 的进程开销。
    """
    runs: list[tuple[int, int]] = []
    for sector in sorted(set(changed)):
        if runs and sector - (runs[-1][0] + runs[-1][1]) <= gap:
            start, count = runs[-1]
            runs[-1] = (start, sector - start + 1)
        else:
            runs.append((sector, 1))
    return runs


def order_segments(
    segments: Sequence[tuple[int, int]], geometry: FatGeometry
) -> list[tuple[int, int]]:
    """按数据区、FAT、引导扇区的顺序排列，同一区域内保持升序。

    掉电时 FAT 与引导扇区不指向未写内容；目录项所在的簇落在数据区内，随文件内容同批写入，
    最坏结果是本系统的文件内容不完整，下一次同步按差异补齐。
    """
    rank = {"data": 0, "fat": 1, "boot": 2}
    return sorted(segments, key=lambda item: rank[geometry.region(item[0] * SYNC_UNIT)])


def sync_partition(
    edl: channel.Edl,
    partition: str,
    files: Sequence[SyncFile],
    ui: Ui,
    *,
    volume: str,
    capacity: int,
    tmp: Path,
    init: bool = False,
    replace: bool = False,
) -> None:
    """把本系统的文件写进设备上的 ESP，只回写变更段。

    读回整块分区、把文件写进本地副本、逐扇区比较、分段回写、回读比对。``init`` 抹掉整块
    分区重建成 FAT32，只在设备上这块分区还没有文件系统时使用；``replace`` 让 keep 条目
    也覆盖设备上已有的同名文件。
    """
    entries = parse_gpt(edl.printgpt())
    entry = super_entry(entries, partition)
    if entry.offset % LBA or entry.length % LBA:
        raise RecipeError(f"{partition} 的偏移或容量不是 {LBA} 的整数倍，无法按段写入")
    if entry.length != capacity:
        raise RecipeError(
            f"{partition} 在设备上 {entry.length} 字节，与 esp 表声明的 {capacity} 字节不一致；"
            "分区表与配方要一起调整"
        )
    lba = entry.offset // LBA
    sectors = entry.length // LBA
    ui.info(f"{partition}: LBA {lba}，{entry.length} 字节，LUN {entry.lun}")

    tmp.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=tmp, prefix="esp-sync.") as work:
        work_dir = Path(work)
        assembled = work_dir / "assembled.img"
        if init:
            ui.task(f"按 {capacity} 字节建立 FAT32（卷标 {volume}）")
            channel.run(
                [
                    "mkfs.vfat",
                    "-F",
                    "32",
                    "-n",
                    volume[:11].upper(),
                    "--invariant",
                    "-C",
                    str(assembled),
                    str(capacity // 1024),
                ],
                purpose=f"建立 FAT32 卷 {volume}",
                ui=ui,
            )
            _copy_entries(ui, assembled, files, replace=True, work_dir=work_dir)
            write_partition(edl, partition, assembled, ui, tmp=tmp)
            return

        device = work_dir / "device.img"
        ui.task(f"读回 {partition}（{sectors} 个扇区）")
        edl.read(lba, sectors, device, lun=entry.lun)
        geometry = read_fat_geometry(device)
        if geometry is None:
            raise GlovesError(
                f"{partition} 上不是 FAT32 文件系统；首次建立整片按 ESP 布局写入时"
                f"用 gloves serve <loaf> --init-esp，它会抹掉这块分区"
            )
        if geometry.label != volume[:11].upper():
            raise GlovesError(
                f"{partition} 的卷标是 {geometry.label!r}，与 esp 表声明的 {volume!r} 不一致；"
                "确认设备上装的是同一份分区表"
            )
        ui.info(
            f"卷标 {geometry.label}，{geometry.bytes_per_sector} 字节扇区，"
            f"{geometry.sectors_per_cluster * geometry.bytes_per_sector} 字节簇"
        )

        shutil.copyfile(device, assembled)
        planned = _copy_entries(ui, assembled, files, replace=replace, work_dir=work_dir)
        used = sum(item.source.stat().st_size for item in planned)
        margin = max(SYNC_MARGIN_FLOOR, capacity // SYNC_MARGIN_RATIO)
        if used + margin > capacity:
            raise RecipeError(
                f"{partition} 装不下这批文件：已用 {used} 字节，余量 {margin} 字节，"
                f"容量 {capacity} 字节"
            )
        if not planned:
            ui.info(f"{partition} 上的内容已是目标状态，未写入")
            return

        changed = diff_sectors(device, assembled)
        if not changed:
            ui.info(f"{partition} 上的内容已是目标状态，未写入")
            return
        segments = order_segments(plan_segments(changed), geometry)
        payload = sum(count for _, count in segments) * SYNC_UNIT
        ui.info(
            f"差异 {len(segments)} 段，共 {payload} 字节（占分区 {payload * 100 // capacity}%）"
        )
        if len(segments) > SYNC_SEGMENTS or payload > int(capacity * SYNC_FULL_RATIO):
            ui.task(f"段数或写入量过大，改为整片写入（{capacity} 字节）")
            write_partition(edl, partition, assembled, ui, tmp=tmp)
            return
        for index, segment in enumerate(segments):
            start, count = segment
            piece = work_dir / f"segment-{index:03d}.img"
            with assembled.open("rb") as source:
                source.seek(start * SYNC_UNIT)
                piece.write_bytes(source.read(count * SYNC_UNIT))
            ui.task(f"写入段 {index + 1}/{len(segments)}：LBA {lba + start}，{count} 个扇区")
            edl.write(lba + start, piece, lun=entry.lun)
            readback(edl, lba + start, count, piece, ui, lun=entry.lun, tmp=tmp)


def _copy_entries(
    ui: Ui,
    image: Path,
    files: Sequence[SyncFile],
    *,
    replace: bool,
    work_dir: Path,
) -> list[SyncFile]:
    """把条目逐条写进本地副本，返回真正写入的那些。

    keep 条目在设备上已有同名文件时跳过；merge 条目把设备文件与来源按 SimpleInit 配置
    结构合并，仅追加仓库新增的键路径；``replace`` 让这两类条目按来源直接覆盖。父目录按级
    建出来，mcopy 依赖预先建立的目录。
    """
    copied: list[SyncFile] = []
    for index, item in enumerate(files):
        if replace:
            pass
        elif item.mode == "keep" and _exists(ui, image, item.to):
            ui.info(f"{item.to} 已在设备上，按 keep 保留")
            continue
        elif item.mode == "merge" and _exists(ui, image, item.to):
            existing = work_dir / f"merge-device-{index:03d}.cfg"
            channel.run(
                ["mcopy", "-o", "-i", str(image), f"::{item.to}", str(existing)],
                purpose=f"读取 {item.to}",
                ui=ui,
            )
            try:
                device_text = existing.read_text(encoding="utf-8")
                source_text = item.source.read_text(encoding="utf-8")
                result = simpleinit.merge(
                    device_text,
                    source_text,
                    device_label=f"设备 {item.to}",
                    source_label=str(item.source),
                )
            except UnicodeDecodeError as exc:
                raise GlovesError(
                    f"{item.to} 无法按 UTF-8 合并；用 --replace 以仓库文件覆盖"
                ) from exc
            if not result.added:
                ui.info(f"{item.to} 已含仓库条目，保留设备内容")
                continue
            merged = work_dir / f"merge-result-{index:03d}.cfg"
            merged.write_text(result.text, encoding="utf-8", newline="")
            ui.info(f"{item.to} 合并 {len(result.added)} 个仓库新增条目")
            item = SyncFile(to=item.to, source=merged, mode="replace")
        _ensure_dirs(ui, image, item.to)
        channel.run(
            ["mcopy", "-o", "-i", str(image), str(item.source), f"::{item.to}"],
            purpose=f"写入 {item.to}",
            ui=ui,
        )
        copied.append(item)
    return copied


def _ensure_dirs(ui: Ui, image: Path, target: str) -> None:
    """按路径逐级建目录；已存在的一级跳过。"""
    current = ""
    for part in PurePosixPath(target).parts[:-1]:
        if part == "/":
            continue
        current += f"/{part}"
        if _exists(ui, image, current):
            continue
        channel.run(
            ["mmd", "-i", str(image), f"::{current}"],
            purpose=f"建立目录 {current}",
            ui=ui,
        )


def _exists(ui: Ui, image: Path, target: str) -> bool:
    """卷内是否已有这个文件或目录。mdir 在缺项时报错，这里把它当作「没有」。"""
    try:
        channel.run(["mdir", "-i", str(image), f"::{target}"], purpose=f"查找 {target}", ui=ui)
    except GlovesError:
        return False
    return True
