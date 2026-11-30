# SPDX-License-Identifier: GPL-3.0-or-later
"""AVB：每片自己的 footer 与收进描述符表的 vbmeta。"""

from __future__ import annotations

import json
import re
import shutil
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

RECIPE = """schema: 1
device: demo
system: gki
hardware:
  kernel_flavor: gki
  libc: bionic
  partitions: {boot: 2M, vbmeta: 64K}
inputs:
  ingredient:
    kernel:
      version: k1
      source: prebuilt
  pantry: []
slices:
  - name: boot
    format: android-boot
    slots: ab
    header_version: 4
    kernel: "@ingredient:kernel/Image"
    avb: {size: 1M}
  - name: vbmeta
    format: vbmeta
    slots: ab
    chain: ["@slice:boot"]
    flags: 2
    props: {strayloaf_loaf_id: demo}
"""


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path, *, recipe: str = RECIPE) -> None:
    write(root, "ingredient/kernel/k1/Image", b"KERNELBYTES")
    write(root, "recipe/demo/gki/recipe.yaml", recipe)


def bake(root: Path) -> int:
    require("git", "cp", "mkbootimg", "avbtool", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def info(path: Path) -> str:
    result = subprocess.run(
        ["avbtool", "info_image", "--image", str(path)],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout


def test_footer_按分区尺寸补齐并带哈希描述(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = loaf(tmp_path) / "boot_a" / "payload.img"
    assert payload.stat().st_size == 1048576
    text = info(payload)
    assert "Hash descriptor:" in text
    assert "Partition Name:        boot" in text


def test_vbmeta_收录描述并写_flags_与属性(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = loaf(tmp_path) / "vbmeta_a" / "payload.img"
    text = info(payload)
    assert "Flags:                    2" in text
    assert "Prop: strayloaf_loaf_id -> 'demo'" in text
    # chain 按槽位对称解析：vbmeta_a 只收 boot_a 的描述，盐与摘要逐字对上
    boot = info(loaf(tmp_path) / "boot_a" / "payload.img")
    match = re.search(r"Salt:\s+(\w+)", boot)
    assert match is not None
    salt = match.group(1)
    assert f"Salt:                  {salt}" in text
    assert text.count("Partition Name:        boot") == 1


def test_分区容量来自_hardware(tmp_path: Path, capsys) -> None:
    recipe = RECIPE.replace("avb: {size: 1M}", "avb: {partition: boot}")
    make_tree(tmp_path, recipe=recipe)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    assert (loaf(tmp_path) / "boot_a" / "payload.img").stat().st_size == 2 * 1024 * 1024


def test_footer_记录进_bake_crumb(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    crumb = json.loads((tmp_path / "out/oven/demo/gki/bake/crumb.json").read_text(encoding="utf-8"))
    record = next(item for item in crumb["payloads"] if item["slice"] == "boot_a")
    assert record["avb"] == {
        "kind": "hash",
        "partition": "boot",
        "size": 1048576,
        "algorithm": "NONE",
        "bytes": 1048576,
    }


def test_链条里没有描述时终止(tmp_path: Path, capsys) -> None:
    # 被链接的切片没声明 avb：avbtool 拒绝收录，错误信息带在终止原因里
    recipe = RECIPE.replace("    avb: {size: 1M}\n", "")
    make_tree(tmp_path, recipe=recipe)
    assert bake(tmp_path) == 1
    assert "avbtool make_vbmeta_image" in capsys.readouterr().err


def test_同一输入产出相同字节(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = (loaf(tmp_path) / "boot_a" / "payload.img").read_bytes()

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    assert (loaf(tmp_path) / "boot_a" / "payload.img").read_bytes() == first
