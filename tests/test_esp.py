# SPDX-License-Identifier: GPL-3.0-or-later
"""esp 表与条目：归属匹配、字段校验与配方引用。

表由引导固件那一侧维护，其余配方经 depends 或 esp.table 引用；本文件既查表本身的字段，
也查「两个系统写同一位置」这类跨配方的冲突。
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves import esp as esp_mod
from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe

BOOT_HEAD = """schema: 1
device: demo
system: bootloader
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient: {}
  pantry: []
"""

ANDROID_HEAD = """schema: 1
device: demo
system: android
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient: {}
  pantry: []
depends: [demo/bootloader]
"""

TABLE = """schema: 1
partition: esp
volume: ESP
capacity: 64M
default_mode: replace
owners:
  - {prefix: /simpleinit.uefi.cfg, system: bootloader}
  - {prefix: /EFI/, system: windows}
  - {prefix: /aosp/, system: android}
"""


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def layout_of(root: Path) -> Layout:
    return Layout.discover(str(root))


def card(root: Path, name: str):
    return load_recipe(layout_of(root), name)


def table_of(root: Path, name: str = "demo/bootloader"):
    card_ = card(root, name)
    return esp_mod.load_table(layout_of(root), card_)


def test_最长匹配把单文件与目录分开(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    table = table_of(tmp_path)
    assert table.owner_of("/simpleinit.uefi.cfg").system == "bootloader"
    assert table.owner_of("/EFI/Boot/bootaa64.efi").system == "windows"
    assert table.owner_of("/aosp/boot.img").system == "android"
    assert table.partition == "esp"
    assert table.capacity == 64 << 20


def test_没有登记的位置在开写之前终止(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    table = table_of(tmp_path)
    with pytest.raises(RecipeError, match="没有登记归属"):
        table.owner_of("/linux/vmlinuz")


def test_同一前缀登记两次时终止(tmp_path: Path) -> None:
    table = TABLE + "  - {prefix: /aosp/, system: windows}\n"
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", table)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    with pytest.raises(RecipeError, match="登记了两次"):
        table_of(tmp_path)


def test_容量须与扇区对齐(tmp_path: Path) -> None:
    table = TABLE.replace("capacity: 64M", "capacity: 4095")
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", table)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    with pytest.raises(RecipeError, match="4096 的整数倍"):
        table_of(tmp_path)


def test_卷标超长时终止(tmp_path: Path) -> None:
    table = TABLE.replace("volume: ESP", "volume: EFI-SYSTEM-PARTITION")
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", table)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    with pytest.raises(RecipeError, match="超过 11 字节"):
        table_of(tmp_path)


def test_depends_找到对方的表(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    write(
        tmp_path,
        "recipe/demo/android/recipe.yaml",
        ANDROID_HEAD + "esp:\n  entries:\n    - {to: /aosp/boot.img, from: files/boot.img}\n",
    )
    card_ = card(tmp_path, "demo/android")
    table = esp_mod.load_table(layout_of(tmp_path), card_)
    assert table.path.parent.name == "bootloader"
    items = esp_mod.entries(card_, table)
    assert [item.to for item in items] == ["/aosp/boot.img"]
    assert items[0].mode == "replace"


def test_写到别人的位置时终止(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    write(
        tmp_path,
        "recipe/demo/android/recipe.yaml",
        ANDROID_HEAD
        + "esp:\n  entries:\n    - {to: /EFI/Boot/loader.efi, from: files/loader.efi}\n",
    )
    card_ = card(tmp_path, "demo/android")
    table = esp_mod.load_table(layout_of(tmp_path), card_)
    with pytest.raises(RecipeError, match="归 windows"):
        esp_mod.entries(card_, table)


def test_merge_允许保留设备侧取值(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(
        tmp_path,
        "recipe/demo/bootloader/recipe.yaml",
        BOOT_HEAD
        + "esp:\n  entries:\n    - {to: /simpleinit.uefi.cfg, from: files/cfg, mode: merge}\n",
    )
    card_ = card(tmp_path, "demo/bootloader")
    table = esp_mod.load_table(layout_of(tmp_path), card_)
    items = esp_mod.entries(card_, table)
    assert items[0].mode == "merge"


def test_未知写入方式在开写之前终止(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(
        tmp_path,
        "recipe/demo/bootloader/recipe.yaml",
        BOOT_HEAD
        + "esp:\n  entries:\n    - {to: /simpleinit.uefi.cfg, from: files/cfg, mode: append}\n",
    )
    card_ = card(tmp_path, "demo/bootloader")
    table = esp_mod.load_table(layout_of(tmp_path), card_)
    with pytest.raises(RecipeError, match="mode 须为"):
        esp_mod.entries(card_, table)


def test_条目引用未声明的切片时结束在开烤之前(tmp_path: Path, capsys) -> None:
    write(tmp_path, "recipe/demo/bootloader/esp.yaml", TABLE)
    write(tmp_path, "recipe/demo/bootloader/recipe.yaml", BOOT_HEAD)
    write(
        tmp_path,
        "recipe/demo/android/recipe.yaml",
        ANDROID_HEAD + 'esp:\n  entries:\n    - {to: /aosp/boot.img, from: "@slice:boot"}\n',
    )
    code = main(["-r", str(tmp_path), "--color", "never", "bake", "demo/android", "--dry-run"])
    assert code == 1
    assert "未声明的切片 boot" in capsys.readouterr().err


def test_声明了_esp_却找不到表时终止(tmp_path: Path) -> None:
    write(tmp_path, "recipe/demo/android/recipe.yaml", ANDROID_HEAD + "esp:\n  entries: []\n")
    card_ = card(tmp_path, "demo/android")
    with pytest.raises(RecipeError, match="找不到 esp.yaml"):
        esp_mod.load_table(layout_of(tmp_path), card_)


def test_depends_不能指向自身(tmp_path: Path) -> None:
    write(
        tmp_path,
        "recipe/demo/android/recipe.yaml",
        ANDROID_HEAD.replace("depends: [demo/bootloader]", "depends: [demo/android]"),
    )
    with pytest.raises(RecipeError, match="指向自身"):
        card(tmp_path, "demo/android")


def test_depends_的形状(tmp_path: Path) -> None:
    write(
        tmp_path,
        "recipe/demo/android/recipe.yaml",
        ANDROID_HEAD.replace("depends: [demo/bootloader]", "depends: demo/bootloader"),
    )
    with pytest.raises(RecipeError, match="须为非空列表"):
        card(tmp_path, "demo/android")
