#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""从内核模块 ELF 提取导出符号与 CRC，生成 modpost 使用的 symvers。

模块把导出符号的元数据分布在 __ksymtab、__kcrctab、__kflagstab 与
__ksymtab_strings 节里：每个符号对应 __ksymtab_<名>、__crc_<名>、__flags_<名>
与 __kstrtabns_<名> 四个局部符号。脚本按符号表定位节内数据，输出与
Module.symvers 相同格式的记录，供混合构建在 modpost 之前并入符号输入。

用法：

    python3 tools/host/qcom/ko-symvers.py --output system_dlkm.symvers *.ko
"""

from __future__ import annotations

import argparse
import struct
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Never

ELF_MAGIC = b"\x7fELF"
ELFCLASS64 = 2
ELFDATA2LSB = 1
ET_REL = 1
SHT_SYMTAB = 2
ELF_HEADER = struct.Struct("<HHIQQQIHHHHHH")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
SYMBOL_ENTRY = struct.Struct("<IBBHQQ")
UINT32 = struct.Struct("<I")


@dataclass(frozen=True)
class Section:
    name: str
    kind: int
    offset: int
    size: int
    link: int
    entsize: int


@dataclass(frozen=True)
class Export:
    name: str
    crc: int
    gpl: bool
    namespace: str
    module: str


def fail(message: str) -> Never:
    sys.exit(f"ko-symvers: {message}")


def c_string(blob: bytes, offset: int, end: int) -> str:
    """读取 NUL 结尾的字符串，越界时终止。"""
    if offset < 0 or offset >= end:
        fail(f"字符串偏移越界: 0x{offset:x}")
    stop = blob.find(b"\0", offset, end)
    if stop < 0:
        fail(f"字符串缺少 NUL 结尾: 0x{offset:x}")
    return blob[offset:stop].decode("utf-8", errors="strict")


def parse_sections(path: Path) -> tuple[bytes, list[Section], dict[str, Section]]:
    blob = path.read_bytes()
    if len(blob) < ELF_HEADER.size + 16 or blob[:4] != ELF_MAGIC:
        fail(f"{path}: 缺少 ELF 魔数")
    if blob[4] != ELFCLASS64 or blob[5] != ELFDATA2LSB:
        fail(f"{path}: 只支持 64 位小端 ELF")
    header = ELF_HEADER.unpack_from(blob, 16)
    e_type = header[0]
    e_shoff = header[5]
    e_shentsize = header[10]
    e_shnum = header[11]
    e_shstrndx = header[12]
    if e_type != ET_REL:
        fail(f"{path}: 目标文件类型 {e_type} 与 ET_REL 不符")
    if e_shoff == 0 or e_shnum == 0 or e_shentsize < SECTION_HEADER.size:
        fail(f"{path}: 缺少有效的节头表")
    if e_shstrndx >= e_shnum:
        fail(f"{path}: 节名表索引越界: {e_shstrndx}")

    raw: list[tuple[int, ...]] = []
    for index in range(e_shnum):
        offset = e_shoff + index * e_shentsize
        if offset + SECTION_HEADER.size > len(blob):
            fail(f"{path}: 节头表越过文件末尾")
        raw.append(SECTION_HEADER.unpack_from(blob, offset))

    shstr = raw[e_shstrndx]
    shstr_offset = shstr[4]
    shstr_size = shstr[5]
    shstr_end = shstr_offset + shstr_size
    if shstr_end > len(blob):
        fail(f"{path}: 节名表越过文件末尾")

    sections: list[Section] = []
    by_name: dict[str, Section] = {}
    for fields in raw:
        name = c_string(blob, shstr_offset + fields[0], shstr_end)
        section = Section(
            name=name,
            kind=fields[1],
            offset=fields[4],
            size=fields[5],
            link=fields[6],
            entsize=fields[9],
        )
        if section.offset + section.size > len(blob):
            fail(f"{path}: 节 {name} 越过文件末尾")
        sections.append(section)
        by_name[name] = section
    return blob, sections, by_name


def extract_exports(path: Path) -> list[Export]:
    blob, sections, by_name = parse_sections(path)
    symtab = by_name.get(".symtab")
    if symtab is None or symtab.kind != SHT_SYMTAB or symtab.entsize < SYMBOL_ENTRY.size:
        fail(f"{path}: 缺少有效的 .symtab")
    if symtab.link >= len(sections):
        fail(f"{path}: .symtab 的字符串表索引越界")
    strtab = sections[symtab.link]

    symbols: dict[str, tuple[Section, int]] = {}
    export_names: set[str] = set()
    count = symtab.size // symtab.entsize
    for index in range(count):
        offset = symtab.offset + index * symtab.entsize
        st_name, _, _, st_shndx, st_value, _ = SYMBOL_ENTRY.unpack_from(blob, offset)
        name = c_string(blob, strtab.offset + st_name, strtab.offset + strtab.size)
        if not name or st_shndx >= len(sections):
            continue
        section = sections[st_shndx]
        symbols[name] = (section, st_value)
        if name.startswith("__ksymtab_"):
            if section.name != "__ksymtab":
                fail(f"{path}: {name} 落在 {section.name} 节")
            export_names.add(name[len("__ksymtab_") :])

    if not export_names:
        return []
    for required in ("__kcrctab", "__kflagstab", "__ksymtab_strings"):
        if required not in by_name:
            fail(f"{path}: 缺少 {required} 节")

    exports: list[Export] = []
    for name in sorted(export_names):
        crc = _read_crc(path, blob, symbols, name)
        gpl, namespace = _read_flags_and_namespace(path, blob, symbols, by_name, name)
        exports.append(Export(name=name, crc=crc, gpl=gpl, namespace=namespace, module=path.stem))
    return exports


def _read_crc(path: Path, blob: bytes, symbols: dict[str, tuple[Section, int]], name: str) -> int:
    entry = symbols.get(f"__crc_{name}")
    if entry is None:
        fail(f"{path}: 导出符号 {name} 缺少 __crc_{name}")
    section, value = entry
    if section.name != "__kcrctab" or value + UINT32.size > section.size:
        fail(f"{path}: __crc_{name} 未落在 __kcrctab 节内")
    return UINT32.unpack_from(blob, section.offset + value)[0]


def _read_flags_and_namespace(
    path: Path,
    blob: bytes,
    symbols: dict[str, tuple[Section, int]],
    by_name: dict[str, Section],
    name: str,
) -> tuple[bool, str]:
    flags_entry = symbols.get(f"__flags_{name}")
    if flags_entry is None:
        fail(f"{path}: 导出符号 {name} 缺少 __flags_{name}")
    flags_section, flags_value = flags_entry
    if flags_section.name != "__kflagstab" or flags_value >= flags_section.size:
        fail(f"{path}: __flags_{name} 未落在 __kflagstab 节内")
    flags = blob[flags_section.offset + flags_value]

    ns_entry = symbols.get(f"__kstrtabns_{name}")
    if ns_entry is None:
        fail(f"{path}: 导出符号 {name} 缺少 __kstrtabns_{name}")
    ns_section, ns_value = ns_entry
    strings = by_name["__ksymtab_strings"]
    if ns_section.name != "__ksymtab_strings":
        fail(f"{path}: __kstrtabns_{name} 未落在 __ksymtab_strings 节")
    namespace = c_string(blob, strings.offset + ns_value, strings.offset + strings.size)
    return bool(flags & 0x01), namespace


def format_symvers(exports: list[Export]) -> str:
    seen: dict[str, Export] = {}
    for export in exports:
        previous = seen.get(export.name)
        if previous is not None:
            fail(f"导出符号 {export.name} 重复: {previous.module} 与 {export.module}")
        seen[export.name] = export
    lines = [
        f"0x{export.crc:08x}\t{export.name}\t{export.module}\t"
        f"{'EXPORT_SYMBOL_GPL' if export.gpl else 'EXPORT_SYMBOL'}\t{export.namespace}\n"
        for export in sorted(exports, key=lambda item: item.name)
    ]
    return "".join(lines)


def main() -> None:
    parser = argparse.ArgumentParser(description="从内核模块 ELF 提取 symvers")
    parser.add_argument("--output", required=True, type=Path, help="输出的 symvers 路径")
    parser.add_argument("modules", nargs="+", type=Path, help="待提取的 .ko 文件")
    args = parser.parse_args()

    exports: list[Export] = []
    for module in args.modules:
        if not module.is_file():
            fail(f"模块缺失: {module}")
        exports.extend(extract_exports(module))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(format_symvers(exports), encoding="utf-8")


if __name__ == "__main__":
    main()
