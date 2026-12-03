# SPDX-License-Identifier: GPL-3.0-or-later
"""prune：按构建序号清理旧 loaf，按配方分组，连同归档一起删除。"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gloves.cli import main


def make_loaf(
    root: Path,
    recipe: str,
    loaf_id: str,
    build_number: int | None,
    *,
    archive: bool = True,
) -> Path:
    name = f"{recipe.replace('/', '-')}-{loaf_id}"
    (root / "recipe").mkdir(exist_ok=True)
    path = root / "out" / "loaf" / name
    slice_dir = path / "rootfs"
    slice_dir.mkdir(parents=True)
    payload = slice_dir / "payload.img"
    payload.write_bytes(b"\0" * 4096)
    (path / "crumb.json").write_text(
        json.dumps(
            {
                "schema": 1,
                "loaf_id": loaf_id,
                "recipe": recipe,
                "device": recipe.split("/")[0],
                "system": recipe.split("/")[1],
                "payloads": [{"slice": "rootfs", "sha256": "0" * 64}],
            }
        ),
        encoding="utf-8",
    )
    if build_number is not None:
        (path / ".build-number").write_text(f"{build_number}\n", encoding="utf-8")
    if archive:
        (path.parent / f"{name}.tar.zst").write_bytes(b"archive")
    return path


def prune(root: Path, *extra: str) -> int:
    return main(["-r", str(root), "--color", "never", "prune", *extra])


def names(root: Path) -> list[str]:
    return sorted(path.name for path in (root / "out/loaf").iterdir() if path.is_dir())


def test_保留最新两份并删除归档(tmp_path: Path) -> None:
    for build_number in (1, 2, 3, 4):
        make_loaf(tmp_path, "demo/mainline", f"0000000{build_number}", build_number)

    assert prune(tmp_path, "--keep", "2") == 0

    assert names(tmp_path) == ["demo-mainline-00000003", "demo-mainline-00000004"]
    archives = sorted(path.name for path in (tmp_path / "out/loaf").glob("*.tar.zst"))
    assert archives == [
        "demo-mainline-00000003.tar.zst",
        "demo-mainline-00000004.tar.zst",
    ]


def test_dry_run_不删除任何文件(tmp_path: Path, capsys) -> None:
    for build_number in (1, 2, 3):
        make_loaf(tmp_path, "demo/mainline", f"0000000{build_number}", build_number)

    assert prune(tmp_path, "--keep", "1", "--dry-run") == 0

    assert len(names(tmp_path)) == 3
    assert len(list((tmp_path / "out/loaf").glob("*.tar.zst"))) == 3
    assert "dry-run" in capsys.readouterr().out


@pytest.mark.parametrize("content", [None, "abc\n"])
def test_缺构建号时保留并告警(tmp_path: Path, capsys, content: str | None) -> None:
    make_loaf(tmp_path, "demo/mainline", "aaa", 1)
    path = make_loaf(tmp_path, "demo/mainline", "bbb", None)
    if content is not None:
        (path / ".build-number").write_text(content, encoding="utf-8")

    assert prune(tmp_path, "--keep", "1") == 0
    assert names(tmp_path) == ["demo-mainline-aaa", "demo-mainline-bbb"]
    assert "bbb" in capsys.readouterr().err


def test_份数不足时不动(tmp_path: Path, capsys) -> None:
    make_loaf(tmp_path, "demo/mainline", "aaa", 1)

    assert prune(tmp_path, "--keep", "3") == 0
    assert names(tmp_path) == ["demo-mainline-aaa"]
    assert "没有需要清理的 loaf" in capsys.readouterr().out


def test_按配方分组互不影响(tmp_path: Path) -> None:
    for build_number in (1, 2):
        make_loaf(tmp_path, "demo/mainline", f"main000{build_number}", build_number)
        make_loaf(tmp_path, "demo/other", f"other00{build_number}", build_number)

    assert prune(tmp_path, "--keep", "1") == 0
    assert names(tmp_path) == ["demo-mainline-main0002", "demo-other-other002"]


def test_keep_小于一时终止(tmp_path: Path, capsys) -> None:
    make_loaf(tmp_path, "demo/mainline", "aaa", 1)

    assert prune(tmp_path, "--keep", "0") == 2
    assert "--keep" in capsys.readouterr().err
    assert names(tmp_path) == ["demo-mainline-aaa"]


def test_缺_crumb_的目录保留并告警(tmp_path: Path, capsys) -> None:
    make_loaf(tmp_path, "demo/mainline", "aaa", 1)
    stray = tmp_path / "out/loaf/handmade"
    stray.mkdir()

    assert prune(tmp_path, "--keep", "1") == 0
    assert "handmade" in names(tmp_path)
    assert "handmade" in capsys.readouterr().err


def test_cache_开关清空编译缓存(tmp_path: Path, capsys) -> None:
    """--cache 是编译缓存的回收入口：只清缓存本体，伪装目录留着。"""
    cache = tmp_path / "cache/ccache"
    (cache / "a").mkdir(parents=True)
    (cache / "a/object").write_bytes(b"x" * 100)
    (tmp_path / "cache/ccache-bin").mkdir()
    make_loaf(tmp_path, "demo/mainline", "aaa", 1)

    assert prune(tmp_path, "--cache", "--dry-run") == 0
    assert cache.is_dir()
    assert "将清空编译缓存" in capsys.readouterr().out

    assert prune(tmp_path, "--cache") == 0
    assert not cache.exists()
    assert (tmp_path / "cache/ccache-bin").is_dir()
    assert "清空编译缓存" in capsys.readouterr().out
