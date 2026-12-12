# SPDX-License-Identifier: GPL-3.0-or-later
"""文件系统类 payload：ext4、f2fs 与 FAT32 的 ESP，以及带 SELinux 标签的 ext4。

镜像在沙箱内生成，时间、UUID 与 hash_seed 固定；同一份输入得到同一份字节。
"""

from __future__ import annotations

import os
import shutil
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

# FAT 的目录项时间从 1980-01-01 起算，更早的 mtime 会被折成七位年份字段的负数，
# Windows 与 mtools 把这串字节读成 2098 年；写到 1980-01-01T00:00:00Z 为止
FAT_EPOCH = 315532800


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


def vfat(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    payload: Path,
    built: dict[str, Path],
    ui: Ui,
) -> None:
    """FAT32 的 EFI 系统分区：mkfs.vfat 建镜像，mcopy 把目录树灌进根。

    FAT 的目录项存源文件的 mtime，镜像里没有“构建时刻”这一项，所以先把来源树复制成一份
    mtime 统一的副本再灌入；副本在同一文件系统上走 reflink，实际占用可以忽略。
    ``--invariant`` 定住卷 ID 与引导扇区里的保留字段，同一份来源因此得到同一串字节。
    簇大小交给 mkfs.vfat 按容量选，文件按名字排序后写入，写入顺序也随之固定。

    ``source`` 提供整棵树，``files`` 逐条补入单个文件（``@slice:<名>`` 取本次构建的 payload）；
    两者只声明一个也够，ESP 里既要发行方准备的文件、又要自己打包的引导镜像时用得上。
    """
    name = str(spec.get("name", ""))
    # FAT 卷标上限 11 个字符，且只容大写与数字
    label = str(spec.get("label", name))[:11].upper()
    size = str(spec.get("size", DEFAULT_IMAGE_SIZE))
    additions = _vfat_additions(layout, recipe, spec, name, built)

    staging = payload.parent / f"{name}-tree"
    if staging.exists():
        shutil.rmtree(staging)
    # mtools 把 mtime 按本地时间写进目录项，固定成 UTC 并压到 FAT 的起始年份，
    # 同一份来源在不同时区、不同 SOURCE_DATE_EPOCH 缺省值下得到同一串字节
    env = crumb_mod.repro_env({"TZ": "UTC"})
    if spec.get("source"):
        source = source_mod.source_dir(layout, recipe, spec)
        tools.run(
            ["cp", "-a", "--reflink=auto", str(source), str(staging)],
            env,
            label=f"cp {name} 来源树",
        )
    else:
        staging.mkdir(parents=True)
    for path, relative in additions:
        target = staging / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        # 复制而不是硬链接：下面的 mtime 归一化不应改到 payload 自身
        shutil.copyfile(path, target)

    total = parse_size(f"{_vfat_size(staging)}M") if size == "auto" else parse_size(size)
    stamp = max(crumb_mod.source_date_epoch(), FAT_EPOCH)
    for path in [staging, *sorted(staging.rglob("*"))]:
        os.utime(path, (stamp, stamp))

    if payload.exists():
        payload.unlink()
    tools.run(
        [
            "mkfs.vfat",
            "-F",
            "32",
            "-n",
            label,
            "--invariant",
            "-C",
            str(payload),
            str(total // 1024),
        ],
        env,
        label=f"mkfs.vfat {name}",
    )
    entries = sorted(staging.iterdir(), key=lambda path: path.name)
    tools.run(
        ["mcopy", "-s", "-m", "-i", str(payload), *(str(p) for p in entries), "::"],
        env,
        label=f"mcopy {name}",
    )
    shutil.rmtree(staging)


def _vfat_additions(
    layout: Layout, recipe: Recipe, spec: dict, name: str, built: dict[str, Path]
) -> list[tuple[Path, str]]:
    """``files`` 段逐条解析成 (来源文件, 镜像内相对路径)。"""
    out: list[tuple[Path, str]] = []
    for index, item in enumerate(spec.get("files") or []):
        path = source_mod.source_path(
            layout, recipe, {"name": name, "from": item.get("from")}, "from", built
        )
        if path.is_dir():
            raise RecipeError(f"slice {name} 的 files[{index}] 指向目录 {path}，只接受单个文件")
        out.append((path, str(item.get("to"))))
    return out


def _vfat_size(staging: Path) -> int:
    """按组装好的树算 FAT32 镜像体积：固定 16 MiB 余量，再加上每个文件的簇尾浪费。

    FAT32 的 FAT 表与目录项开销随簇数增长，但远小于块尾浪费；簇大小按容量决定，
    内容不满一个簇的部分同样占满整簇，按 4 KiB 估算与中等容量卷的缺省簇一致。单位 MiB。
    """
    used = 0
    files = 0
    for path in staging.rglob("*"):
        if path.is_file() or path.is_symlink():
            used += path.lstat().st_size
            files += 1
    mib = (used + 16 * 1024 * 1024 + files * 4096 + 1048575) // 1048576
    return max(64, mib)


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
