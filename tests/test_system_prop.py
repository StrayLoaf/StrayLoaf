# SPDX-License-Identifier: GPL-3.0-or-later
"""android-system-prop.py 的用例：按装载顺序改写 build.prop，保留 inode 元数据与标签。"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

from support import require

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "tools/host/android-system-prop.py"
LABEL = b"u:object_r:system_file:s0\x00"


def write_tree(root: Path) -> None:
    files = {
        "system/build.prop": "ro.build.characteristics=system\nro.keep=1\n",
        "system_ext/etc/build.prop": "ro.build.characteristics=system_ext\n",
        "system/product/etc/build.prop": "ro.build.characteristics=default\nro.keep=2\n",
    }
    for relative, content in files.items():
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
    (root / "system/product/etc/build.prop").chmod(0o600)


def make_image(tmp_path: Path) -> Path:
    require("cp", "debugfs", "e2fsck", "mke2fs")
    tree = tmp_path / "tree"
    write_tree(tree)
    image = tmp_path / "system.img"
    subprocess.run(
        ["mke2fs", "-q", "-t", "ext4", "-F", "-d", str(tree), str(image), "16M"],
        check=True,
    )
    label = tmp_path / "label.ea"
    label.write_bytes(LABEL)
    subprocess.run(
        [
            "debugfs",
            "-w",
            "-R",
            f"ea_set -f {label} /system/product/etc/build.prop security.selinux",
            str(image),
        ],
        check=True,
        capture_output=True,
    )
    return image


def read_member(image: Path, member: str) -> str:
    result = subprocess.run(
        ["debugfs", "-R", f"cat {member}", str(image)],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout


def stat_member(image: Path, member: str) -> tuple[str, str, str]:
    result = subprocess.run(
        ["debugfs", "-R", f"stat {member}", str(image)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    mode = re.search(r"Mode:\s+([0-7]+)", result)
    uid = re.search(r"User:\s+(\d+)", result)
    gid = re.search(r"Group:\s+(\d+)", result)
    assert mode is not None and uid is not None and gid is not None
    return mode.group(1), uid.group(1), gid.group(1)


def run(image: Path, output: Path, *assignments: str) -> subprocess.CompletedProcess[str]:
    args = [sys.executable, str(TOOL), "--image", str(image), "--output", str(output)]
    for assignment in assignments:
        args += ["--set", assignment]
    return subprocess.run(args, capture_output=True, text=True, check=False)


def test_改写最后一个定义键的属性文件(tmp_path: Path) -> None:
    image = make_image(tmp_path)
    output = tmp_path / "out.img"

    result = run(image, output, "ro.build.characteristics=tablet")

    assert result.returncode == 0, result.stderr
    assert "/system/product/etc/build.prop: ro.build.characteristics=tablet" in result.stdout
    assert read_member(output, "/system/product/etc/build.prop") == (
        "ro.build.characteristics=tablet\nro.keep=2\n"
    )
    assert read_member(output, "/system_ext/etc/build.prop") == (
        "ro.build.characteristics=system_ext\n"
    )
    assert read_member(output, "/system/build.prop") == (
        "ro.build.characteristics=system\nro.keep=1\n"
    )
    assert read_member(image, "/system/product/etc/build.prop") == (
        "ro.build.characteristics=default\nro.keep=2\n"
    )
    assert stat_member(output, "/system/product/etc/build.prop") == stat_member(
        image, "/system/product/etc/build.prop"
    )
    attrs = subprocess.run(
        ["debugfs", "-R", "ea_list /system/product/etc/build.prop", str(output)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    assert "security.selinux" in attrs
    assert "u:object_r:system_file:s0" in attrs


def test_未定义键追加到_system_build_prop(tmp_path: Path) -> None:
    image = make_image(tmp_path)
    output = tmp_path / "out.img"

    result = run(image, output, "ro.strayloaf.demo=1")

    assert result.returncode == 0, result.stderr
    assert read_member(output, "/system/build.prop") == (
        "ro.build.characteristics=system\nro.keep=1\nro.strayloaf.demo=1\n"
    )


def test_拒绝非法赋值与相同输出文件(tmp_path: Path) -> None:
    image = make_image(tmp_path)

    bad = run(image, tmp_path / "bad.img", "ro.demo")
    assert bad.returncode != 0
    assert "--set 须为 键=值" in bad.stderr

    same = run(image, image, "ro.demo=1")
    assert same.returncode != 0
    assert "--output 禁止与 --image 指向同一文件" in same.stderr
