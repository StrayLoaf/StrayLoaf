# SPDX-License-Identifier: GPL-3.0-or-later
"""树外包构建单元：取源清单、跨原料校验、产物布局与 rootfs 落位。"""

from __future__ import annotations

from pathlib import Path

import pytest
import support

from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, load_recipe
from gloves.ui import Ui
from oven import crumb, dkms, rootfs

HEAD = """schema: 1
device: demo
system: mainline
hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient:
    kernel:
      version: 7.3.8
      source: local
      path: kernel
      build:
        env: {{ARCH: arm64, CROSS_COMPILE: "{{cross}}"}}
{units}
slices:
  - {{name: rootfs, format: ext4, source: rootfs, size: 8M}}
"""

UNIT = """    module:
      version: "1.0"
      source: local
      path: pkg
      build:
        dkms:
          kernel: {kernel}
          patches: [patches/0001-demo.patch]
"""


def write(path: Path, text: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def load(root: Path, units: str) -> tuple[Layout, Recipe]:
    """写一份最小配方并解析，返回布局与配方对象。"""
    write(
        root / "recipe" / "demo" / "mainline" / "recipe.yaml",
        HEAD.format(units=units),
    )
    layout = Layout(root)
    return layout, load_recipe(layout, "demo/mainline")


def test_取源清单忽略注释与空行(tmp_path: Path) -> None:
    manifest = write(
        tmp_path / "sources",
        "# 注释行\n\ndrivers/a.c drivers/a.c\n# 行尾注释\ndrivers/b .\n",
    )
    assert dkms.read_manifest(manifest) == [("drivers/a.c", "drivers/a.c"), ("drivers/b", ".")]


def test_取源清单列数不足时终止(tmp_path: Path) -> None:
    manifest = write(tmp_path / "sources", "drivers/a.c\n")
    with pytest.raises(RecipeError, match="两列"):
        dkms.read_manifest(manifest)


def test_取源按清单铺文件与目录(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel"
    write(kernel / "drivers/a.c", "int a;\n")
    write(kernel / "drivers/dir/b.c", "int b;\n")
    manifest = write(
        tmp_path / "pkg" / "sources", "drivers/a.c drivers/a.c\ndrivers/dir drivers/dir\n"
    )
    tree = tmp_path / "tree"
    tree.mkdir()
    dkms._stage_sources("module", kernel, tree, manifest)
    assert (tree / "drivers/a.c").read_text(encoding="utf-8") == "int a;\n"
    assert (tree / "drivers/dir/b.c").read_text(encoding="utf-8") == "int b;\n"


def test_取源指向内核里不存在的路径时终止(tmp_path: Path) -> None:
    kernel = tmp_path / "kernel"
    kernel.mkdir()
    manifest = write(tmp_path / "pkg" / "sources", "drivers/missing.c drivers/missing.c\n")
    tree = tmp_path / "tree"
    tree.mkdir()
    with pytest.raises(GlovesError, match="不存在的路径"):
        dkms._stage_sources("module", kernel, tree, manifest)


def test_dkms_指向未声明的原料时终止(tmp_path: Path) -> None:
    _, recipe = load(tmp_path, UNIT.format(kernel="nope"))
    with pytest.raises(RecipeError, match="指向未声明的原料"):
        dkms.declared(recipe)


def test_dkms_不能指向自身(tmp_path: Path) -> None:
    units = """    module:
      version: "1.0"
      source: local
      path: pkg
      build:
        dkms: {kernel: module}
"""
    _, recipe = load(tmp_path, units)
    with pytest.raises(RecipeError, match="不能指向自身"):
        dkms.declared(recipe)


def test_补丁字段须为路径列表(tmp_path: Path) -> None:
    units = """    module:
      version: "1.0"
      source: local
      path: pkg
      build:
        dkms:
          kernel: kernel
          patches: patches/0001-demo.patch
"""
    _, recipe = load(tmp_path, units)
    block = dkms.declared(recipe)["module"]
    assert block["patches"] == ["patches/0001-demo.patch"]


def test_dkms_声明取出补丁列表(tmp_path: Path) -> None:
    _, recipe = load(tmp_path, UNIT.format(kernel="kernel"))
    block = dkms.declared(recipe)["module"]
    assert block["kernel"] == "kernel"
    assert block["patches"] == ["patches/0001-demo.patch"]


def test_树外包继承内核的编译环境(tmp_path: Path) -> None:
    """ARCH 与 CROSS_COMPILE 写在内核单元：缺席时 kbuild 会改用宿主编译器。"""
    _, recipe = load(tmp_path, UNIT.format(kernel="kernel"))
    env = dkms._kernel_env(recipe, "kernel", {"ARCH": "x86", "EXTRA": "1"}, 4)
    assert env["ARCH"] == "x86"
    assert "CROSS_COMPILE" in env
    assert env["EXTRA"] == "1"


def test_产物分成模块目录与源码目录(tmp_path: Path) -> None:
    stage = tmp_path / "mix"
    tree = stage / "build" / "module"
    write(tree / "dkms.conf", 'PACKAGE_NAME="demo"\nPACKAGE_VERSION="1.0"\n')
    write(tree / "Makefile", "obj-m += demo.o\n")
    write(tree / "demo.c", "int demo;\n")
    write(tree / "demo.o", "object\n")
    write(tree / "demo.ko", "module\n")
    records = dkms._collect(
        "module",
        tree,
        [tree / "demo.ko"],
        "demo",
        "1.0",
        "7.3.8-2-aarch64-ARCH",
        stage,
        Ui(verbose=False),
    )
    modules = stage / "artifacts" / "module" / "modules" / "lib" / "modules"
    assert (modules / "7.3.8-2-aarch64-ARCH/updates/dkms/demo.ko").is_file()
    source = stage / "artifacts" / "module" / "source" / "demo-1.0"
    assert (source / "demo.c").is_file()
    assert not (source / "demo.o").exists()
    assert not (source / "demo.ko").exists()
    assert [item["path"] for item in records] == [
        "artifacts/module/modules",
        "artifacts/module/source",
    ]
    assert records[0]["release"] == "7.3.8-2-aarch64-ARCH"
    assert records[1]["package"] == "demo"


def prepare_stage(root: Path, release: str, module_release: str) -> Layout:
    """铺一份 mix 阶段目录：内核构建树的版本串与树外包的模块版本。"""
    layout = Layout(root)
    stage = crumb.stage_dir(layout, "demo/mainline", "mix")
    write(stage / "build" / "kernel" / "include" / "config" / "kernel.release", release)
    source = stage / "artifacts" / "module" / "source" / "demo-1.0"
    write(source / "dkms.conf", 'PACKAGE_NAME="demo"\n')
    module = stage / "artifacts" / "module" / "modules" / "lib" / "modules"
    write(module / module_release / "updates" / "dkms" / "demo.ko", "module\n")
    return layout


def test_发行版内核与模块头不一致时终止(tmp_path: Path) -> None:
    layout, recipe = load(tmp_path, UNIT.format(kernel="kernel"))
    prepare_stage(tmp_path, "7.3.8-2-aarch64-ARCH", "7.3.8-2-aarch64-ARCH")
    root = tmp_path / "root"
    (root / "usr" / "lib" / "modules" / "7.3.9-1-aarch64-ARCH").mkdir(parents=True)
    with pytest.raises(GlovesError, match="发行版内核已升版"):
        rootfs._install_dkms(layout, recipe, root, Ui(verbose=False))


@support.skip_without("depmod")
def test_树外包铺进_rootfs(tmp_path: Path) -> None:
    support.require_sandbox()
    layout, recipe = load(tmp_path, UNIT.format(kernel="kernel"))
    release = "7.3.8-2-aarch64-ARCH"
    prepare_stage(tmp_path, release, release)
    root = tmp_path / "root"
    (root / "usr" / "lib" / "modules" / release).mkdir(parents=True)
    # Arch 的 /lib 是指向 usr/lib 的符号链接，depmod 按 /lib/modules 查找
    (root / "lib").symlink_to("usr/lib")
    rootfs._install_dkms(layout, recipe, root, Ui(verbose=False))
    assert (root / "usr" / "src" / "demo-1.0" / "dkms.conf").is_file()
    assert (root / "usr" / "lib" / "modules" / release / "updates" / "dkms" / "demo.ko").is_file()
