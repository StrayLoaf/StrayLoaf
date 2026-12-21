# SPDX-License-Identifier: GPL-3.0-or-later
"""winpe-bootstrap.py 的设备块编码用例。

参照值是 Windows 11 24H2 ARM64 安装介质（``Win11_24H2_English_Arm64.iso``）里
``efi/microsoft/boot/bcd`` 的元素原字节：``31000003`` 是 ramdisk 选项里的起设备，
``11000001`` 是 Setup PE 条目的设备。bootmgr 按这套布局解析 ramdisk 设备，字节差
一个字段就退回状态码，因此逐字节比对参照 BCD。
"""

from __future__ import annotations

import importlib.util
from pathlib import Path
from types import ModuleType

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "tools/host/windows/winpe-bootstrap.py"

BOOT_DEVICE_REFERENCE = bytes.fromhex(
    "00000000000000000000000000000000"
    "05000000000000004800000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "000000000000000000000000000000000000000000000000"
)

RAMDISK_REFERENCE = bytes.fromhex(
    "c8dc1976fefad911b411000476eba25f0000000001000000a000000000000000"
    "0300000000000000000000000000000000000000000000000100000078000000"
    "0500000005000000000000004800000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000005c0073006f00750072006300650073005c006200"
    "6f006f0074002e00770069006d000000"
)


def load_tool() -> ModuleType:
    """工具以脚本形式提供，按文件路径载入。"""
    spec = importlib.util.spec_from_file_location("winpe_bootstrap", TOOL)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_起设备与参照一致() -> None:
    tool = load_tool()
    assert tool.boot_device() == BOOT_DEVICE_REFERENCE


def test_ramdisk设备与参照一致() -> None:
    tool = load_tool()
    assert tool.ramdisk_device(r"\sources\boot.wim") == RAMDISK_REFERENCE


def test_ramdisk设备的长度字段随路径变化() -> None:
    tool = load_tool()
    short = tool.ramdisk_device(r"\a.wim")
    long = tool.ramdisk_device(r"\a-longer-name.wim")
    assert len(long) - len(short) == (len(r"\a-longer-name.wim") - len(r"\a.wim")) * 2
    assert int.from_bytes(long[24:28], "little") == len(long) - 16
    assert int.from_bytes(long[60:64], "little") == len(long) - 56


def test_reg正文指向新建的条目与选项对象() -> None:
    tool = load_tool()
    text = tool.bcd_reg(r"\sources\boot.wim", r"\boot\boot.sdi")
    entry = tool.PE_ENTRY
    options = tool.RAMDISK_OPTIONS

    for key in (
        rf"[\Objects\{options}]",
        rf"[\Objects\{options}\Description]",
        rf"[\Objects\{options}\Elements]",
        rf"[\Objects\{entry}]",
        rf"[\Objects\{entry}\Description]",
        rf"[\Objects\{entry}\Elements]",
    ):
        assert key in text

    assert f'[\\Objects\\{options}\\Elements\\32000004]\n"Element"="\\\\boot\\\\boot.sdi"' in text
    policy = (
        rf"[\Objects\{entry}\Elements\250000c2]" + "\n" + '"Element"=hex(3):01,00,00,00,00,00,00,00'
    )
    assert policy in text
    assert tool.hex_binary(tool.ramdisk_device(r"\sources\boot.wim")) in text
    assert '"Element"="\\\\windows\\\\system32\\\\boot\\\\winload.efi"' in text
    assert f'"Element"="{entry}"' in text
