# SPDX-License-Identifier: GPL-3.0-or-later
"""superpart：EDL 局部写的换算与 lpdump 解析。"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest
from support import require

from gloves import channel, superpart
from gloves.ui import Ui

MIB = 1 << 20

PRINTGPT = (
    "Qualcomm Sahara / Firehose Client V3.62 (c) B.Kerler 2018-2025.\n"
    "main - Mode detected: firehose\n\n"
    "Parsing Lun 0:\n\n"
    "GPT Table:\n"
    "-------------\n"
    "misc:                Offset 0x0000000002508000, Length 0x0000000000200000, "
    "Flags 0x0, UUID x, Type 0x1, Active False\n"
    "super:               Offset 0x0000000100000000, Length 0x0000000400000000, "
    "Flags 0x0, UUID x, Type 0x2, Active False\n"
    "userdata:            Offset 0x0000000500000000, Length 0x0000000400000000, "
    "Flags 0x0, UUID x, Type 0x3, Active False\n"
)

# 局部写用例把 super 放在偏移 0：假 EDL 的内存镜像只覆盖元数据区，按 LBA 0 读写
PRINTGPT_AT_ZERO = PRINTGPT.replace("Offset 0x0000000100000000", "Offset 0x0000000000000000")

LPDUMP = """Slot 0:
Metadata version: 10.0
Partition table:
------------------------
  Name: system
  Group: main
  Extents:
    0 .. 8191 linear super 2048
------------------------
  Name: vendor
  Group: main
  Extents:
    0 .. 4095 linear super 10240
------------------------
"""


def test_分区表解析带_lun(tmp_path: Path) -> None:
    entries = superpart.parse_gpt(PRINTGPT)
    assert set(entries) == {"misc", "super", "userdata"}
    assert entries["super"].offset == 0x100000000
    assert entries["super"].length == 0x400000000
    assert entries["super"].lun == 0


def test_同一分区出现在多个_lun_时终止() -> None:
    # 两份 LUN 都列出 super，写入位置因此无法确定
    text = (
        PRINTGPT
        + "Parsing Lun 4:\n\nGPT Table:\n------------\n"
        + "super:               Offset 0x0000000000000000, Length 0x0000000000010000, "
        + "Flags 0x0, UUID x, Type 0x2, Active False\n"
    )
    with pytest.raises(Exception) as info:
        superpart.parse_gpt(text)
    assert "出现多次" in str(info.value)


def test_extent_解析() -> None:
    extents = superpart.parse_lpdump(LPDUMP, "vendor")
    assert len(extents) == 1
    assert extents[0].first == 0
    assert extents[0].sectors == 4096
    assert extents[0].start == 10240


def test_缺少分区时终止() -> None:
    with pytest.raises(Exception) as info:
        superpart.parse_lpdump(LPDUMP, "product")
    assert "没有 product 的 extent" in str(info.value)


def test_写入位置换算() -> None:
    entry = superpart.GptEntry("super", 0, offset=0x100000000, length=0x400000000)
    extents = [superpart.Extent(first=0, last=4095, start=10240)]
    plan = superpart.plan("vendor", 2 * MIB, entry, extents)
    # 10240 个 512 字节扇区 = 1280 个 4096 字节扇区
    assert plan.write_lba == 0x100000000 // 4096 + 1280
    assert plan.sectors == 512
    assert plan.capacity == 2 * MIB


def test_多段_extent_拒绝局部写() -> None:
    entry = superpart.GptEntry("super", 0, offset=0, length=64 * MIB)
    extents = [
        superpart.Extent(first=0, last=1023, start=2048),
        superpart.Extent(first=1024, last=2047, start=8192),
    ]
    with pytest.raises(Exception) as info:
        superpart.plan("vendor", MIB, entry, extents)
    assert "分成 2 段" in str(info.value)


def test_超出容量时终止() -> None:
    entry = superpart.GptEntry("super", 0, offset=0, length=64 * MIB)
    extents = [superpart.Extent(first=0, last=4095, start=2048)]
    with pytest.raises(Exception) as info:
        superpart.plan("vendor", 4 * MIB, entry, extents)
    assert "超过逻辑分区容量" in str(info.value)


def test_起点未对齐时终止() -> None:
    entry = superpart.GptEntry("super", 0, offset=0, length=64 * MIB)
    extents = [superpart.Extent(first=0, last=4095, start=2049)]
    with pytest.raises(Exception) as info:
        superpart.plan("vendor", MIB, entry, extents)
    assert "不是 4096 的整数倍" in str(info.value)


def test_布局差异按成员列出() -> None:
    before = superpart.layout_map(LPDUMP)
    after = superpart.layout_map(LPDUMP.replace("10240", "20480"))
    assert set(before) == {"system", "vendor"}
    assert superpart.layout_diff(before, after) == "vendor: 设备 0..4095@10240，本地 0..4095@20480"
    assert superpart.layout_diff(before, before) == ""


def build_super(
    root: Path,
    vendor_bytes: bytes,
    *,
    name: str = "super.img",
    vendor_size: int = 2 * MIB,
    vendor_attrs: str = "readonly",
) -> Path:
    system = root / "system.img"
    vendor = root / "vendor.img"
    system.write_bytes(b"\x11" * (4 * MIB))
    vendor.write_bytes(vendor_bytes)
    out = root / name
    subprocess.run(
        [
            "lpmake",
            "--metadata-size",
            "65536",
            "--metadata-slots",
            "2",
            "--device",
            f"super:{64 * MIB}",
            "--super-name",
            "super",
            "--group",
            f"main:{16 * MIB}",
            "--partition",
            "system:readonly:4194304:main",
            "--partition",
            f"vendor:{vendor_attrs}:{vendor_size}:main",
            "--image",
            f"system={system}",
            "--image",
            f"vendor={vendor}",
            "--output",
            str(out),
        ],
        check=True,
        capture_output=True,
    )
    return out


class FakeEdl(channel.Edl):
    """假 EDL：设备上的 super 开头一段放在内存里，读写按 4096 字节扇区换算。

    只隔离设备读写，元数据仍由真实的 lpmake 生成、lpdump 解析。
    """

    def __init__(self, gpt: str, device: bytes) -> None:
        super().__init__(Ui("never"), Path("unused-loader"))
        self.gpt = gpt
        self.device = bytearray(device)

    def printgpt(self) -> str:
        return self.gpt

    def read(self, lba: int, sectors: int, out: Path, *, lun: int = 0) -> None:
        assert lun == 0
        start = lba * superpart.LBA
        out.write_bytes(bytes(self.device[start : start + sectors * superpart.LBA]))

    def write(self, lba: int, image: Path, *, lun: int = 0) -> None:
        assert lun == 0
        start = lba * superpart.LBA
        data = image.read_bytes()
        self.device[start : start + len(data)] = data


def test_元数据局部写覆盖两个槽(tmp_path: Path) -> None:
    require("lpmake", "lpdump")
    device_img = build_super(tmp_path, b"\x22" * (2 * MIB), name="device.img")
    local_img = build_super(tmp_path, b"\x33" * (2 * MIB), name="local.img", vendor_attrs="none")
    size = superpart.METADATA_BYTES
    edl = FakeEdl(PRINTGPT_AT_ZERO, device_img.read_bytes()[:size])

    superpart.write_super_metadata(edl, local_img, Ui("never"), tmp=tmp_path / ".tmp")

    assert bytes(edl.device[:size]) == local_img.read_bytes()[:size]
    assert superpart.METADATA_BYTES == 132 * 1024


def test_元数据局部写在布局不同时终止(tmp_path: Path) -> None:
    require("lpmake", "lpdump")
    device_img = build_super(tmp_path, b"\x22" * (2 * MIB), name="device.img")
    local_img = build_super(
        tmp_path,
        b"\x33" * (4 * MIB),
        name="local.img",
        vendor_size=4 * MIB,
        vendor_attrs="none",
    )
    size = superpart.METADATA_BYTES
    edl = FakeEdl(PRINTGPT_AT_ZERO, device_img.read_bytes()[:size])

    with pytest.raises(Exception) as info:
        superpart.write_super_metadata(edl, local_img, Ui("never"), tmp=tmp_path / ".tmp")
    assert "改用整片写入 super" in str(info.value)
    assert bytes(edl.device[:size]) == device_img.read_bytes()[:size]


def test_真实_super_的_extent_对应镜像内容(tmp_path: Path) -> None:
    require("lpmake", "lpdump")
    marker = bytes(range(256)) * (2 * MIB // 256)
    super_img = build_super(tmp_path, marker)

    meta = tmp_path / "super-meta.bin"
    meta.write_bytes(super_img.read_bytes()[: superpart.META_SECTORS * superpart.LBA])
    dump = subprocess.run(["lpdump", str(meta)], check=True, capture_output=True, text=True).stdout
    extents = superpart.parse_lpdump(dump, "vendor")
    entry = superpart.GptEntry("super", 0, offset=0, length=64 * MIB)
    plan = superpart.plan("vendor", 2 * MIB, entry, extents)

    offset = plan.write_lba * superpart.LBA
    assert super_img.read_bytes()[offset : offset + 2 * MIB] == marker
