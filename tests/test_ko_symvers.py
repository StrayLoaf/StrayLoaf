# SPDX-License-Identifier: GPL-3.0-or-later
"""GKI 混合构建辅助脚本的用例：模块导出符号提取与 modpost 模块清单过滤。"""

from __future__ import annotations

import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SYMVERS_TOOL = ROOT / "tools/host/qcom/ko-symvers.py"
FILTER_TOOL = ROOT / "tools/host/qcom/modpost-filter.py"

ELF_HEADER = struct.Struct("<HHIQQQIHHHHHH")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
SYMBOL_ENTRY = struct.Struct("<IBBHQQ")


def build_ko(path: Path, exports: list[tuple[str, int, bool, str]]) -> Path:
    """构造一份带新式导出节的最小 64 位小端 ET_REL 模块。"""
    ksymtab_strings = bytearray()
    namespace_offsets: dict[str, int] = {}
    for name, _, _, namespace in exports:
        namespace_offsets[name] = len(ksymtab_strings)
        ksymtab_strings += namespace.encode() + b"\0"

    ksymtab = b"\0" * (12 * len(exports))
    kcrctab = b"".join(struct.pack("<I", crc) for _, crc, _, _ in exports)
    kflagstab = bytes(1 if gpl else 0 for _, _, gpl, _ in exports)

    symbols: list[tuple[str, int, int]] = []
    for index, (name, _, _, _) in enumerate(exports):
        symbols.append((f"__ksymtab_{name}", 1, index * 12))
        symbols.append((f"__crc_{name}", 2, index * 4))
        symbols.append((f"__flags_{name}", 3, index))
        symbols.append((f"__kstrtabns_{name}", 4, namespace_offsets[name]))

    strtab = bytearray(b"\0")
    name_offsets: dict[str, int] = {"": 0}
    for name, _, _ in symbols:
        name_offsets[name] = len(strtab)
        strtab += name.encode() + b"\0"
    symtab = bytearray(SYMBOL_ENTRY.pack(0, 0, 0, 0, 0, 0))
    for name, section, value in symbols:
        symtab += SYMBOL_ENTRY.pack(name_offsets[name], 0, 0, section, value, 0)

    section_names = [
        "",
        "__ksymtab",
        "__kcrctab",
        "__kflagstab",
        "__ksymtab_strings",
        ".symtab",
        ".strtab",
        ".shstrtab",
    ]
    shstrtab = bytearray(b"\0")
    section_name_offsets: dict[str, int] = {"": 0}
    for name in section_names[1:]:
        section_name_offsets[name] = len(shstrtab)
        shstrtab += name.encode() + b"\0"

    datas = [
        b"",
        ksymtab,
        kcrctab,
        kflagstab,
        bytes(ksymtab_strings),
        bytes(symtab),
        bytes(strtab),
        bytes(shstrtab),
    ]
    kinds = [0, 1, 1, 1, 1, 2, 3, 3]
    links = [0, 0, 0, 0, 0, 6, 0, 0]
    entsizes = [0, 0, 0, 0, 0, SYMBOL_ENTRY.size, 0, 0]

    offset = ELF_HEADER.size + 16
    offsets = []
    for data in datas:
        if not data:
            offsets.append(0)
            continue
        offset = (offset + 7) & ~7
        offsets.append(offset)
        offset += len(data)
    section_offset = (offset + 7) & ~7
    blob = bytearray(section_offset + len(datas) * SECTION_HEADER.size)
    header = (
        b"\x7fELF"
        + bytes([2, 1, 1, 0])
        + bytes(8)
        + ELF_HEADER.pack(1, 183, 1, 0, 0, section_offset, 0, 64, 0, 0, 64, len(datas), 7)
    )
    blob[:64] = header
    for data, offset_value in zip(datas, offsets, strict=True):
        if data:
            blob[offset_value : offset_value + len(data)] = data
    for index, name in enumerate(section_names):
        SECTION_HEADER.pack_into(
            blob,
            section_offset + index * SECTION_HEADER.size,
            section_name_offsets[name],
            kinds[index],
            0,
            0,
            offsets[index],
            len(datas[index]),
            links[index],
            0,
            1,
            entsizes[index],
        )
    path.write_bytes(bytes(blob))
    return path


def test_提取导出符号与_crc(tmp_path: Path) -> None:
    ko = build_ko(
        tmp_path / "demo.ko",
        [("beta", 0xDEADBEEF, True, "my_ns"), ("alpha", 0x00000001, False, "")],
    )
    output = tmp_path / "system_dlkm.symvers"
    subprocess.run(
        [sys.executable, str(SYMVERS_TOOL), "--output", str(output), str(ko)],
        check=True,
    )
    assert output.read_text(encoding="utf-8") == (
        "0x00000001\talpha\tdemo\tEXPORT_SYMBOL\t\n"
        "0xdeadbeef\tbeta\tdemo\tEXPORT_SYMBOL_GPL\tmy_ns\n"
    )


def test_modpost_过滤官方同名模块(tmp_path: Path) -> None:
    order = tmp_path / "modules.order"
    order.write_text(
        "lib/crypto/libarc4.o\n"
        "drivers/power/sequencing/pwrseq-core.o\n"
        "drivers/power/sequencing/pwrseq-qcom-wcn.o\n",
        encoding="utf-8",
    )
    skip = tmp_path / "system_dlkm.modules"
    skip.write_text("libarc4\npwrseq-core\n", encoding="utf-8")
    record = tmp_path / "argv.txt"
    real = tmp_path / "modpost"
    real.write_text(
        f"#!{sys.executable}\n"
        "import sys\n"
        "from pathlib import Path\n"
        f"Path({str(record)!r}).write_text('|'.join(sys.argv[1:]), encoding='utf-8')\n",
        encoding="utf-8",
    )
    real.chmod(0o755)
    env = {
        **os.environ,
        "GKI_MODPOST_REAL": str(real),
        "GKI_MODPOST_SKIP_FILE": str(skip),
    }
    output = tmp_path / "modules-only.symvers"
    result = subprocess.run(
        [
            sys.executable,
            str(FILTER_TOOL),
            "-m",
            "-T",
            str(order),
            "-o",
            str(output),
        ],
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stderr
    assert order.read_text(encoding="utf-8") == "drivers/power/sequencing/pwrseq-qcom-wcn.o\n"
    assert record.read_text(encoding="utf-8").split("|") == [
        "-m",
        "-T",
        str(order),
        "-o",
        str(output),
    ]
