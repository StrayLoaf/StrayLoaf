# SPDX-License-Identifier: GPL-3.0-or-later
"""宿主依赖清单：按配方与阶段算出要查的工具，缺件一次列全。"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves import toolchain
from gloves.cli import main
from gloves.errors import GlovesError
from gloves.layout import Layout
from gloves.recipe import Recipe, load_recipe

FIT_SLICE = """slices:
  - name: fit
    format: fit
    its: fit.its
"""

CHOICE_SLICE = """slices:
  - name: rootfs
    format: "@filesystem"
    source: "@rootfs"
    size: 32M
"""

CHOICE_ROOTFS = """rootfs:
  base: userspace
  options:
    - key: filesystem
      type: choice
      choices: [ext4, f2fs]
      default: ext4
"""

BUILD_INGREDIENT = """    userspace:
      version: "1.0"
      build:
        targets: [all]
        outputs:
          - {from: userspace, to: userspace}
"""


def make_recipe(
    root: Path, *, slices: str, extra: str = "", ingredient: str | None = None
) -> Recipe:
    """写出一份配方卡并读回，配方只带清单核对需要的段。"""
    declared = ingredient or '    userspace:\n      version: "1.0"\n'
    text = f"""schema: 1
device: demo
system: mainline
hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
{declared}  pantry: []
{extra}{slices}"""
    path = root / "recipe/demo/mainline/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return load_recipe(Layout.discover(str(root)), "demo/mainline")


def names(recipe: Recipe, stages: tuple[str, ...], pinned: dict | None = None) -> set[str]:
    return {tool.name for tool in toolchain.required(recipe, stages, pinned)}


def test_清单覆盖引用的每个名字() -> None:
    """清单是唯一来源：增加沙箱或格式依赖时需同时补上表项。"""
    referenced = set(toolchain.SANDBOX) | set(toolchain.ROOTFS)
    for format_tools in toolchain.FORMAT_TOOLS.values():
        referenced |= set(format_tools)
    assert referenced <= set(toolchain.TOOLS)


def test_切片格式决定打包工具(tmp_path: Path) -> None:
    recipe = make_recipe(tmp_path, slices=CHOICE_SLICE, extra=CHOICE_ROOTFS)
    stages = ("prepare", "mix", "bake", "pack")

    loose = names(recipe, stages)
    # 尚未选定格式时按声明的候选准备，交互阶段选到哪一种都不会缺件
    assert {"mkfs.ext4", "mkfs.f2fs", "sload.f2fs"} <= loose

    pinned = names(recipe, stages, pinned={"filesystem": "ext4"})
    assert "mkfs.ext4" in pinned
    assert not {"mkfs.f2fs", "sload.f2fs"} & pinned


def test_阶段决定依赖范围(tmp_path: Path) -> None:
    recipe = make_recipe(tmp_path, slices=FIT_SLICE, ingredient=BUILD_INGREDIENT)

    prepare = names(recipe, ("prepare",))
    assert {"git", "cp"} <= prepare
    assert "make" not in prepare
    assert "mkimage" not in prepare

    whole = names(recipe, ("prepare", "mix", "bake", "pack"))
    assert {"make", "mkimage", "tar", "zstd"} <= whole
    assert "mkfs.ext4" not in whole


def test_rootfs_声明带入装包与沙箱工具(tmp_path: Path) -> None:
    recipe = make_recipe(tmp_path, slices=CHOICE_SLICE, extra=CHOICE_ROOTFS)
    tools = names(recipe, ("prepare", "mix"))
    assert {"pacman", "pacman-key", "systemctl", "visudo", "bsdtar"} <= tools
    assert set(toolchain.SANDBOX) <= tools


def test_只有_mix_阶段才查交叉编译器(tmp_path: Path) -> None:
    recipe = make_recipe(
        tmp_path, slices=FIT_SLICE, extra="  toolchain:\n    cross: example-prefix-\n"
    )
    assert "example-prefix-gcc" in names(recipe, ("prepare", "mix"))
    assert not any(name.endswith("gcc") for name in names(recipe, ("prepare",)))


def test_Rust_与_NDK_声明带入_cargo(tmp_path: Path) -> None:
    """Rust 原料经 cargo 与 cargo-ndk 编：声明了才查，不拖累不编 Rust 的配方。"""
    ingredient = """    tool:
      version: "1.0"
      build:
        script: tools/host/build.sh
        outputs:
          - {from: out, to: out}
"""
    plain = make_recipe(tmp_path, slices=FIT_SLICE, ingredient=ingredient)
    assert not {"cargo", "cargo-ndk"} & names(plain, ("prepare", "mix"))

    rust = make_recipe(
        tmp_path,
        slices=FIT_SLICE,
        ingredient=ingredient,
        extra='  toolchain:\n    rust: "1.100.0"\n    ndk: true\n',
    )
    assert {"rustc", "cargo", "cargo-ndk"} <= names(rust, ("prepare", "mix"))


def test_缺件一次列全(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    recipe = make_recipe(tmp_path, slices=CHOICE_SLICE, extra=CHOICE_ROOTFS)
    monkeypatch.setitem(
        toolchain.TOOLS,
        "mkfs.ext4",
        toolchain.Tool("not-a-real-mkfs-ext4", "生成 ext4 payload", "e2fsprogs"),
    )
    monkeypatch.setitem(
        toolchain.TOOLS,
        "mkfs.f2fs",
        toolchain.Tool("not-a-real-mkfs-f2fs", "生成 f2fs payload", "f2fs-tools"),
    )

    with pytest.raises(GlovesError) as caught:
        toolchain.require(toolchain.required(recipe, ("bake",)), "宿主")
    message = str(caught.value)
    assert message.startswith("宿主依赖缺失")
    assert "not-a-real-mkfs-ext4" in message
    assert "e2fsprogs" in message
    assert "not-a-real-mkfs-f2fs" in message


def test_开烤前终止且不进入阶段(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    make_recipe(tmp_path, slices=FIT_SLICE)
    monkeypatch.setitem(
        toolchain.TOOLS,
        "mkimage",
        toolchain.Tool("not-a-real-mkimage", "渲染 fit payload", "uboot-tools"),
    )
    code = main(["-r", str(tmp_path), "--color", "never", "bake", "demo/mainline"])
    assert code == 1
    assert "宿主依赖缺失" in capsys.readouterr().err
    assert not (tmp_path / "out/oven/demo/mainline").exists()


def test_dry_run_报告缺件但照常返回(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    make_recipe(tmp_path, slices=FIT_SLICE)
    monkeypatch.setitem(
        toolchain.TOOLS,
        "mkimage",
        toolchain.Tool("not-a-real-mkimage", "渲染 fit payload", "uboot-tools"),
    )
    code = main(["-r", str(tmp_path), "--color", "never", "bake", "demo/mainline", "--dry-run"])
    out = capsys.readouterr().out
    assert code == 0
    assert "not-a-real-mkimage" in out
    assert "缺失" in out
