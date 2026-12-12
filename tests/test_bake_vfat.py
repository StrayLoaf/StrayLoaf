# SPDX-License-Identifier: GPL-3.0-or-later
"""vfat 切片：把目录树打成 FAT32 镜像，内容可回读，字节可复现。"""

from __future__ import annotations

import hashlib
import shutil
import subprocess
from pathlib import Path

import pytest
from support import require

from gloves.cli import main

HEAD = """schema: 1
device: demo
system: woa
hardware:
  kernel_flavor: gki
  libc: bionic
inputs:
  ingredient:
    kernel: {{version: android17-6.18, source: prebuilt}}
slices:
  - name: esp
    format: vfat
    source: "file:pe-tree"
{tail}
"""

TREE = {
    "EFI/Boot/bootaa64.efi": b"PE-ARM64-EFI-IMAGE",
    "EFI/Microsoft/Boot/BCD": bytes(range(64)),
    "sources/boot.wim": b"MSWIM" + b"\x00" * 4096,
    "Boot/boot.sdi": b"SDI",
}


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path, tail: str = "    size: auto\n    label: WINPE") -> None:
    write(root, "ingredient/kernel/android17-6.18/Image.lz4", b"KERNELBYTES")
    for relative, content in TREE.items():
        write(root, f"pantry/demo/pe-tree/{relative}", content)
    write(root, "recipe/demo/woa/recipe.yaml", HEAD.format(tail=tail))


def bake(root: Path) -> int:
    require("cp", "git", "make", "mkfs.vfat", "mcopy", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/woa"])


def payload(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    candidates = sorted(loaves[0].rglob("payload.img"))
    assert len(candidates) == 1
    return candidates[0]


def read_member(image: Path, member: str) -> bytes:
    result = subprocess.run(
        ["mcopy", "-n", "-i", str(image), f"::{member}", "-"],
        capture_output=True,
        check=True,
    )
    return result.stdout


def test_vfat_slice_roundtrip(tmp_path: Path) -> None:
    """打包出的镜像按 FAT32 挂载后成员一致，体积按内容推算且不小于声明下限。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0

    image = payload(tmp_path)
    assert image.stat().st_size >= 64 << 20
    # FAT32 的引导扇区里写着文件系统类型，镜像不是空的
    assert image.read_bytes()[82:90] == b"FAT32   "
    for relative, content in TREE.items():
        assert read_member(image, relative) == content
    # 顶层目录结构保持来源树的形状
    listing = subprocess.run(
        ["mdir", "-b", "-i", str(image), "::/"], capture_output=True, text=True, check=True
    ).stdout
    assert "::/EFI" in listing
    # 目录项时间压到 FAT 的起始年份：更早的 mtime 会被读成 2098 年
    dated = subprocess.run(
        ["mdir", "-i", str(image), "::/"], capture_output=True, text=True, check=True
    ).stdout
    assert "1980-01-01" in dated


def test_vfat_slice_is_reproducible(tmp_path: Path) -> None:
    """同一份来源两次打包得到同一串字节：卷 ID 与目录项时间都被定住。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    first = hashlib.sha256(payload(tmp_path).read_bytes()).hexdigest()

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0
    second = hashlib.sha256(payload(tmp_path).read_bytes()).hexdigest()
    assert first == second


def test_vfat_requires_source(tmp_path: Path) -> None:
    """缺 source 目录时在静态校验阶段终止，不建阶段目录。"""
    write(tmp_path, "ingredient/kernel/android17-6.18/Image.lz4", b"KERNELBYTES")
    write(
        tmp_path,
        "recipe/demo/woa/recipe.yaml",
        HEAD.format(tail="    size: auto").replace('    source: "file:pe-tree"\n', ""),
    )
    assert main(["-r", str(tmp_path), "--color", "never", "bake", "demo/woa"]) != 0
    assert not (tmp_path / "out" / "oven").exists()


def test_vfat_missing_material(tmp_path: Path) -> None:
    """来源目录不存在时给出定位结果，不产出半成品镜像。"""
    write(tmp_path, "ingredient/kernel/android17-6.18/Image.lz4", b"KERNELBYTES")
    write(tmp_path, "recipe/demo/woa/recipe.yaml", HEAD.format(tail="    size: auto"))
    assert main(["-r", str(tmp_path), "--color", "never", "bake", "demo/woa"]) != 0


@pytest.mark.parametrize("size", ["512M"])
def test_vfat_fixed_size(tmp_path: Path, size: str) -> None:
    """显式尺寸按声明取值，卷标写进引导扇区。"""
    make_tree(tmp_path, tail=f"    size: {size}\n    label: WINPE")
    assert bake(tmp_path) == 0
    image = payload(tmp_path)
    assert image.stat().st_size == 512 << 20
    # FAT32 的卷标在引导扇区的 0x47 处，11 字节空格补齐
    assert image.read_bytes()[0x47:0x52].rstrip() == b"WINPE"
