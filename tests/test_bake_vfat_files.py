# SPDX-License-Identifier: GPL-3.0-or-later
"""vfat 切片的 files 段：把另一片 payload 与材料文件装进同一块 ESP。"""

from __future__ import annotations

import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

# 一片用 image 格式产出的引导镜像，再由 esp 装进 /aosp/；材料目录提供 /EFI/ 那一侧
HEAD = """schema: 1
device: demo
system: aosp
hardware:
  kernel_flavor: gki
  libc: bionic
inputs:
  ingredient:
    kernel: {version: android17-6.18, source: prebuilt}
slices:
  - name: bootimg
    format: image
    source: shared/boot.img
  - name: esp
    format: vfat
    size: 64M
    label: ESP
    source: shared/esp
    files:
      - {from: "@slice:bootimg", to: aosp/boot.img}
      - {from: shared/extra.txt, to: extra/note.txt}
"""

BOOT = b"ANDROID-BOOT-HEADER" + b"\x00" * 4096


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path) -> None:
    write(root, "ingredient/kernel/android17-6.18/Image", b"KERNELBYTES")
    write(root, "recipe/demo/aosp/shared/boot.img", BOOT)
    write(root, "recipe/demo/aosp/shared/extra.txt", "附加文件\n")
    write(root, "recipe/demo/aosp/shared/esp/EFI/Boot/bootaa64.efi", b"PE-ARM64")
    write(root, "recipe/demo/aosp/recipe.yaml", HEAD)


def bake(root: Path) -> int:
    require("cp", "git", "make", "mkfs.vfat", "mcopy", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/aosp"])


def payload(root: Path, name: str) -> Path:
    loaves = [p for p in (root / "out" / "loaf").iterdir() if p.is_dir()]
    assert len(loaves) == 1
    found = sorted(loaves[0].glob(f"{name}/payload.img"))
    assert len(found) == 1
    return found[0]


def read_member(image: Path, member: str) -> bytes:
    result = subprocess.run(
        ["mcopy", "-n", "-i", str(image), f"::{member}", "-"],
        capture_output=True,
        check=True,
    )
    return result.stdout


def test_vfat_files_from_slice_and_material(tmp_path: Path) -> None:
    """files 的两条来源都进镜像：@slice 取本次构建的 payload，相对路径取配方目录。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0

    image = payload(tmp_path, "esp")
    assert image.stat().st_size == 64 << 20
    assert read_member(image, "aosp/boot.img") == BOOT
    assert read_member(image, "extra/note.txt").decode() == "附加文件\n"
    # source 那一侧的树仍在，两处内容互不覆盖
    assert read_member(image, "EFI/Boot/bootaa64.efi") == b"PE-ARM64"


def test_vfat_files_without_source(tmp_path: Path) -> None:
    """只声明 files 时镜像里只有这几项，顶层目录按 to 的层级建出。"""
    make_tree(tmp_path)
    text = (tmp_path / "recipe/demo/aosp/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace("    source: shared/esp\n", "")
    write(tmp_path, "recipe/demo/aosp/recipe.yaml", text)
    assert bake(tmp_path) == 0

    image = payload(tmp_path, "esp")
    listing = subprocess.run(
        ["mdir", "-b", "-i", str(image), "::/"], capture_output=True, text=True, check=True
    ).stdout
    assert "::/aosp" in listing
    assert "::/EFI" not in listing
    assert read_member(image, "aosp/boot.img") == BOOT


def test_vfat_files_rejects_absolute_target(tmp_path: Path) -> None:
    """to 写成绝对路径时在静态校验阶段终止，不建阶段目录。"""
    make_tree(tmp_path)
    text = (tmp_path / "recipe/demo/aosp/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace("to: extra/note.txt", "to: /extra/note.txt")
    write(tmp_path, "recipe/demo/aosp/recipe.yaml", text)
    assert main(["-r", str(tmp_path), "--color", "never", "bake", "demo/aosp"]) != 0
    assert not (tmp_path / "out" / "oven").exists()
