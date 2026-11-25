# SPDX-License-Identifier: GPL-3.0-or-later
"""文件系统类 payload：ext4 与 f2fs，以及带 SELinux 标签的 ext4。

镜像在沙箱内生成，时间、UUID 与 hash_seed 固定；同一份输入得到同一份字节。
"""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

from gloves import sandbox
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import DEFAULT_IMAGE_SIZE, Recipe, parse_size
from gloves.ui import Ui
from oven import crumb as crumb_mod

from . import source as source_mod
from . import tools


def build(layout: Layout, recipe: Recipe, spec: dict, payload: Path, kind: str, ui: Ui) -> None:
    source = source_mod.source_dir(layout, recipe, spec)
    if spec.get("file_contexts"):
        labelled_ext4(layout, recipe, spec, source, payload, ui)
        return
    size = str(spec.get("size", DEFAULT_IMAGE_SIZE))
    label = str(spec.get("label", spec.get("name", "")))
    if payload.exists():
        payload.unlink()

    # mkfs 默认生成随机 UUID、随机 hash_seed 并写入当前时刻，三者按构建上下文定住，同一片
    # slice 的产出才能跨构建比对哈希与 loaf_id
    seed = f"{recipe.name}/{spec.get('name', '')}"
    uuid = crumb_mod.stable_uuid(f"{seed}/fs")
    env = {"SOURCE_DATE_EPOCH": str(crumb_mod.source_date_epoch())}

    sandbox.preflight(ui)
    if kind == "ext4":
        argv = [
            "mkfs.ext4",
            "-q",
            "-F",
            "-L",
            label,
            "-U",
            uuid,
            "-E",
            f"hash_seed={crumb_mod.stable_uuid(f'{seed}/hash')}",
            "-d",
            str(source),
            str(payload),
            size,
        ]
        sandbox.run(argv, env=env, mounts=False, ui=ui, label=f"mkfs.ext4 {spec.get('name')}")
        return

    # mkfs.f2fs 要求目标已存在，先按尺寸建空文件
    total = parse_size(size)
    payload.touch()
    os.truncate(payload, total)
    sandbox.run(
        ["mkfs.f2fs", "-f", "-l", label, "-U", uuid, str(payload), str(total // 512)],
        env=env,
        mounts=False,
        ui=ui,
        label=f"mkfs.f2fs {spec.get('name')}",
    )
    sandbox.run(
        ["sload.f2fs", "-f", str(source), str(payload)],
        env=env,
        mounts=False,
        ui=ui,
        label=f"sload.f2fs {spec.get('name')}",
    )


def labelled_ext4(
    layout: Layout, recipe: Recipe, spec: dict, source: Path, payload: Path, ui: Ui
) -> None:
    """带 SELinux 标签的 ext4：mke2fs 建镜像，再由 e2fsdroid 灌入内容与标签。

    ``mkfs.ext4 -d`` 写不了 ``security.selinux``，而 Android 的 vendor 层靠镜像内的标签定
    类型，因此换成 mke2fs + e2fsdroid。``-e`` 关掉 e2fsdroid 的稀疏写入，同一份内容的
    字节因此固定。
    """
    name = str(spec.get("name", ""))
    label = str(spec.get("label", name))
    if str(spec.get("size", "")) == "auto":
        size = f"{_auto_size(source)}M"
    else:
        size = str(spec.get("size", DEFAULT_IMAGE_SIZE))
    mount = str(spec.get("mount"))
    contexts = source_mod.resolve(
        recipe, source_mod.expand(layout, recipe, str(spec["file_contexts"])), "file_contexts"
    )
    labels = spec.get("labels")
    labels_path = (
        source_mod.resolve(recipe, source_mod.expand(layout, recipe, str(labels)), "labels")
        if labels
        else None
    )
    seed = f"{recipe.name}/{name}"
    env = crumb_mod.repro_env()
    if payload.exists():
        payload.unlink()

    tools.run(
        [
            "mke2fs",
            "-q",
            "-t",
            "ext4",
            "-b",
            "4096",
            "-I",
            "256",
            "-L",
            label,
            "-O",
            "^has_journal",
            "-m",
            "0",
            "-U",
            crumb_mod.stable_uuid(f"{seed}/fs"),
            "-E",
            f"hash_seed={crumb_mod.stable_uuid(f'{seed}/hash')},"
            "root_owner=0:0,lazy_itable_init=0,lazy_journal_init=0",
            str(payload),
            size,
        ],
        env,
        label=f"mke2fs {name}",
    )
    subprocess.run(
        ["debugfs", "-w", "-R", "rmdir /lost+found", str(payload)],
        capture_output=True,
        text=True,
        check=False,
    )
    tools.run(
        [
            "e2fsdroid",
            "-T",
            str(crumb_mod.source_date_epoch()),
            "-e",
            "-S",
            str(contexts),
            "-a",
            mount,
            "-f",
            str(source),
            str(payload),
        ],
        env,
        label=f"e2fsdroid {name}",
    )
    tools.run(["e2fsck", "-fn", str(payload)], env, label=f"e2fsck {name}")
    if labels_path is not None:
        wrong = _unlabelled(payload, labels_path)
        if wrong:
            raise GlovesError(f"slice {name} 的 SELinux 标签不符: " + "、".join(wrong[:3]))
    ui.info(f"{name}: ext4 {payload.stat().st_size // 1048576} MiB，标签已写入")


def _auto_size(source: Path) -> int:
    """按内容算镜像体积：固定 6 MiB 余量，再加每个文件不满 4 KiB 的块尾浪费。

    ext4 自身的开销很小（inode 表 256 B/个、目录块与位图），大头是碎片化的块尾。单位 MiB，
    下限 32，再小 inode 表就会占满。
    """
    used = 0
    files = 0
    for path in source.rglob("*"):
        if path.is_file() or path.is_symlink():
            used += path.lstat().st_size
            files += 1
    mib = (used + 6 * 1024 * 1024 + files * 4096 + 1048575) // 1048576
    return max(32, mib)


def _unlabelled(payload: Path, labels: Path) -> list[str]:
    """逐条核对标签表里的「路径<TAB>标签」，返回不符的条目。"""
    wrong: list[str] = []
    for index, line in enumerate(labels.read_text(encoding="utf-8").splitlines(), 1):
        text = line.split("#", 1)[0]
        if not text.strip():
            continue
        relative, _, label = text.partition("\t")
        if not label:
            raise RecipeError(f"{labels}:{index} 须为「路径<TAB>标签」: {line!r}")
        result = subprocess.run(
            ["debugfs", "-R", f"ea_get /{relative} security.selinux", str(payload)],
            capture_output=True,
            text=True,
            check=False,
        )
        if f"u:object_r:{label}:s0" not in result.stdout:
            wrong.append(f"/{relative}（期望 {label}）")
    return wrong
