# SPDX-License-Identifier: GPL-3.0-or-later
"""结构指纹的两种粒度，以及逐文件摘要缓存。"""

from __future__ import annotations

import hashlib
import os
from collections.abc import Iterator
from pathlib import Path

import pytest
import support
import xxhash

from gloves.digest import content_digest, hash_file, tree_digest, use_cache


@pytest.fixture(autouse=True)
def _无缓存() -> Iterator[None]:
    """用例默认不写缓存：落点由 CLI 入口按仓库布局设定。"""
    yield
    use_cache(None)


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
    write(tmp_path, "b.txt", "world\n")
    link = tmp_path / "current"
    link.symlink_to("missing-a")
    fast = tree_digest(tmp_path)
    hashed = tree_digest(tmp_path, content=True)

    link.unlink()
    link.symlink_to("missing-b")
    assert tree_digest(tmp_path) != fast
    assert tree_digest(tmp_path, content=True) != hashed


def test_符号链接不按目标存在与否记录(tmp_path: Path) -> None:
    """指向绝对路径的链接只看目标文本，否则指纹随运行环境漂移。

    发行版 rootfs 里的 ``dev/stdout`` 指向 ``/proc/self/fd/1``：那条 fd 是终端、管道还是
    重定向到的文件，由调用命令的方式决定，跟随解析会让两次构建算出两个指纹。
    """
    directory = tmp_path / "dev"
    directory.mkdir()
    link = directory / "stdout"
    link.symlink_to("/proc/self/fd/1")
    first = tree_digest(tmp_path)

    link.unlink()
    link.symlink_to("/proc/self/fd/2")
    assert tree_digest(tmp_path) != first


def test_不跟随指向目录的符号链接(tmp_path: Path) -> None:
    """链接指向目录时也按目标文本计入，不展开也不陷入循环。"""
    directory = write(tmp_path, "usr/lib/demo/lib.txt", "demo\n").parent
    link = tmp_path / "lib"
    link.symlink_to("usr/lib")
    before = tree_digest(tmp_path, content=True)
    assert (directory / "lib.txt").is_file()

    link.unlink()
    link.symlink_to("/nonexistent")
    assert tree_digest(tmp_path, content=True) != before


def test_属主不可读的文件交给沙箱读取(tmp_path: Path) -> None:
    """发行版 rootfs 里有 ``---s--x---`` 这类文件，宿主身份无法读取字节。"""
    support.require_sandbox()
    path = write(tmp_path, "usr/lib/helper", "#!/bin/sh\ntrue\n")
    path.chmod(0o111)
    expected = hashlib.sha256(b"#!/bin/sh\ntrue\n").hexdigest()
    assert hash_file(path) == expected
    # 内容模式走同一套沙箱兜底，沙箱里的 xxh128sum 与库内的实现同值
    assert content_digest(path) == xxhash.xxh3_128(b"#!/bin/sh\ntrue\n").hexdigest()
    # 改写内容（先恢复写权限，再收回权限）后指纹变化
    before = tree_digest(tmp_path, content=True)
    path.chmod(0o600)
    path.write_text("#!/bin/sh\nfalse\n", encoding="utf-8")
    path.chmod(0o111)
    assert tree_digest(tmp_path, content=True) != before


def test_缓存按路径_字节数与_mtime_命中(tmp_path: Path) -> None:
    """reflink 复制保留 mtime，prepare 每轮重建的副本因此能直接用上一轮的记录。"""
    tree = tmp_path / "tree"
    path = write(tree, "a.txt", "hello\n")
    use_cache(tmp_path / "digest.sqlite3")
    first = tree_digest(tree, content=True)

    before = path.stat()
    path.write_text("world\n", encoding="utf-8")
    os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
    assert tree_digest(tree, content=True) == first
    # 关掉缓存就按字节重新算：缓存省的是读取，它认的是路径、字节数与 mtime 三项
    assert tree_digest(tree, content=True, cache=False) != first


def test_mtime_变化后重新计算(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    path = write(tree, "a.txt", "hello\n")
    use_cache(tmp_path / "digest.sqlite3")
    first = tree_digest(tree, content=True)

    path.write_text("world\n", encoding="utf-8")
    assert tree_digest(tree, content=True) != first


def test_缓存目录缺失时自建(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    write(tree, "a.txt", "hello\n")
    use_cache(tmp_path / "cache" / "digest.sqlite3")
    first = tree_digest(tree, content=True)
    assert (tmp_path / "cache" / "digest.sqlite3").is_file()
    assert tree_digest(tree, content=True) == first


def test_缓存不改结构指纹(tmp_path: Path) -> None:
    tree = tmp_path / "tree"
    write(tree, "a.txt", "hello\n")
    fast = tree_digest(tree)
    use_cache(tmp_path / "digest.sqlite3")
    tree_digest(tree, content=True)
    assert tree_digest(tree) == fast
