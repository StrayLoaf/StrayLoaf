#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""按目标布局生成 LUN 0 的主备 GPT，只写文件，不写入设备。

基线取设备当前的整块表备份（``dump/gpt-current``），`super` 及其之前的厂商分区原样沿用，
只重排 `super` 之后的一段：`staging` 改名 `esp` 并扩到 512 MiB、类型换成 ESP 的
``C12A7328-F81F-11D2-BA4B-00A0C93EC93B``、属性位清零；`recovery` 与其三份伴随分区、`ramdisk`
依次后移 257 MiB；`userdata` 起点随之后移，长度缩到最后一个可用扇区。

类型 GUID 用于识别分区用途，唯一 GUID 保留原值：它自原厂 ``patch`` 分区一路沿用，
备份核对与前后两版表的对照都靠这一项保持连续。改名的分区沿用旧条目的唯一 GUID。

用法：tools/host/qcom/make-gpt.py [--base dump/gpt-current] [--out .tmp/gpt-esp]
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

SECTOR = 4096
MIB = 1024**2
ENTRY_SIZE = 128

# ESP 的类型 GUID（UEFI 规范 5.3 节），磁盘上按混合字节序存储
ESP_TYPE = struct.pack("<IHH8s", 0xC12A7328, 0xF81F, 0x11D2, bytes.fromhex("BA4B00A0C93EC93B"))

# super 之后的分区：名称与容量，容量为 None 时占用剩余空间
TAIL = [
    ("esp", 512 * MIB),
    ("recovery_vbmeta", 1 * MIB),
    ("recovery", 128 * MIB),
    ("recovery_ramdisk", 36 * MIB),
    ("recovery_vendor", 24 * MIB),
    ("ramdisk", 2 * MIB),
    ("userdata", None),
]

# 新名字 -> 基线里提供模板的条目名
TEMPLATE = {"esp": "staging"}


def crc32(blob: bytes) -> int:
    return zlib.crc32(blob) & 0xFFFFFFFF


def u32(blob: bytes, off: int) -> int:
    return struct.unpack_from("<I", blob, off)[0]


def u64(blob: bytes, off: int) -> int:
    return struct.unpack_from("<Q", blob, off)[0]


def set_header_crc(header: bytearray) -> None:
    """UEFI 只对 header_size 字节做 CRC，扇区尾部的填充不参与。"""
    size = u32(header, 0x0C)
    header[16:20] = b"\x00" * 4
    struct.pack_into("<I", header, 16, crc32(bytes(header[:size])))


def parse_entries(blob: bytes, count: int, size: int) -> list[tuple[str, bytes]]:
    out = []
    for i in range(count):
        entry = blob[i * size : (i + 1) * size]
        if entry[:16] == b"\x00" * 16:
            continue
        out.append((entry[56:128].decode("utf-16-le").rstrip("\x00"), entry))
    return out


def retype(entry: bytes, kind: bytes, *, clear_attrs: bool) -> bytes:
    """换类型 GUID、按需把属性位清零，唯一 GUID 与名字以外的一切保持原样。"""
    out = bytearray(entry)
    out[0:16] = kind
    if clear_attrs:
        struct.pack_into("<Q", out, 48, 0)
    return bytes(out)


def rename(entry: bytes, name: str) -> bytes:
    raw = name.encode("utf-16-le")
    if len(raw) > 72:
        raise SystemExit(f"名字过长：{name}")
    out = bytearray(entry)
    out[56:128] = raw + b"\x00" * (72 - len(raw))
    return bytes(out)


def check(header: bytes, entries: bytes, label: str) -> None:
    if header[:8] != b"EFI PART":
        raise SystemExit(f"{label} 缺少 GPT 头签名")
    count, size = u32(header, 0x50), u32(header, 0x54)
    if size * count != len(entries):
        raise SystemExit(f"{label} 的分区项数组长度与头部声明不符")
    if u32(header, 88) != crc32(entries):
        raise SystemExit(f"{label} 的分区项 CRC 不符")
    want = u32(header, 16)
    probe = bytearray(header)
    probe[16:20] = b"\x00" * 4
    if crc32(bytes(probe[: u32(probe, 0x0C)])) != want:
        raise SystemExit(f"{label} 的头部 CRC 不符")


def main() -> int:
    repo = Path(__file__).resolve().parents[3]
    ap = argparse.ArgumentParser(description="生成 LUN 0 的目标分区表")
    ap.add_argument("--base", default=str(repo / "dump/gpt-current"), help="基线表的备份目录")
    ap.add_argument("--out", default=str(repo / ".tmp/gpt-esp"), help="输出目录")
    args = ap.parse_args()

    base, out = Path(args.base), Path(args.out)
    primary = bytearray((base / "lun0-primary.bin").read_bytes())
    backup = bytearray((base / "lun0-backup.bin").read_bytes())
    if primary[510:512] != b"\x55\xaa":
        raise SystemExit("主表缺少保护性 MBR 签名")

    phead = primary[SECTOR : 2 * SECTOR]
    count, size = u32(phead, 0x50), u32(phead, 0x54)
    if size != ENTRY_SIZE:
        raise SystemExit(f"分区项大小 {size} 与预期的 {ENTRY_SIZE} 不符")
    entries_bytes = count * size
    last_usable = u64(phead, 0x30)
    backup_lba = u64(phead, 0x20)

    head_entries = parse_entries(primary[2 * SECTOR : 2 * SECTOR + entries_bytes], count, size)
    known = dict(head_entries)
    if "super" not in known:
        raise SystemExit("基线里没有 super 分区")

    # super 及其之前的条目原样沿用，起点从 super 的末尾接上
    kept: list[tuple[str, bytes]] = []
    cursor = None
    for name, entry in head_entries:
        kept.append((name, entry))
        if name == "super":
            # 分区项在头部：唯一 GUID 16 字节，起止 LBA 各 8 字节，属性 8 字节紧随
            cursor = u64(entry, 40) + 1
            break
    if cursor is None:
        raise SystemExit("super 不在基线条目的连续段里")

    tail: list[tuple[str, int, int]] = []
    for name, length in TAIL:
        if name == "userdata":
            sectors = last_usable - cursor + 1
            if sectors <= 0:
                raise SystemExit("可用空间不足，userdata 长度为负")
        else:
            sectors = length // SECTOR
        template = TEMPLATE.get(name, name)
        if template not in known:
            raise SystemExit(f"基线里缺少模板分区：{template}")
        entry = rename(known[template], name)
        if name == "esp":
            entry = retype(entry, ESP_TYPE, clear_attrs=True)
        tail.append((name, cursor, sectors))
        kept.append((name, entry))
        cursor += sectors

    if cursor - 1 != last_usable:
        raise SystemExit(f"布局没有覆盖到最后一个可用扇区：{cursor - 1} != {last_usable}")
    if len(kept) > count:
        raise SystemExit(f"条目数 {len(kept)} 超过表容量 {count}")

    blob = bytearray(entries_bytes)
    # 逐条填入：前段沿用原条目，后段按计算出的起点与长度改写
    positions = {name: (first, sectors) for name, first, sectors in tail}
    for i, (name, entry) in enumerate(kept):
        if name in positions:
            first, sectors = positions[name]
            entry = bytearray(entry)
            struct.pack_into("<QQ", entry, 32, first, first + sectors - 1)
            entry = bytes(entry)
        blob[i * size : (i + 1) * size] = entry

    phead = bytearray(phead)
    struct.pack_into("<I", phead, 88, crc32(bytes(blob)))
    set_header_crc(phead)
    primary[SECTOR : 2 * SECTOR] = phead
    primary[2 * SECTOR : 2 * SECTOR + entries_bytes] = blob

    bhead_off = (len(backup) // SECTOR - 1) * SECTOR
    bhead = bytearray(backup[bhead_off : bhead_off + SECTOR])
    if u64(bhead, 0x18) != backup_lba:
        raise SystemExit("备表头部的自身位置与主表声明的备用位置不一致")
    if u64(bhead, 0x48) != u64(backup_head(backup), 0x48):
        raise SystemExit("备表的分区项位置与备表头部不一致")
    struct.pack_into("<I", bhead, 88, crc32(bytes(blob)))
    set_header_crc(bhead)
    backup[bhead_off : bhead_off + SECTOR] = bhead
    backup[0:entries_bytes] = blob

    check(primary[SECTOR : 2 * SECTOR], bytes(blob), "主表")
    check(backup_head(backup), bytes(blob), "备表")

    out.mkdir(parents=True, exist_ok=True)
    (out / "lun0-primary.bin").write_bytes(primary)
    (out / "lun0-backup.bin").write_bytes(backup)

    print(f"输出 {out}，共 {len(kept)} 条")
    for name, first, sectors in tail:
        span = f"LBA {first}..{first + sectors - 1}"
        print(f"  {name:<18} {span:<26} {sectors * SECTOR / MIB:>9.1f} MiB")
    print(f"备用表位于 LBA {backup_lba}，分区项位于 LBA {u64(backup_head(backup), 0x48)}")
    return 0


def backup_head(backup: bytes) -> bytes:
    off = (len(backup) // SECTOR - 1) * SECTOR
    return backup[off : off + SECTOR]


if __name__ == "__main__":
    sys.exit(main())
