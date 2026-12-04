#!/usr/bin/env python3
"""拆解 Android boot 与 DTBO 镜像。

boot 子命令按 boot image 头部拆分 kernel、ramdisk、second、recovery_dtbo
与内嵌 DTB。头部 v0、v1、v2 的字段位置不同，按版本分别计算各段偏移；
v3 及以上改用独立布局（页大小固定 4096，内核与 ramdisk 之外还有启动签名），
遇到时直接报错。

dtbo 子命令按 dt_table 格式导出每个覆盖层，文件名包含条目序号、dtb id
与 revision，便于和 `dtc -I dtb -O dts` 的输出对应。

用法：
  tools/host/android-image.py boot boot.img out/
  tools/host/android-image.py dtbo dtbo.img out/
"""

import argparse
import struct
import sys
from pathlib import Path

BOOT_MAGIC = b"ANDROID!"
DTBO_MAGIC = 0xD7B7AB1E
FDT_MAGIC = b"\xd0\x0d\xfe\xed"

# 各版本头部长度，用于计算第一段数据的起始页
BOOT_HEADER_SIZE = {0: 1632, 1: 1648, 2: 1660}

# v1 起新增 recovery_dtbo 与 header_size，v2 再新增 dtb 字段
RECOVERY_DTBO_SIZE_OFF = 1632
DTB_SIZE_OFF = 1648
DTB_ADDR_OFF = 1652


def align(value: int, page: int) -> int:
    return (value + page - 1) // page * page


def fail(message: str) -> None:
    raise SystemExit(message)


def take(data: bytes, start: int, size: int, label: str) -> bytes:
    if start < 0 or size < 0 or start + size > len(data):
        fail(f"{label}: 超出镜像范围 (offset={start}, size={size}, image={len(data)})")
    return data[start : start + size]


def write(outdir: Path, name: str, blob: bytes) -> None:
    path = outdir / name
    path.write_bytes(blob)
    print(f"{path} size={len(blob)}")


def extract_boot(image: Path, outdir: Path) -> None:
    data = image.read_bytes()
    if len(data) < 44:
        fail(f"{image}: 文件过短，不是 boot image")
    if data[:8] != BOOT_MAGIC:
        fail(f"{image}: magic 不符: {data[:8]!r}")

    (
        kernel_size,
        kernel_addr,
        ramdisk_size,
        ramdisk_addr,
        second_size,
        second_addr,
        tags_addr,
        page_size,
    ) = struct.unpack_from("<8I", data, 8)
    header_version = struct.unpack_from("<I", data, 40)[0]

    if header_version >= 3:
        fail(f"boot 头部 v{header_version} 使用独立布局，本工具仅支持 v0 至 v2")
    if page_size < 512 or page_size & (page_size - 1):
        fail(f"页大小异常: {page_size}")

    name = data[0x30:0x40].split(b"\0")[0].decode("utf-8", "replace")
    cmdline = data[0x40:0x240].split(b"\0")[0].decode("utf-8", "replace")

    recovery_dtbo_size = 0
    dtb_size = 0
    dtb_addr = 0
    if header_version >= 1:
        recovery_dtbo_size = struct.unpack_from("<I", data, RECOVERY_DTBO_SIZE_OFF)[0]
    if header_version >= 2:
        dtb_size = struct.unpack_from("<I", data, DTB_SIZE_OFF)[0]
        dtb_addr = struct.unpack_from("<I", data, DTB_ADDR_OFF)[0]

    print(f"header_version={header_version} page_size={page_size} name={name!r}")
    print(
        f"kernel={kernel_size} ramdisk={ramdisk_size} second={second_size} "
        f"recovery_dtbo={recovery_dtbo_size} dtb={dtb_size}"
    )
    print(
        f"kernel_addr={kernel_addr:#x} ramdisk_addr={ramdisk_addr:#x} "
        f"second_addr={second_addr:#x} tags_addr={tags_addr:#x}"
    )
    print(f"cmdline={cmdline}")

    outdir.mkdir(parents=True, exist_ok=True)

    # 头部占首部整页，之后各段依次按页对齐
    cursor = align(BOOT_HEADER_SIZE[header_version], page_size)

    if kernel_size:
        write(outdir, "kernel", take(data, cursor, kernel_size, "kernel"))
        cursor += align(kernel_size, page_size)
    if ramdisk_size:
        write(outdir, "ramdisk", take(data, cursor, ramdisk_size, "ramdisk"))
        cursor += align(ramdisk_size, page_size)
    if second_size:
        write(outdir, "second", take(data, cursor, second_size, "second"))
        cursor += align(second_size, page_size)
    if recovery_dtbo_size:
        write(
            outdir,
            "recovery_dtbo",
            take(data, cursor, recovery_dtbo_size, "recovery_dtbo"),
        )
        cursor += align(recovery_dtbo_size, page_size)

    if dtb_size:
        dtb = take(data, cursor, dtb_size, "dtb")
        if dtb[:4] != FDT_MAGIC:
            fail(f"内嵌 DTB magic 不符: {dtb[:4].hex()} (offset={cursor})")
        write(outdir, "dtb", dtb)
        print(f"dtb_addr={dtb_addr:#x}")


def extract_dtbo(image: Path, outdir: Path) -> None:
    data = image.read_bytes()
    if len(data) < 32:
        fail(f"{image}: 文件过短，不是 DTBO 镜像")

    (
        magic,
        total_size,
        header_size,
        entry_size,
        entry_count,
        entries_offset,
        page_size,
        version,
    ) = struct.unpack_from(">8I", data, 0)
    if magic != DTBO_MAGIC:
        fail(f"{image}: DTBO magic 不符: {magic:#x}")
    if entry_size < 32:
        fail(f"条目长度异常: {entry_size}")

    print(
        f"version={version} total_size={total_size} page_size={page_size} "
        f"header_size={header_size} entries_offset={entries_offset} "
        f"entry_size={entry_size} entries={entry_count}"
    )

    table_end = entries_offset + entry_count * entry_size
    if table_end > len(data):
        fail(f"条目表超出镜像范围: end={table_end}, image={len(data)}")

    outdir.mkdir(parents=True, exist_ok=True)

    for index in range(entry_count):
        offset = entries_offset + index * entry_size
        size, data_offset, dtb_id, rev = struct.unpack_from(">4I", data, offset)
        custom = data[offset + 16 : offset + entry_size]

        blob = take(data, data_offset, size, f"dtbo 条目 {index}")
        if blob[:4] != FDT_MAGIC:
            fail(f"dtbo 条目 {index} magic 不符: {blob[:4].hex()}")
        totalsize = struct.unpack_from(">I", blob, 4)[0]

        name = f"{index:03d}-id{dtb_id:08x}-rev{rev}.dtb"
        write(outdir, name, blob)
        print(f"  offset={data_offset:#x} custom={custom.hex()} fdt_totalsize={totalsize}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="拆解 Android boot 与 DTBO 镜像",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="示例：\n"
        "  android-image.py boot boot.img out/\n"
        "  android-image.py dtbo dtbo.img out/",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    boot = sub.add_parser("boot", help="拆分 boot image")
    boot.add_argument("image", type=Path)
    boot.add_argument("outdir", type=Path)

    dtbo = sub.add_parser("dtbo", help="导出 DTBO 镜像中的覆盖层")
    dtbo.add_argument("image", type=Path)
    dtbo.add_argument("outdir", type=Path)

    args = parser.parse_args()
    if args.command == "boot":
        extract_boot(args.image, args.outdir)
    else:
        extract_dtbo(args.image, args.outdir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
