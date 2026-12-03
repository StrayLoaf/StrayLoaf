# SPDX-License-Identifier: GPL-3.0-or-later
"""磁盘空间预检：分项估算、reflink 探测与开烤前的终止。"""

from __future__ import annotations

from pathlib import Path

from support import require

from gloves import space
from gloves.cli import main
from gloves.errors import GlovesError
from gloves.layout import Layout
from gloves.recipe import Recipe, load_recipe
from gloves.ui import Ui
from oven.crumb import STAGES

GIB = 1 << 30

RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: mainline
  libc: glibc
rootfs:
  base: userspace
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      ref: v1
      build:
        make: make
        targets: [Image]
    userspace:
      version: "2.0"
      source: git
      ref: v2
  pantry: []
slices:
  - name: fit
    format: fit
    its: fit.its
  - name: rootfs
    format: ext4
    source: "@rootfs"
    size: 8G
"""


def setup(tmp_path: Path, text: str = RECIPE) -> tuple[Layout, Recipe]:
    """搭出仓库骨架与配方卡，ingredient 树按固定体积铺两份。"""
    (tmp_path / "recipe").mkdir(exist_ok=True)
    path = tmp_path / "recipe/testdev/mainline/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    write(tmp_path, "ingredient/kernel/1.0/kernel.bin", 1000)
    write(tmp_path, "ingredient/userspace/2.0/base.bin", 2000)
    layout = Layout.discover(str(tmp_path))
    return layout, load_recipe(layout, "testdev/mainline")


def write(root: Path, relative: str, size: int) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"x" * size)
    return path


def fixed(monkeypatch, *, reflink: bool, available: int = 1 << 40) -> None:
    monkeypatch.setattr(space, "supports_reflink", lambda directory: reflink)
    monkeypatch.setattr(space, "available_bytes", lambda directory: available)


def test_无_reflink_时展开与基础各计一份(tmp_path: Path, monkeypatch) -> None:
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=False)

    plan = space.estimate(layout, recipe, STAGES)

    assert plan.expand == 3000
    # 编译树连同复制过来的源码：源码 1000 × 2.5
    assert plan.build == 2500
    # rootfs 基础再克隆一份到 mix/rootfs
    assert plan.baseline == 2000
    assert plan.payload == 8 * GIB
    assert plan.pack == 8 * GIB + 4 * GIB
    assert plan.unknown == ("fit",)


def test_reflink_时只计对象文件与新增数据(tmp_path: Path, monkeypatch) -> None:
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=True)

    plan = space.estimate(layout, recipe, STAGES)

    assert plan.expand == 0
    assert plan.baseline == 0
    # 源码部分与 prepare 产物共享，只有对象文件是新数据
    assert plan.build == 1500
    assert plan.pack == 4 * GIB


def test_只到_prepare_时不查打包尺寸(tmp_path: Path, monkeypatch) -> None:
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=False)

    plan = space.estimate(layout, recipe, ("prepare",))

    assert plan.payload == 0
    assert plan.pack == 0
    assert plan.needed == 3000


def test_avb_分区尺寸优先于声明尺寸(tmp_path: Path, monkeypatch) -> None:
    text = RECIPE.replace(
        'source: "@rootfs"\n    size: 8G',
        'source: "@rootfs"\n    avb: {partition: rootfs, size: 64M}',
    )
    layout, recipe = setup(tmp_path, text)
    fixed(monkeypatch, reflink=True)

    plan = space.estimate(layout, recipe, STAGES)

    assert plan.payload == 64 << 20


def test_未声明尺寸的文件系统切片按缺省值计(tmp_path: Path, monkeypatch) -> None:
    text = RECIPE.replace("\n    size: 8G", "")
    layout, recipe = setup(tmp_path, text)
    fixed(monkeypatch, reflink=True)

    plan = space.estimate(layout, recipe, STAGES)

    assert plan.payload == 512 << 20
    assert plan.unknown == ("fit",)


def test_尺寸写_auto_的切片列为未计入(tmp_path: Path, monkeypatch) -> None:
    """``size: auto`` 由 bake 按源目录内容推算，开烤前没有那份目录。"""
    text = RECIPE.replace("\n    size: 8G", "\n    size: auto")
    layout, recipe = setup(tmp_path, text)
    fixed(monkeypatch, reflink=True)

    plan = space.estimate(layout, recipe, STAGES)

    assert plan.payload == 0
    assert plan.unknown == ("fit", "rootfs")


def test_松互动格式用已确定的答案(tmp_path: Path, monkeypatch) -> None:
    text = RECIPE.replace(
        'format: ext4\n    source: "@rootfs"\n    size: 8G',
        'format: "@filesystem"\n    source: "@rootfs"\n    size: 8G',
    ).replace(
        "rootfs:\n  base: userspace",
        "rootfs:\n  base: userspace\n  options:\n"
        "    - {key: filesystem, type: choice, choices: [ext4, f2fs]}",
    )
    layout, recipe = setup(tmp_path, text)
    fixed(monkeypatch, reflink=True)

    assert space.estimate(layout, recipe, STAGES).payload == 8 * GIB
    assert space.estimate(layout, recipe, STAGES, {"filesystem": "f2fs"}).payload == 8 * GIB


def test_空间不足时终止并列出分项(tmp_path: Path, monkeypatch) -> None:
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=False, available=1 * GIB)

    try:
        space.preflight(layout, recipe, STAGES, Ui(color="never"))
    except GlovesError as exc:
        text = str(exc)
    else:  # pragma: no cover - 空间足够时用例失败，提示落在断言里
        raise AssertionError("空间不足时应当终止")

    assert "磁盘空间不足" in text
    assert "payload" in text
    assert "gloves prune" in text


def test_空间足够时输出预计与可用(tmp_path: Path, monkeypatch, capsys) -> None:
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=True)

    space.preflight(layout, recipe, STAGES, Ui(color="never"))

    out = capsys.readouterr().out
    assert "磁盘" in out
    assert "GiB" in out


def test_编译缓存计入空间报告(tmp_path: Path, monkeypatch, capsys) -> None:
    """缓存在 workspace 里，开烤前能看到它占多少、上限多少。"""
    layout, recipe = setup(tmp_path)
    fixed(monkeypatch, reflink=True)
    (tmp_path / "cache/ccache").mkdir(parents=True)
    (tmp_path / "cache/ccache/ccache.conf").write_text("max_size = 2G\n", encoding="utf-8")
    write(tmp_path, "cache/ccache/object", 1 << 20)

    space.preflight(layout, recipe, STAGES, Ui(color="never"))
    out = capsys.readouterr().out
    assert "缓存: ccache" in out
    assert "2.0 GiB" in out


def test_开烤前终止时阶段目录未创建(tmp_path: Path, monkeypatch, capsys) -> None:
    require("git", "cp")
    setup(tmp_path)
    monkeypatch.setattr(space, "available_bytes", lambda directory: 0)

    code = main(["-r", str(tmp_path), "--color", "never", "bake", "testdev/mainline"])

    assert code == 1
    assert "磁盘空间不足" in capsys.readouterr().err
    assert not (tmp_path / "out/oven/testdev/mainline/prepare").exists()


def test_dry_run_报告空间并示警(tmp_path: Path, monkeypatch, capsys) -> None:
    require("git", "cp")
    setup(tmp_path)
    monkeypatch.setattr(space, "available_bytes", lambda directory: 0)

    code = main(["-r", str(tmp_path), "--color", "never", "bake", "testdev/mainline", "--dry-run"])

    captured = capsys.readouterr()
    assert code == 0
    assert "磁盘空间" in captured.out
    assert "磁盘空间不足" in captured.err


def test_reflink_探测不留残留文件(tmp_path: Path) -> None:
    require("cp")
    before = sorted(path.name for path in tmp_path.iterdir())

    space.supports_reflink(tmp_path)

    assert sorted(path.name for path in tmp_path.iterdir()) == before


def test_未创建的_out_按根目录所在文件系统计(tmp_path: Path) -> None:
    """``out/`` 尚未创建时探测落在根目录上，且不改动仓库目录。"""
    (tmp_path / "recipe").mkdir()
    before = sorted(path.name for path in tmp_path.iterdir())

    assert space.available_bytes(tmp_path / "out/oven") > 0

    assert sorted(path.name for path in tmp_path.iterdir()) == before
