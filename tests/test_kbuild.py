# SPDX-License-Identifier: GPL-3.0-or-later
"""树外内核模块：kbuild 声明校验与单元排序。"""

from __future__ import annotations

from pathlib import Path

import pytest
from support import require

from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import Recipe, load_recipe
from gloves.ui import Ui
from oven import kbuild, mix

HEAD = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel:
      version: 6.18.0
      source: local
      path: kernel
      build:
        env: {ARCH: arm64, LLVM: "1"}
{units}
"""


def write(path: Path, text: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def load(root: Path, units: str):
    write(root / "recipe/demo/gki/recipe.yaml", HEAD.replace("{units}", units))
    (root / "recipe/demo/gki/pkg").mkdir(parents=True, exist_ok=True)
    return load_recipe(Layout(root), "demo/gki")


UNIT = """    module:
      version: "1.0"
      source: local
      path: pkg
      build:
        kbuild:
          kernel: {kernel}
          modules: [demo]
"""


def test_kbuild_声明取出模块与额外符号表(tmp_path: Path) -> None:
    units = """    first:
      version: "1.0"
      source: local
      path: pkg
      build:
        kbuild:
          kernel: kernel
          modules: [demo]
    second:
      version: "1.0"
      source: local
      path: pkg
      build:
        kbuild:
          kernel: kernel
          modules: [demo2]
          extra: [first]
"""
    recipe = load(tmp_path, units)
    blocks = kbuild.declared(recipe)
    assert list(blocks) == ["first", "second"]
    assert blocks["second"]["extra"] == ["first"]


def test_kbuild_指向未声明内核时终止(tmp_path: Path) -> None:
    recipe = load(tmp_path, UNIT.format(kernel="missing"))
    with pytest.raises(RecipeError, match="指向未声明的原料"):
        kbuild.declared(recipe)


def test_kbuild_不能指向自身(tmp_path: Path) -> None:
    recipe = load(tmp_path, UNIT.format(kernel="module"))
    with pytest.raises(RecipeError, match="不能指向自身"):
        kbuild.declared(recipe)


def test_kbuild_额外符号表须指向_kbuild_单元(tmp_path: Path) -> None:
    units = """    module:
      version: "1.0"
      source: local
      path: pkg
      build:
        kbuild:
          kernel: kernel
          extra: [kernel]
"""
    recipe = load(tmp_path, units)
    with pytest.raises(RecipeError, match="未声明的 kbuild 单元"):
        kbuild.declared(recipe)


def test_kbuild_单元排在提供内核构建树的单元之后() -> None:
    units = {
        "qcom-npu": {"kbuild": {"kernel": "kernel", "extra": ["npucc"]}},
        "npucc": {"kbuild": {"kernel": "kernel"}},
        "kernel": {"env": {"ARCH": "arm64"}},
    }
    assert list(mix._ordered(units)) == ["kernel", "npucc", "qcom-npu"]


def test_kbuild_互相引用时终止() -> None:
    units = {
        "a": {"kbuild": {"kernel": "kernel", "extra": ["b"]}},
        "b": {"kbuild": {"kernel": "kernel", "extra": ["a"]}},
        "kernel": {},
    }
    with pytest.raises(RecipeError, match="互相引用"):
        mix._ordered(units)


def test_kbuild_预制缓存按内核版本与指纹复用(tmp_path: Path) -> None:
    require("depmod")
    layout = Layout(tmp_path)
    recipe = Recipe(
        device="demo",
        system="gki",
        path=tmp_path / "recipe/demo/gki/recipe.yaml",
        data={"inputs": {"ingredient": {}}},
    )
    stage = tmp_path / "out/oven/demo/gki/mix"
    write(stage / "build/kernel/include/config/kernel.release", "6.18.39-r4\n")
    flat = stage / "artifacts/driver/modules/lib/modules/6.18.39-r4"
    write(flat / "demo.ko", "module bytes\n")
    records = [
        {
            "ingredient": "driver",
            "path": "artifacts/driver/modules",
            "tree": "old",
            "release": "6.18.39-r4",
            "modules": ["demo"],
        }
    ]
    block = {"kernel": "kernel", "modules": ["demo"], "extra": []}
    digest = "abc123"
    kbuild.store_cache(layout, recipe, "driver", stage, records, digest, Ui(color="never"))
    unit = tmp_path / "pantry/demo/kernel-module/6.18.39-r4/abc123/driver"
    assert (unit / "meta.json").is_file()
    assert (unit / "modules/lib/modules/6.18.39-r4/demo.ko").read_text(encoding="utf-8") == (
        "module bytes\n"
    )

    fresh = tmp_path / "out/oven/demo/gki/mix2"
    write(fresh / "build/kernel/include/config/kernel.release", "6.18.39-r4\n")
    restored = kbuild.restore_cache(
        layout, recipe, "driver", block, fresh, digest, Ui(color="never")
    )
    assert restored is not None
    assert restored[0]["release"] == "6.18.39-r4"
    assert restored[0]["modules"] == ["demo"]
    cached = fresh / "artifacts/driver/modules/lib/modules/6.18.39-r4/demo.ko"
    assert cached.read_text(encoding="utf-8") == "module bytes\n"
    assert (
        kbuild.restore_cache(layout, recipe, "driver", block, fresh, "other", Ui(color="never"))
        is None
    )


def test_kbuild_汇总产出模块树与加载清单(tmp_path: Path) -> None:
    require("depmod")
    stage = tmp_path / "stage"
    write(stage / "build/kernel/include/config/kernel.release", "6.18.0-demo\n")
    for role, name in (("first", "first.ko"), ("second", "second.ko")):
        flat = stage / "artifacts" / role / "modules/lib/modules/6.18.0-demo"
        write(flat / name, "")
    recipe = Recipe(
        device="demo",
        system="gki",
        path=tmp_path / "recipe/demo/gki/recipe.yaml",
        data={},
    )
    blocks = {
        "first": {"kernel": "kernel", "modules": ["first"]},
        "second": {"kernel": "kernel", "modules": ["second"], "extra": ["first"]},
    }
    record = kbuild.aggregate(Layout(tmp_path), recipe, blocks, stage, Ui(color="never"))
    assert record is not None
    flat = stage / "artifacts/dlkm/modules/lib/modules/6.18.0-demo"
    assert (flat / "modules.load").read_text(encoding="utf-8") == "first.ko\nsecond.ko\n"
    assert (flat / "modules.dep").is_file()
    assert record["release"] == "6.18.0-demo"
