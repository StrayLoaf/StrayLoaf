# SPDX-License-Identifier: GPL-3.0-or-later
"""打包工具：版本快照与命令行执行。"""

from __future__ import annotations

import shutil
import subprocess
from pathlib import Path

from gloves.digest import sha256_file
from gloves.errors import GlovesError
from gloves.ui import Ui
from oven import crumb as crumb_mod


def snapshot(ui: Ui) -> dict:
    versions = crumb_mod.tools_snapshot()
    versions |= crumb_mod.tool_versions(
        ("mkimage", "mkfs.ext4", "mkfs.f2fs", "sload.f2fs", "qemu-aarch64-static")
    )
    versions |= crumb_mod.tool_versions(("cpio", "gzip", "lz4"), flag="--version")
    versions |= crumb_mod.tool_versions(("mke2fs", "debugfs", "e2fsck"), flag="-V")
    versions["avbtool"] = _version(("avbtool", "version"), "avbtool")
    # e2fsdroid、mkbootimg、mkdtboimg 与 lpmake 都没有读版本的参数，按可执行文件
    # 指纹记一笔，包升级时同样会让复用判定失效
    versions["e2fsdroid"] = _digest("e2fsdroid")
    versions["mkbootimg"] = _digest("mkbootimg")
    versions["mkdtboimg"] = _digest("mkdtboimg")
    versions["lpmake"] = _digest("lpmake")
    ui.debug(f"打包工具: {versions.get('mkimage')}")
    return versions


def _version(argv: tuple[str, ...], name: str) -> str:
    binary = shutil.which(name)
    if not binary:
        return "缺失"
    return crumb_mod.tool_version([binary, *argv[1:]])


def _digest(name: str) -> str:
    binary = shutil.which(name)
    if not binary:
        return "缺失"
    return f"sha256:{sha256_file(Path(binary))[:12]}"


def run(argv: list[str], env: dict[str, str], *, label: str) -> None:
    result = subprocess.run(argv, capture_output=True, text=True, env=env, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()[-5:]
        raise GlovesError(f"{label} 失败: {' '.join(detail)}")
