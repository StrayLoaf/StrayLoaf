# SPDX-License-Identifier: GPL-3.0-or-later
"""liblp 尺寸推算：hashtree 开销、余量、块与组舍入、容量上限。"""

from __future__ import annotations

import pytest

from gloves.errors import RecipeError
from oven import lp

MIB = 1 << 20
GIB = 1 << 30


def test_hashtree_开销按_1_128_加_64K() -> None:
    assert lp.hashtree_bytes(MIB) == 73728
    assert lp.hashtree_bytes(GIB) == 8388608 + 65536


def test_缺省余量选百分比与_128M_中较大者() -> None:
    # 小镜像上百分比远小于 128 MiB，用固定值
    assert lp.margin_bytes(MIB, None) == 128 * MIB
    # 大镜像上 10% 更大，按百分比算；4 GiB 时约为 413 MiB
    base = 4 * GIB + lp.hashtree_bytes(4 * GIB)
    assert lp.margin_bytes(base, None) == 432858726


def test_成员尺寸按_4K_舍入() -> None:
    member = lp.derive_member("system_a", "main", MIB)
    assert member.size % lp.BLOCK == 0
    # 1 MiB 镜像：73728 字节 hashtree，默认余量 128 MiB
    assert member.size == 135340032


def test_显式百分比余量() -> None:
    member = lp.derive_member("system_a", "main", MIB, "10%")
    assert member.margin == 112230
    assert member.size == 1236992


def test_显式尺寸余量() -> None:
    member = lp.derive_member("system_a", "main", MIB, "8M")
    assert member.margin == 8 * MIB
    assert member.size == 9510912


def test_super_含两个元数据槽并按_1M_舍入() -> None:
    layout = lp.derive(
        [
            {"partition": "system_a", "image_bytes": MIB, "size": "16M"},
            {"partition": "vendor_a", "image_bytes": MIB, "size": "8M"},
        ]
    )
    assert layout.groups == {"main": 24 * MIB}
    assert layout.metadata == 2 * lp.METADATA_SLOT
    # 24 MiB 成员加 128 KiB 元数据，向上舍入到 1 MiB
    assert layout.size == 25 * MIB


def test_各组分别舍入() -> None:
    layout = lp.derive(
        [
            {"partition": "system_a", "image_bytes": MIB, "size": "16M"},
            {"partition": "oem_a", "group": "oem", "image_bytes": MIB, "size": "1M"},
        ]
    )
    assert layout.groups == {"main": 16 * MIB, "oem": MIB}
    assert layout.size == 18 * MIB


def test_声明_size_时以声明为准() -> None:
    layout = lp.derive(
        [{"partition": "system_a", "image_bytes": MIB, "size": "16M"}],
        size="12G",
    )
    assert layout.size == 12 * GIB


def test_组名缺省为_main() -> None:
    layout = lp.derive([{"partition": "system_a", "image_bytes": MIB, "size": "16M"}])
    assert layout.groups == {"main": 16 * MIB}


def test_超出容量上限报出差值() -> None:
    layout = lp.derive([{"partition": "system_a", "image_bytes": MIB, "size": "16M"}])
    lp.check_capacity(layout, "32M", "demo/gki")
    with pytest.raises(RecipeError, match="超出 9437184 字节"):
        # 17 MiB 的布局放进 8 MiB 容量，差 9 MiB
        lp.check_capacity(layout, 8 * MIB, "demo/gki")


def test_成员来源为空时终止() -> None:
    with pytest.raises(RecipeError, match="来源镜像为空"):
        lp.derive_member("system_a", "main", 0)


def test_成员缺_partition_时终止() -> None:
    with pytest.raises(RecipeError, match="缺少 partition"):
        lp.derive([{"image_bytes": MIB}])
