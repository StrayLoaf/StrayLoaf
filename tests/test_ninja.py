# SPDX-License-Identifier: GPL-3.0-or-later
"""ninja 目标索引：产物形状的过滤、缓存命中与失效。"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves.errors import GlovesError
from oven import ninja

SHARD = "build.aosp_arm64.1.ninja"


def item(stage: str, module: str, variant: str, suffix: str = ".so") -> str:
    return f"out/soong/.intermediates/{stage}/{module}/{variant}/{module}{suffix}"


def write_shard(root: Path, lines: list[str], name: str = SHARD) -> Path:
    shard = root / "out/soong" / name
    shard.parent.mkdir(parents=True, exist_ok=True)
    shard.write_text("".join(f"{line}\n" for line in lines), encoding="utf-8")
    return shard


def one(root: Path, name: str) -> list[str]:
    """单模块查询：索引接口按批取，测试里包一层。"""
    return ninja.candidates(root, [name])[name]


def test_只收产物形状的路径(tmp_path: Path) -> None:
    """中间副本、静态库与依赖侧的路径都不算产物，重复行只留一条。"""
    keep = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a_shared")
    static = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a", ".a")
    middle = (
        "out/soong/.intermediates/external/libchrome/libchrome/"
        "android_vendor_arm64_armv8-a_shared/before_final_validations/libchrome.so:"
    )
    other = item("external/other", "libchrome2", "android_vendor_arm64_armv8-a_shared")
    write_shard(
        tmp_path,
        [
            f"build {keep}: CXX x",
            f"        {static}:",
            f"        {middle}",
            f"        {other}:",
            f"        {keep} $",
        ],
    )
    assert one(tmp_path, "libchrome") == [keep]


def test_折行的目标也能取到(tmp_path: Path) -> None:
    """kati 的增量分片把目标写在 ``build $`` 的下一行，行尾带续行符。"""
    path = item(
        "frameworks/av/media/module/libstagefright_foundation",
        "libstagefright_foundation",
        "android_vendor_arm64_armv8-a_shared",
    )
    write_shard(tmp_path, ["build $", f"        {path}: $", "        phony"])
    assert one(tmp_path, "libstagefright_foundation") == [path]


def test_同一模块只扫一遍(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """候选表按分片签名缓存：重复查询不再扫分片。"""
    path = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a_shared")
    write_shard(tmp_path, [f"build {path}: CXX x"])
    calls: list[list[str]] = []
    real = ninja._scan

    def counting(tree: Path, names: list[str]) -> dict[str, list[str]]:
        calls.append(names)
        return real(tree, names)

    monkeypatch.setattr(ninja, "_scan", counting)
    assert one(tmp_path, "libchrome") == [path]
    assert one(tmp_path, "libchrome") == [path]
    assert len(calls) == 1


def test_缓存跨进程复用(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """树没变时新进程直接用落盘的候选表。"""
    path = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a_shared")
    write_shard(tmp_path, [f"build {path}: CXX x"])
    assert one(tmp_path, "libchrome") == [path]
    assert (tmp_path / ninja.CACHE).is_file()

    fresh = ninja.TargetIndex(tmp_path)
    monkeypatch.setattr(ninja, "_scan", lambda tree, names: pytest.fail("不该重扫分片"))
    assert fresh.candidates(["libchrome"])["libchrome"] == [path]


def test_分片重写后缓存失效(tmp_path: Path) -> None:
    """soong 重新分析会重写分片，签名对不上时旧候选表不能再用。"""
    old = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a_shared")
    write_shard(tmp_path, [f"build {old}: CXX x"])
    assert one(tmp_path, "libchrome") == [old]

    new = item("external/libchrome", "libchrome", "android_vendor_arm64_armv8-a_shared_cfi")
    write_shard(tmp_path, [f"build {new}: CXX x", f"build {old}: CXX x"])
    assert one(tmp_path, "libchrome") == [new, old]


def test_缺少分片时终止(tmp_path: Path) -> None:
    with pytest.raises(GlovesError, match="ninja 分片"):
        one(tmp_path, "libchrome")
