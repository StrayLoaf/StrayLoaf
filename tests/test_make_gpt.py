# SPDX-License-Identifier: GPL-3.0-or-later
"""make-gpt.py 的用例：esp 改名扩容换类型之后，LUN 0 尾部的接续关系仍成立。

用例读取本机从设备读出的 ``dump/gpt-current``，缺失时跳过并说明理由。改动前的两份表先在
用例里核对 CRC，再看生成结果的条目、属性与唯一 GUID 的延续。
"""

from __future__ import annotations

import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path

import pytest

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "tools/host/qcom/make-gpt.py"
BASE = ROOT / "dump/gpt-current"
SECTOR = 4096
ESP_TYPE = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"


def entries(blob: bytes, header: bytes) -> dict[str, bytes]:
    count, size = (
        struct.unpack_from("<I", header, 0x50)[0],
        struct.unpack_from("<I", header, 0x54)[0],
    )
    offset = 0 if len(blob) < SECTOR else 2 * SECTOR
    table = blob[offset : offset + count * size]
    out = {}
    for index in range(count):
        entry = table[index * size : (index + 1) * size]
        if entry[:16] == b"\x00" * 16:
            continue
        out[entry[56:128].decode("utf-16-le").rstrip("\x00")] = entry
    return out


def check_header(header: bytes, table: bytes) -> None:
    assert header[:8] == b"EFI PART"
    assert struct.unpack_from("<I", header, 88)[0] == zlib.crc32(table) & 0xFFFFFFFF
    probe = bytearray(header)
    probe[16:20] = b"\x00" * 4
    size = struct.unpack_from("<I", probe, 0x0C)[0]
    assert struct.unpack_from("<I", header, 16)[0] == zlib.crc32(bytes(probe[:size])) & 0xFFFFFFFF


def bounds(entry: bytes) -> tuple[int, int]:
    return struct.unpack_from("<QQ", entry, 32)


@pytest.fixture
def generated(tmp_path: Path) -> dict[str, bytes]:
    if not (BASE / "lun0-primary.bin").is_file():
        pytest.skip("缺少 dump/gpt-current，先按 tools/host/edl-dby.sh 备份 LUN 0 的分区表")
    out = tmp_path / "gpt"
    result = subprocess.run(
        [sys.executable, str(TOOL), "--base", str(BASE), "--out", str(out)],
        capture_output=True,
        text=True,
    )
    assert result.returncode == 0, result.stderr
    primary = (out / "lun0-primary.bin").read_bytes()
    backup = (out / "lun0-backup.bin").read_bytes()
    return {
        "primary": primary,
        "backup": backup,
        "phead": primary[SECTOR : 2 * SECTOR],
        "bhead": backup[(len(backup) // SECTOR - 1) * SECTOR :],
        "base": (BASE / "lun0-primary.bin").read_bytes(),
    }


def test_headers_and_mirror(generated: dict[str, bytes]) -> None:
    """主备两份表的头部 CRC 与条目 CRC 都对，主备条目逐字节相同。"""
    primary = generated["primary"]
    phead = generated["phead"]
    count, size = struct.unpack_from("<I", phead, 0x50)[0], struct.unpack_from("<I", phead, 0x54)[0]
    table = primary[2 * SECTOR : 2 * SECTOR + count * size]
    check_header(generated["phead"], table)
    check_header(generated["bhead"], generated["backup"][0 : count * size])
    assert primary[2 * SECTOR : 2 * SECTOR + count * size] == generated["backup"][0 : count * size]
    # 保护性 MBR 与主表头之间的那块引导代码原样保留
    assert primary[510:512] == b"\x55\xaa"
    assert primary[:SECTOR] == generated["base"][:SECTOR]


def test_esp_type_size_and_attributes(generated: dict[str, bytes]) -> None:
    """esp 用 ESP 的类型 GUID、512 MiB、属性 0，唯一 GUID 沿用改名前的条目。"""
    new = entries(generated["primary"], generated["phead"])
    old = entries(generated["base"], generated["base"][SECTOR : 2 * SECTOR])
    esp = new["esp"]
    assert str(uuid.UUID(bytes_le=esp[0:16])) == ESP_TYPE
    first, last = bounds(esp)
    assert (last - first + 1) * SECTOR == 512 << 20
    assert struct.unpack_from("<Q", esp, 48)[0] == 0
    assert esp[16:32] == old["staging"][16:32]
    assert "staging" not in new


def test_tail_chain_is_contiguous(generated: dict[str, bytes]) -> None:
    """esp 接在 super 之后，四份 recovery 伴随分区与 ramdisk 依次接续，userdata 吃到最后。"""
    new = entries(generated["primary"], generated["phead"])
    last_usable = struct.unpack_from("<Q", generated["phead"], 0x30)[0]
    order = ["super", "esp", "recovery_vbmeta", "recovery", "recovery_ramdisk"]
    order += ["recovery_vendor", "ramdisk", "userdata"]
    cursor = bounds(new["super"])[0]
    for name in order:
        first, last = bounds(new[name])
        assert first == cursor, f"{name} 的起点没有接在上一个分区之后"
        assert last >= first
        cursor = last + 1
    assert bounds(new["userdata"])[1] == last_usable
    # super 及其之前的分区字节保持原样
    old = entries(generated["base"], generated["base"][SECTOR : 2 * SECTOR])
    moved = {"staging", "recovery_vbmeta", "recovery", "recovery_ramdisk"}
    moved |= {"recovery_vendor", "ramdisk", "userdata"}
    for name, entry in old.items():
        if name in moved:
            continue
        assert new[name] == entry, f"{name} 被意外改动"
