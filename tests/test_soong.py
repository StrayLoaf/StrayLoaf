# SPDX-License-Identifier: GPL-3.0-or-later
"""soong 构建单元：字段校验与真机外的一次真实编译。"""

from __future__ import annotations

import os
import shutil
from pathlib import Path

import pytest
from support import missing

from gloves.cli import main
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe
from gloves.ui import Ui
from oven import prebuilt, soong

AOSP = Path(os.environ.get("STRAYLOAF_AOSP_TREE", "/mnt/aosp"))
SOURCE = Path(__file__).parents[1] / "recipe/dby-w09/_shared/hals/lights"

HEAD = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    lights:
      version: "1"
      source: prebuilt
      prebuilt: "pantry:lights-hal"
      build:
        soong:
@BLOCK@
slices: []
"""


def write_recipe(root: Path, block: str) -> Path:
    path = root / "recipe/demo/gki/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(HEAD.replace("@BLOCK@", block), encoding="utf-8")
    return path


def soong_of(root: Path) -> dict:
    return soong.declared(load_recipe(Layout.discover(str(root)), "demo/gki"))["lights"]


def test_整树分析跳过树里的包装脚本(tmp_path: Path) -> None:
    """有包装脚本时读真实二进制。"""
    binary_dir = tmp_path / soong.HOST_BIN
    binary_dir.mkdir(parents=True)
    wrapper = binary_dir / "soong_build"
    script = "#!/bin/sh\nexec env GOMEMLIMIT=12GiB soong_build.real\n"
    wrapper.write_text(script, encoding="utf-8")
    assert soong._soong_build(tmp_path) == wrapper
    real = binary_dir / "soong_build.real"
    real.write_bytes(b"\x7fELF")
    assert soong._soong_build(tmp_path) == real


def test_缺少_soong_build_时终止(tmp_path: Path) -> None:
    with pytest.raises(GlovesError, match="soong_build"):
        soong._soong_build(tmp_path)


STAGE = "device/strayloaf/dby-w09/hals/lights"
MODULE = "android.hardware.lights-service.dby"


def fake_tree(root: Path, entries: list[tuple[str, str]], suffix: str = "") -> None:
    """一棵只含 ninja 分片与暂存目录的假树，用来测目标查找的范围。"""
    shard = root / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    for stage, name in entries:
        variant = "android_vendor_arm64_armv8-a"
        target = f"out/soong/.intermediates/{stage}/{name}/{variant}/{name}{suffix}"
        lines.append(f"build {target}: CXX {stage}")
        blueprint = root / stage / "Android.bp"
        blueprint.parent.mkdir(parents=True, exist_ok=True)
        if not blueprint.is_file():
            blueprint.write_text(f'cc_library {{\n    name: "{name}",\n}}\n', encoding="utf-8")
    shard.write_text("\n".join(lines) + "\n", encoding="utf-8")


def test_阶段目录的模块只认本目录目标(tmp_path: Path) -> None:
    """同一份源码曾铺在另一个暂存路径时，不限范围会挑到旧目标。"""
    fake_tree(tmp_path, [("device/other/hals/lights", MODULE)])
    blueprint = tmp_path / STAGE / "Android.bp"
    blueprint.parent.mkdir(parents=True)
    blueprint.write_text(f'cc_binary {{\n    name: "{MODULE}",\n}}\n', encoding="utf-8")
    local = soong._stage_modules(tmp_path, STAGE)
    assert local == {MODULE}
    found, missing = soong._find_targets(tmp_path, {MODULE: "bin/hw/x"}, STAGE, local)
    assert not found and missing == {MODULE}

    # 分片里出现阶段目录自己的目标之后能选出来
    fake_tree(tmp_path, [(STAGE, MODULE)])
    found, missing = soong._find_targets(tmp_path, {MODULE: "bin/hw/x"}, STAGE, local)
    assert set(found) == {MODULE} and not missing
    assert f"/{STAGE}/" in found[MODULE]


def test_树内公共模块在整棵树里找(tmp_path: Path) -> None:
    """AIDL 一类模块不在暂存目录里，限定范围会让它永远找不到。"""
    name = "android.hardware.light-V2-ndk"
    fake_tree(tmp_path, [("hardware/interfaces/light/aidl", name)], suffix=".so")
    found, missing = soong._find_targets(tmp_path, {name: "lib64/x.so"}, STAGE, set())
    assert set(found) == {name} and not missing


def test_模块清单补齐并剔除失效条目(tmp_path: Path) -> None:
    listing = tmp_path / "out/.module_paths/Android.bp.list"
    listing.parent.mkdir(parents=True)
    keep = tmp_path / "device/other/Android.bp"
    keep.parent.mkdir(parents=True)
    keep.write_text("cc_library {}", encoding="utf-8")
    # 末行不带换行符时补一个，条目之间不粘连；第二条指向已移走的文件
    listing.write_text("device/other/Android.bp\ndevice/gone/Android.bp", encoding="utf-8")
    nested = tmp_path / STAGE / "hal/Android.bp"
    nested.parent.mkdir(parents=True)
    nested.write_text("cc_library {}", encoding="utf-8")
    top = tmp_path / STAGE / "Android.bp"
    top.write_text("cc_binary {}", encoding="utf-8")
    soong._sync_bp_list(tmp_path, STAGE, Ui(color="never", quiet=True))
    lines = listing.read_text(encoding="utf-8").splitlines()
    assert lines == ["device/other/Android.bp", f"{STAGE}/Android.bp", f"{STAGE}/hal/Android.bp"]


def test_模块表必填(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          stage: device/loaf/x")
    with pytest.raises(RecipeError, match="modules"):
        soong_of(tmp_path)


def test_落点不得越出树外(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          modules: [{name: a, to: ../escape}]",
    )
    with pytest.raises(RecipeError, match="AOSP 树内"):
        soong_of(tmp_path)


def test_源码映射需要_stage(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          sources: [{from: ., to: .}]\n          modules: [{name: a, to: bin/hw/a}]",
    )
    with pytest.raises(RecipeError, match="stage"):
        soong_of(tmp_path)


def test_准备步骤须为_argv_列表(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          prepare: [make proto]\n          modules: [{name: a, to: bin/hw/a}]",
    )
    with pytest.raises(RecipeError, match="prepare"):
        soong_of(tmp_path)


def test_模块重复时终止(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          modules:\n"
        "            - {name: a, to: bin/hw/a}\n"
        "            - {name: a, to: bin/hw/b}",
    )
    with pytest.raises(RecipeError, match="重复"):
        soong_of(tmp_path)


def test_未声明预制产物时终止(tmp_path: Path) -> None:
    """两条途径共存：只有 build.soong、没给 prebuilt 时 --hal prebuilt 无物可用。"""
    path = write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    path.write_text(
        path.read_text(encoding="utf-8").replace('      prebuilt: "pantry:lights-hal"\n', ""),
        encoding="utf-8",
    )
    with pytest.raises(RecipeError, match="prebuilt"):
        soong_of(tmp_path)


def test_预制目录按_pantry_解析(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")
    with pytest.raises(RecipeError, match="prebuilt 目录缺失"):
        prebuilt.dir(layout, recipe, "lights")

    root = tmp_path / "pantry/demo/lights-hal/bin/hw"
    root.mkdir(parents=True)
    (root / "a").write_bytes(b"ELF")
    assert prebuilt.dir(layout, recipe, "lights") == tmp_path / "pantry/demo/lights-hal"


def test_选_prebuilt_时输入指纹来自预制目录(tmp_path: Path) -> None:
    """选预制途径不碰 AOSP 树：树不存在也能算出指纹，内容变化能察觉。"""
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    hal = tmp_path / "pantry/demo/lights-hal/bin/hw"
    hal.mkdir(parents=True)
    (hal / "a").write_bytes(b"ELF")

    recipe = load_recipe(layout, "demo/gki", hal="prebuilt")
    entries = soong.inputs(layout, recipe)
    labels = {entry["path"] for entry in entries}
    assert "soong/lights/prebuilt" in labels

    (hal / "a").write_bytes(b"ELF2")
    changed = soong.inputs(layout, recipe)
    assert changed != entries


def test_指定树缺失时非终端终止(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")
    spec = soong.declared(recipe)["lights"]
    with pytest.raises(RecipeError, match="AOSP 树不完整"):
        soong.tree_path(recipe, {**spec, "tree": str(tmp_path / "no-tree")})


def test_lights_在真实_AOSP_树里编出并落盘(tmp_path: Path, capsys) -> None:
    """一次真实的 soong 编译：同步源码、找 ninja 目标、编出产物、装进 artifacts。"""
    if missing("rg"):
        pytest.skip("缺少 rg")
    if not (AOSP / "out/soong/soong.aosp_arm64.variables").is_file():
        pytest.skip(f"AOSP 树没有 lunch 过: {AOSP}")
    if not (SOURCE / "Android.bp").is_file():
        pytest.skip(f"缺少 HAL 源码: {SOURCE}")

    recipe = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  toolchain:
    aosp_tree: @AOSP@
  ingredient:
    lights:
      version: "1"
      source: local
      path: @SOURCE@
      prebuilt: "pantry:lights-hal"
      build:
        soong:
          stage: device/strayloaf/dby-w09/hals/lights
          modules:
            - {name: android.hardware.lights-service.dby,
               to: bin/hw/android.hardware.lights-service.dby}
            - {name: android.hardware.light-V2-ndk,
               to: lib64/android.hardware.light-V2-ndk.so}
slices: []
""".replace("@AOSP@", str(AOSP)).replace("@SOURCE@", str(SOURCE))
    (tmp_path / "recipe/demo/gki").mkdir(parents=True)
    (tmp_path / "recipe/demo/gki/recipe.yaml").write_text(recipe, encoding="utf-8")

    assert main(["-r", str(tmp_path), "--color", "never", "fetch", "demo/gki"]) == 0
    baked = main(["-r", str(tmp_path), "--color", "never", "bake", "demo/gki", "--stage", "mix"])
    assert baked == 0

    artifacts = tmp_path / "out/oven/demo/gki/mix/artifacts/lights"
    binary = artifacts / "bin/hw/android.hardware.lights-service.dby"
    library = artifacts / "lib64/android.hardware.light-V2-ndk.so"
    assert binary.stat().st_size > 0
    assert binary.stat().st_mode & 0o111
    assert library.stat().st_size > 0
    assert not library.stat().st_mode & 0o111
    shutil.rmtree(tmp_path / "out")
