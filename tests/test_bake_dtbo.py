# SPDX-License-Identifier: GPL-3.0-or-later
"""dtbo 切片：覆盖表按声明顺序写入，页大小由配方定下，产出可跨构建比对。"""

from __future__ import annotations

import hashlib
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
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    kernel:
      version: k1
      source: prebuilt
  pantry: []
slices:
  - name: dtbo
    format: dtbo
    dtb: [overlay-a.dtb, overlay-b.dtb]{extra}
"""


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path, *, extra: str = "") -> None:
    write(root, "ingredient/kernel/k1/Image", b"KERNEL")
    # 内容不必是真 FDT：mkdtboimg 只按文件字节数与声明顺序写表项
    write(root, "recipe/demo/gki/overlay-a.dtb", bytes(range(256)) * 8)
    write(root, "recipe/demo/gki/overlay-b.dtb", bytes(range(256)) * 4)
    write(root, "recipe/demo/gki/recipe.yaml", RECIPE.replace("{extra}", extra))


def bake(root: Path) -> int:
    require("git", "cp", "mkdtboimg", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def payload(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0] / "dtbo" / "payload.img"


def dump(path: Path) -> str:
    result = subprocess.run(
        ["mkdtboimg", "dump", str(path)], capture_output=True, text=True, check=True
    )
    return result.stdout


def test_覆盖表按声明顺序写入(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    text = dump(payload(tmp_path))
    assert re.search(r"page_size = 4096", text)
    assert re.search(r"dt_entry_count = 2", text)
    sizes = [int(value) for value in re.findall(r"dt_size = (\d+)", text)]
    assert sizes == [2048, 1024]


def test_页大小按配方声明(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, extra='\n    page_size: "2048"')
    assert bake(tmp_path) == 0, capsys.readouterr().err

    assert re.search(r"page_size = 2048", dump(payload(tmp_path)))


def test_同一输入产出相同字节(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = payload(tmp_path).read_bytes()

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    assert payload(tmp_path).read_bytes() == first


def test_payload_哈希与字节数进_crumb(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = payload(tmp_path).parent.parent
    crumb = json.loads((loaf / "crumb.json").read_text(encoding="utf-8"))
    item = next(entry for entry in crumb["payloads"] if entry["slice"] == "dtbo")
    assert item["bytes"] == payload(tmp_path).stat().st_size
    # 产出的字节数落在这条 crumb 里，重算的哈希与之一致
    assert item["sha256"] == hashlib.sha256(payload(tmp_path).read_bytes()).hexdigest()
