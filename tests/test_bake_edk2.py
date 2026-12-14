# SPDX-License-Identifier: GPL-3.0-or-later
"""edk2 切片：头版本 1 的字段、段布局与 BootShim 拼接。"""

from __future__ import annotations

import struct
import zlib
from pathlib import Path

from support import require

from gloves.cli import main

# 假的固件与设备树：字节数与真实产物不同，便于核对段长度与拼接顺序
FD_BYTES = bytes(range(256)) * 8
SHIM_BYTES = b"SHIM-BYTES\n"
DTB_BYTES = bytes(range(64)) * 4

RECIPE = """schema: 1
device: demo
system: edk2
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    firmware:
      version: "1.0"
      source: prebuilt
  pantry: []
slices:
  - name: edk2
    format: edk2
    fd: "@ingredient:firmware/SM8250_UEFI.fd"
    bootshim: "@ingredient:firmware/BootShim.bin"
    dtb: board.dtb
    cmdline: "console=ttyMSM0"
    os_version: "16.0.0"
    os_patch_level: "2025-11"
"""

# 头版本 1 的字段偏移，见 mkbootimg 的 boot_img_hdr_v1
OFF_KERNEL_SIZE = 8
OFF_KERNEL_ADDR = 12
OFF_RAMDISK_SIZE = 16
OFF_RAMDISK_ADDR = 20
OFF_SECOND_SIZE = 24
OFF_TAGS_ADDR = 32
OFF_PAGESIZE = 36
OFF_HEADER_VERSION = 40
OFF_OS_VERSION = 44
OFF_CMDLINE = 64
CMDLINE_LEN = 512
# v2 在 extra_cmdline 之后接了 dtb 两段；edk2 切片用头版本 1，这两项应当为 0
OFF_DTB_SIZE = 1648
OFF_DTB_ADDR = 1652


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path) -> None:
    write(root, "ingredient/firmware/1.0/SM8250_UEFI.fd", FD_BYTES)
    write(root, "ingredient/firmware/1.0/BootShim.bin", SHIM_BYTES)
    write(root, "recipe/demo/edk2/board.dtb", DTB_BYTES)
    write(root, "recipe/demo/edk2/recipe.yaml", RECIPE)


def bake(root: Path) -> int:
    require("cp", "git", "make", "mkbootimg")
    return main(["-r", str(root), "--color", "never", "bake", "demo/edk2"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


def test_头部字段与段布局(tmp_path: Path, capsys) -> None:
    """ABL 只认头版本 1 加尾部追加设备树的写法：段长、地址与页大小逐项核对。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = only_loaf(tmp_path) / "edk2" / "payload.img"
    data = payload.read_bytes()
    assert data[:8] == b"ANDROID!"

    page = u32(data, OFF_PAGESIZE)
    assert page == 2048
    assert u32(data, OFF_HEADER_VERSION) == 1
    # 三个偏移全 0：地址就是 mkbootimg 的缺省基址，与 edk2-msm 自带的打包脚本相同
    assert u32(data, OFF_KERNEL_ADDR) == 0x10000000
    assert u32(data, OFF_RAMDISK_ADDR) == 0x10000000
    assert u32(data, OFF_TAGS_ADDR) == 0x10000000
    # 设备树在 kernel 段尾部，dtb 段留空
    assert u32(data, OFF_DTB_SIZE) == 0
    assert struct.unpack_from("<Q", data, OFF_DTB_ADDR)[0] == 0
    # 空 ramdisk 占一个换行，build.sh 拼镜像时也是这个写法
    assert u32(data, OFF_RAMDISK_SIZE) == 1
    assert u32(data, OFF_SECOND_SIZE) == 0

    cmdline = data[OFF_CMDLINE : OFF_CMDLINE + CMDLINE_LEN].split(b"\x00", 1)[0]
    assert cmdline.decode() == "console=ttyMSM0"
    # os_version 一个字段同时包含版本与补丁级别：各占 7 位，档位自高到低排列
    os_version = u32(data, OFF_OS_VERSION)
    assert os_version >> 25 == 16
    assert (os_version >> 18) & 0x7F == 0
    assert (os_version >> 11) & 0x7F == 0
    # 补丁级别写成 (年 - 2000) << 4 | 月
    assert os_version & 0x7FF == ((2025 - 2000) << 4) | 11

    kernel_size = u32(data, OFF_KERNEL_SIZE)
    kernel = data[page : page + kernel_size]
    # kernel 段是 gzip 的 BootShim + FD，设备树的字节紧跟在 gzip 流之后
    stream = zlib.decompressobj(zlib.MAX_WBITS + 16)
    assert stream.decompress(kernel) == SHIM_BYTES + FD_BYTES
    assert stream.unused_data == DTB_BYTES


def test_两次构建得到相同的_payload(tmp_path: Path, capsys) -> None:
    """gzip 的时间戳固定为 0，同一份输入连续构建两次的字节相同。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    payload = only_loaf(tmp_path) / "edk2" / "payload.img"
    first = payload.read_bytes()

    # 不带 --resume：bake 重新执行一遍，字节仍由输入决定
    assert bake(tmp_path) == 0, capsys.readouterr().err
    assert payload.read_bytes() == first
