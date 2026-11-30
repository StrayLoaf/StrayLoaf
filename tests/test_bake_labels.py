# SPDX-License-Identifier: GPL-3.0-or-later
"""带 SELinux 标签的 ext4 切片：file_contexts、标签核对与可复现。"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

RECIPE = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel: {version: android17-6.18, source: prebuilt}
slices:
  - name: vendor
    format: ext4
    source: vendor-tree
    size: 16M
    label: vendor
    mount: /vendor
    file_contexts: file_contexts
    labels: labels.tsv
"""

CONTEXTS = """/vendor u:object_r:vendor_file:s0
/vendor(/.*)? u:object_r:vendor_file:s0
/vendor/etc(/.*)? u:object_r:vendor_configs_file:s0
/vendor/bin/tool u:object_r:hal_demo_exec:s0
"""

LABELS = "etc/a.conf\tvendor_configs_file\nbin/tool\thal_demo_exec\n"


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
    write(root, "recipe/demo/gki/vendor-tree/etc/a.conf", "demo\n")
    write(root, "recipe/demo/gki/vendor-tree/bin/tool", "#!/bin/sh\n")
    write(root, "recipe/demo/gki/file_contexts", CONTEXTS)
    write(root, "recipe/demo/gki/labels.tsv", LABELS)
    write(root, "recipe/demo/gki/recipe.yaml", RECIPE)


def bake(root: Path) -> int:
    require(
        "cp",
        "git",
        "mke2fs",
        "e2fsdroid",
        "debugfs",
        "e2fsck",
        "tar",
        "zstd",
    )
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def payloads(root: Path) -> dict[str, dict]:
    loaf = only_loaf(root)
    crumb = json.loads((loaf / "crumb.json").read_text(encoding="utf-8"))
    return {item["slice"]: item for item in crumb["payloads"]}


def ea_get(payload: Path, inner: str) -> str:
    result = subprocess.run(
        ["debugfs", "-R", f"ea_get /{inner} security.selinux", str(payload)],
        capture_output=True,
        text=True,
        check=False,
    )
    return result.stdout


def test_标签写入与卷标(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = only_loaf(tmp_path) / "vendor" / "payload.img"
    assert payload.stat().st_size == 16 * 1024 * 1024
    assert "u:object_r:vendor_configs_file:s0" in ea_get(payload, "etc/a.conf")
    assert "u:object_r:hal_demo_exec:s0" in ea_get(payload, "bin/tool")
    # 路径未列进标签表时按通用规则落成 vendor_file
    assert "u:object_r:vendor_file:s0" in ea_get(payload, "bin")

    info = subprocess.run(
        ["debugfs", "-R", "stats", str(payload)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    assert "Filesystem volume name:   vendor" in info


def test_可执行位来自_libcutils_的_fs_config(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = only_loaf(tmp_path) / "vendor" / "payload.img"
    info = subprocess.run(
        ["debugfs", "-R", "stat /bin/tool", str(payload)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    assert "Mode:  0755" in info


def test_重复构建得到相同的_payload_哈希(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = payloads(tmp_path)["vendor"]["sha256"]

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    assert payloads(tmp_path)["vendor"]["sha256"] == first


def test_标签不符时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    write(tmp_path, "recipe/demo/gki/labels.tsv", "etc/a.conf\tvendor_file\n")
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "标签不符" in err and "/etc/a.conf" in err


def test_缺少_mount_时静态终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("    mount: /vendor\n", ""),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert "mount" in capsys.readouterr().err


def test_标签字段只用于_ext4(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("    format: ext4", "    format: image"),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert "只适用于 ext4" in capsys.readouterr().err
