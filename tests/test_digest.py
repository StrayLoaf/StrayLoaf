# SPDX-License-Identifier: GPL-3.0-or-later
"""结构指纹的两种粒度。"""

from __future__ import annotations

from pathlib import Path

from gloves.digest import tree_digest


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def test_内容模式察觉同尺寸改动(tmp_path: Path) -> None:
    write(tmp_path, "a.txt", "hello\n")
    first = tree_digest(tmp_path, content=True)
    write(tmp_path, "a.txt", "world\n")
    assert tree_digest(tmp_path, content=True) != first


def test_快速模式只看位置与字节数(tmp_path: Path) -> None:
    """快速模式读不到内容差异，这正是它省掉全量读取的原因。

    内核、U-Boot 这类源码树因此靠 git commit 与配方声明的归档哈希提供可信度，阶段
    输出与打包源目录则用内容模式。
    """
    write(tmp_path, "a.txt", "hello\n")
    first = tree_digest(tmp_path)
    write(tmp_path, "a.txt", "world\n")
    assert tree_digest(tmp_path) == first


def test_两种模式都察觉增删与尺寸变化(tmp_path: Path) -> None:
    write(tmp_path, "a.txt", "hello\n")
    fast = tree_digest(tmp_path)
    hashed = tree_digest(tmp_path, content=True)

    write(tmp_path, "a.txt", "hello, world\n")
    assert tree_digest(tmp_path) != fast
    assert tree_digest(tmp_path, content=True) != hashed

    after_size = tree_digest(tmp_path)
    write(tmp_path, "b.txt", "x\n")
    assert tree_digest(tmp_path) != after_size


def test_忽略顶层_git_目录(tmp_path: Path) -> None:
    """git 工作树的元数据随 fetch 变化，参与指纹会让每次同步都触发重做。"""
    write(tmp_path, "a.txt", "hello\n")
    before = tree_digest(tmp_path, content=True)
    write(tmp_path, ".git/HEAD", "ref: refs/heads/main\n")
    write(tmp_path, ".git/objects/ab/cdef", "object\n")
    assert tree_digest(tmp_path, content=True) == before


def test_权限位参与指纹(tmp_path: Path) -> None:
    """属主执行位与 setuid 不影响尺寸，只能靠 lstat 的 mode 察觉。"""
    path = write(tmp_path, "bin/tool", "#!/bin/sh\n")
    fast = tree_digest(tmp_path)
    hashed = tree_digest(tmp_path, content=True)

    path.chmod(0o4755)
    assert tree_digest(tmp_path) != fast
    assert tree_digest(tmp_path, content=True) != hashed


def test_符号链接记下目标(tmp_path: Path) -> None:
    """改指向不改变链接本身的字节数，目标文本才是它的内容。"""
    write(tmp_path, "a.txt", "hello\n")
    write(tmp_path, "b.txt", "world\n")
    link = tmp_path / "current"
    link.symlink_to("a.txt")
    fast = tree_digest(tmp_path)
    hashed = tree_digest(tmp_path, content=True)

    link.unlink()
    link.symlink_to("b.txt")
    assert tree_digest(tmp_path) != fast
    assert tree_digest(tmp_path, content=True) != hashed
