# SPDX-License-Identifier: GPL-3.0-or-later
"""apk 构建单元：RRO 覆盖包的字段校验与一次真实打包。"""

from __future__ import annotations

import os
import subprocess
import zipfile
from pathlib import Path

import pytest
from support import require

import oven
from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe
from oven import apk

AOSP = Path(os.environ.get("STRAYLOAF_AOSP_TREE", "/mnt/aosp"))
SOURCE = Path(__file__).parents[1] / "recipe/dby-w09/aosp16/shared/overlays/display"

HEAD = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    overlay:
      version: "1"
      source: prebuilt
      prebuilt: "pantry:overlay"
      build:
        apk:
@BLOCK@
slices: []
"""


def write_recipe(root: Path, block: str) -> Path:
    path = root / "recipe/demo/gki/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(HEAD.replace("@BLOCK@", block), encoding="utf-8")
    return path


def declared(root: Path) -> dict:
    return apk.declared(load_recipe(Layout.discover(str(root)), "demo/gki"))


def test_落点缺省为_overlay_下与角色同名(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          files: []")
    assert declared(tmp_path)["overlay"]["to"] == "overlay/overlay.apk"


def test_落点写成绝对路径时终止(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          to: /vendor/overlay/a.apk")
    with pytest.raises(RecipeError, match="to 须写成相对产物根"):
        declared(tmp_path)


def test_树内输入写成绝对路径时终止(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          android_jar: /opt/android.jar")
    with pytest.raises(RecipeError, match="android_jar 须写成相对 AOSP 树"):
        declared(tmp_path)


def test_附加文件缺少_to_时终止(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          files: [{from: overlay-config.xml}]")
    with pytest.raises(RecipeError, match="每项须有 from 与 to"):
        declared(tmp_path)


def test_未声明预制产物时终止(tmp_path: Path) -> None:
    """两条途径共存：只有 build.apk、没给 prebuilt 时 --hal prebuilt 无物可用。"""
    path = write_recipe(tmp_path, "          files: []")
    path.write_text(
        path.read_text(encoding="utf-8").replace('      prebuilt: "pantry:overlay"\n', ""),
        encoding="utf-8",
    )
    with pytest.raises(RecipeError, match="prebuilt"):
        declared(tmp_path)


def test_两种构建后端不得并存(tmp_path: Path) -> None:
    """soong 与 apk 各自独占一轮，同时声明时无法判定该用哪一套。"""
    path = write_recipe(tmp_path, "          files: []")
    path.write_text(
        path.read_text(encoding="utf-8").replace(
            "        apk:\n",
            "        soong:\n          modules: [{name: a, to: bin/hw/a}]\n        apk:\n",
        ),
        encoding="utf-8",
    )
    with pytest.raises(RecipeError, match="只能选一种后端"):
        load_recipe(Layout.discover(str(tmp_path)), "demo/gki")


def test_选_prebuilt_时输入指纹来自预制目录(tmp_path: Path) -> None:
    """选预制途径时指纹只来自预制目录：树不存在也能算出指纹，内容变化能察觉。"""
    write_recipe(tmp_path, "          files: []")
    layout = Layout.discover(str(tmp_path))
    built = tmp_path / "pantry/demo/overlay/overlay/overlay.apk"
    built.parent.mkdir(parents=True)
    built.write_bytes(b"APK")

    recipe = load_recipe(layout, "demo/gki", hal="prebuilt")
    entries = apk.inputs(layout, recipe)
    assert "apk/overlay/prebuilt" in {entry["path"] for entry in entries}

    built.write_bytes(b"APK2")
    assert apk.inputs(layout, recipe) != entries


def test_预制目录缺失时开烤前终止(tmp_path: Path) -> None:
    """--hal prebuilt 的目录不在时在 validate 阶段终止。"""
    write_recipe(tmp_path, "          files: []")
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki", hal="prebuilt")
    with pytest.raises(RecipeError, match="prebuilt 目录缺失"):
        oven.validate(layout, recipe)


def test_覆盖包在真实工具里打出来(tmp_path: Path, capsys) -> None:
    """一次真实的打包：aapt2 编译资源并链接、zipalign 对齐、apksigner 签名并复核。"""
    require("aapt2", "zipalign", "apksigner", "java")
    android_jar = AOSP / apk.DEFAULT_ANDROID_JAR
    if not android_jar.is_file():
        pytest.skip(f"AOSP 树缺 {apk.DEFAULT_ANDROID_JAR}: {AOSP}")
    for name in (apk.DEFAULT_KEY, apk.DEFAULT_CERT):
        if not (AOSP / name).is_file():
            pytest.skip(f"AOSP 树缺 {name}: {AOSP}")
    if not (SOURCE / "AndroidManifest.xml").is_file():
        pytest.skip(f"缺少覆盖包源码: {SOURCE}")

    recipe = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  toolchain:
    aosp_tree: @AOSP@
  ingredient:
    display-overlay:
      version: "1"
      source: local
      path: @SOURCE@
      prebuilt: "pantry:overlay"
      build:
        apk:
          to: overlay/StrayLoafAutoBrightness.apk
          files:
            - {from: overlay-config.xml, to: overlay/config/config.xml}
slices: []
""".replace("@AOSP@", str(AOSP)).replace("@SOURCE@", str(SOURCE))
    (tmp_path / "recipe/demo/gki").mkdir(parents=True)
    (tmp_path / "recipe/demo/gki/recipe.yaml").write_text(recipe, encoding="utf-8")

    assert main(["-r", str(tmp_path), "--color", "never", "fetch", "demo/gki"]) == 0
    argv = ["-r", str(tmp_path), "--color", "never", "bake", "demo/gki", "--stage", "mix"]
    assert main(argv) == 0, capsys.readouterr().err

    root = tmp_path / "out/oven/demo/gki/mix/artifacts/display-overlay"
    built = root / "overlay/StrayLoafAutoBrightness.apk"
    assert zipfile.is_zipfile(built)
    with zipfile.ZipFile(built) as archive:
        names = set(archive.namelist())
    assert {"AndroidManifest.xml", "resources.arsc"} <= names
    # 启用表与 APK 一起落进产物根：vendor 段按 overlay/config/config.xml 启用两个包
    config = root / "overlay/config/config.xml"
    assert config.read_text(encoding="utf-8") == (SOURCE / "overlay-config.xml").read_text(
        encoding="utf-8"
    )
    # 签名由 apksigner 独立复核一次；装进镜像之后再验证需要解出 ext4
    verify = subprocess.run(
        ["apksigner", "verify", str(built)], capture_output=True, text=True, check=False
    )
    assert verify.returncode == 0, verify.stderr
    # 覆盖包带上真实资源，OverlayManagerService 才能扫描到可合并的内容
    dump = subprocess.run(
        ["aapt2", "dump", "resources", str(built)], capture_output=True, text=True, check=False
    )
    assert dump.returncode == 0, dump.stderr
    assert "config_automatic_brightness_available" in dump.stdout


VENDOR = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  toolchain:
    aosp_tree: @AOSP@
  ingredient:
    display-overlay:
      version: "1"
      source: local
      path: @SOURCE@
      prebuilt: "pantry:overlay"
      build:
        apk:
          to: overlay/StrayLoafAutoBrightness.apk
          files:
            - {from: overlay-config.xml, to: overlay/config/config.xml}
vendor:
  roots:
    display-overlay: "@artifacts/display-overlay"
  lists:
    - {list: overlay.list, roots: [display-overlay]}
slices: []
"""

OVERLAY_LIST = """overlay/StrayLoafAutoBrightness.apk vendor_overlay_file display-overlay
overlay/config/config.xml vendor_overlay_file display-overlay
"""


def test_覆盖包经_vendor_段铺进镜像树(tmp_path: Path, capsys) -> None:
    """新构建的包经 @artifacts 根进入 vendor 树：两处声明对得上，产物与启用表都就位。"""
    require("aapt2", "zipalign", "apksigner", "java")
    if not (AOSP / apk.DEFAULT_ANDROID_JAR).is_file():
        pytest.skip(f"AOSP 树缺 {apk.DEFAULT_ANDROID_JAR}: {AOSP}")
    write = tmp_path / "recipe/demo/gki"
    write.mkdir(parents=True)
    (write / "recipe.yaml").write_text(
        VENDOR.replace("@AOSP@", str(AOSP)).replace("@SOURCE@", str(SOURCE)), encoding="utf-8"
    )
    (write / "overlay.list").write_text(OVERLAY_LIST, encoding="utf-8")

    assert main(["-r", str(tmp_path), "--color", "never", "fetch", "demo/gki"]) == 0
    argv = ["-r", str(tmp_path), "--color", "never", "bake", "demo/gki", "--stage", "mix"]
    assert main(argv) == 0, capsys.readouterr().err

    tree = tmp_path / "out/oven/demo/gki/mix/vendor/tree"
    assert zipfile.is_zipfile(tree / "overlay/StrayLoafAutoBrightness.apk")
    assert (tree / "overlay/config/config.xml").is_file()
    # 标签随内容一起写：vendor 策略里的 vendor_overlay_file 是这一处的落点
    labels = (tmp_path / "out/oven/demo/gki/mix/vendor/labels").read_text(encoding="utf-8")
    assert "overlay/StrayLoafAutoBrightness.apk\tvendor_overlay_file" in labels
