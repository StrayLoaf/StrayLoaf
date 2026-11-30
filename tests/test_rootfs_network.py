# SPDX-License-Identifier: GPL-3.0-or-later
"""rootfs 装包路径：真实仓库、真实签名校验、真实 chroot 脚本。

需要网络与 TUNA 镜像，默认跳过；设置 ``STRAYLOAF_NETWORK=1`` 后运行::

    STRAYLOAF_NETWORK=1 uv run pytest tests/test_rootfs_network.py -q
"""

from __future__ import annotations

import json
import os
from pathlib import Path

import pytest

from gloves.cli import main

pytestmark = pytest.mark.skipif(
    os.environ.get("STRAYLOAF_NETWORK") != "1", reason="需要网络，设置 STRAYLOAF_NETWORK=1"
)

RECIPE = """schema: 1
device: netdemo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    base:
      version: "1.0"
      source: prebuilt
  pantry: []
rootfs:
  base: base
  packages: [zlib, sudo]
slices: []
"""


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def test_从官方仓库装包(tmp_path: Path, capsys) -> None:
    write(tmp_path, "ingredient/base/1.0/.keep", "")
    write(tmp_path, "recipe/netdemo/mainline/recipe.yaml", RECIPE)
    code = main(
        ["-r", str(tmp_path), "--color", "never", "bake", "netdemo/mainline", "--stage", "mix"]
    )
    assert code == 0, capsys.readouterr().err

    mix = tmp_path / "out/oven/netdemo/mainline/mix"
    crumb = json.loads((mix / "crumb.json").read_text(encoding="utf-8"))
    assert set(crumb["rootfs"]["packages"]) == {"zlib", "sudo"}
    versions = crumb["rootfs"]["package_versions"]
    assert set(versions) == {"zlib", "sudo"}
    assert all(versions.values())
    assert (mix / "rootfs/usr/lib/libz.so").exists()
    assert (mix / "rootfs/usr/bin/sudo").exists()
    # 签名链完整：本地数据库里有包记录
    local = {entry.name for entry in (mix / "pacman/db/local").iterdir()}
    assert any(name.startswith("zlib-") for name in local)
    assert any(name.startswith("sudo-") for name in local)
