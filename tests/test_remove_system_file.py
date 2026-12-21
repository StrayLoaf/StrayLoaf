# SPDX-License-Identifier: GPL-3.0-or-later
"""remove-system-file.py 的用例：移除镜像内指定文件并保持其余内容可校验。"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

from support import require

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "recipe/dby-w09/gsi-pixel17/tools/remove-system-file.py"
TARGET = "/system/product/etc/vintf/compatibility_matrix.xml"


def write_tree(root: Path) -> None:
    files = {
        TARGET: "<compatibility-matrix/>\n",
        "/system/product/etc/vintf/manifest.xml": "<manifest/>\n",
        "/system/build.prop": "ro.build.id=TEST\n",
    }
    for member, content in files.items():
        path = root / member.lstrip("/")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def make_image(tmp_path: Path) -> Path:
    require("cp", "debugfs", "e2fsck", "mke2fs")
    tree = tmp_path / "tree"
    write_tree(tree)
    image = tmp_path / "system.img"
    subprocess.run(
        ["mke2fs", "-q", "-t", "ext4", "-F", "-d", str(tree), str(image), "16M"],
        check=True,
    )
    return image


def stat_member(image: Path, member: str) -> str:
    result = subprocess.run(
        ["debugfs", "-R", f"stat {member}", str(image)],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout + result.stderr


def read_member(image: Path, member: str) -> str:
    result = subprocess.run(
        ["debugfs", "-R", f"cat {member}", str(image)],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout


def run(image: Path, output: Path, *extra: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            sys.executable,
            str(TOOL),
            "--image",
            str(image),
            "--output",
            str(output),
            *extra,
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def test_移除指定文件并保留其余内容(tmp_path: Path) -> None:
    image = make_image(tmp_path)
    output = tmp_path / "out.img"

    result = run(image, output, "--path", TARGET)

    assert result.returncode == 0, result.stderr
    assert "Inode:" in stat_member(image, TARGET)
    assert "Inode:" not in stat_member(output, TARGET)
    assert read_member(output, "/system/product/etc/vintf/manifest.xml") == "<manifest/>\n"
    assert read_member(output, "/system/build.prop") == "ro.build.id=TEST\n"
    check = subprocess.run(
        ["e2fsck", "-fn", str(output)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert check.returncode == 0, check.stdout + check.stderr


def test_重复执行保持幂等(tmp_path: Path) -> None:
    image = make_image(tmp_path)
    first = tmp_path / "first.img"
    second = tmp_path / "second.img"

    assert run(image, first, "--path", TARGET).returncode == 0
    result = run(first, second, "--path", TARGET)

    assert result.returncode == 0, result.stderr
    assert "Inode:" not in stat_member(second, TARGET)
    assert read_member(second, "/system/product/etc/vintf/manifest.xml") == "<manifest/>\n"


def test_一次移除多个文件(tmp_path: Path) -> None:
    image = make_image(tmp_path)
    output = tmp_path / "out.img"
    other = "/system/build.prop"

    result = run(image, output, "--path", TARGET, "--path", other)

    assert result.returncode == 0, result.stderr
    assert "Inode:" not in stat_member(output, TARGET)
    assert "Inode:" not in stat_member(output, other)
    assert read_member(output, "/system/product/etc/vintf/manifest.xml") == "<manifest/>\n"


def test_拒绝相同输出与非法路径(tmp_path: Path) -> None:
    image = make_image(tmp_path)

    same = run(image, image, "--path", TARGET)
    assert same.returncode != 0
    assert "--output 禁止与 --image 指向同一文件" in same.stderr

    relative = run(image, tmp_path / "bad.img", "--path", "system/build.prop")
    assert relative.returncode != 0
    assert "--path 须为镜像内绝对文件路径" in relative.stderr

    directory = run(image, tmp_path / "bad-dir.img", "--path", "/system/product/etc/vintf")
    assert directory.returncode != 0
    assert "不是普通文件" in directory.stderr
