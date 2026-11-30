# SPDX-License-Identifier: GPL-3.0-or-later
"""每机占位值：声明校验、数值解析与开烤前的拦截。"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.placeholders import apply, declared, resolve
from gloves.recipe import load_recipe
from gloves.ui import Ui

PLACEHOLDER = "[01 00 00 00 00 02]"
ADDRESS = "02 00 00 00 00 01"
DTS = "arch/arm64/boot/dts/demo.dts"

HEAD = f"""schema: 1
device: demo
system: mainline
hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  placeholders:
    - key: bd-address
      prompt: 蓝牙地址
      placeholder: "{PLACEHOLDER}"
      files:
        - {DTS}
  ingredient: {{}}
  pantry: []
"""


NO_PLACEHOLDER = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient: {}
  pantry: []
"""


def write_recipe(root: Path, *, head: str = HEAD) -> None:
    path = root / "recipe/demo/mainline/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(head + "slices:\n  - {name: fit, format: fit, its: fit.its}\n", "utf-8")


def load(root: Path):
    return load_recipe(Layout.discover(str(root)), "demo/mainline")


def test_未声明时不解析(tmp_path: Path) -> None:
    write_recipe(tmp_path, head=NO_PLACEHOLDER)
    assert declared(load(tmp_path)) == ()
    assert resolve(load(tmp_path), {}, Ui(color="never")) == {}


def test_声明缺文件时终止(tmp_path: Path) -> None:
    head = HEAD.replace(f"      files:\n        - {DTS}\n", "")
    write_recipe(tmp_path, head=head)
    with pytest.raises(RecipeError, match="files"):
        declared(load(tmp_path))


def test_非终端下缺值时终止(tmp_path: Path, monkeypatch) -> None:
    write_recipe(tmp_path)
    monkeypatch.setattr("sys.stdin.isatty", lambda: False)
    with pytest.raises(RecipeError, match="--answer bd-address"):
        resolve(load(tmp_path), {}, Ui(color="never"))


def test_交互式询问后使用(tmp_path: Path, monkeypatch, capsys) -> None:
    write_recipe(tmp_path)
    monkeypatch.setattr("sys.stdin.isatty", lambda: True)
    monkeypatch.setattr("builtins.input", lambda _prompt: ADDRESS)
    values = resolve(load(tmp_path), {}, Ui(color="never"))
    assert values == {"bd-address": ADDRESS}
    assert "仍是占位值" in capsys.readouterr().err


def test_数值仍是占位值时终止(tmp_path: Path) -> None:
    write_recipe(tmp_path)
    with pytest.raises(RecipeError, match="仍与占位值相同"):
        resolve(load(tmp_path), {"bd-address": PLACEHOLDER}, Ui(color="never"))


def test_替换写进源码树(tmp_path: Path) -> None:
    write_recipe(tmp_path)
    tree = tmp_path / "tree"
    target = tree / DTS
    target.parent.mkdir(parents=True)
    target.write_text(f"local-bd-address = {PLACEHOLDER};\n", encoding="utf-8")

    apply(tree, load(tmp_path), {"bd-address": ADDRESS}, Ui(color="never"))
    assert target.read_text(encoding="utf-8") == f"local-bd-address = {ADDRESS};\n"

    # 已替换过的文件再执行一次不改变内容
    apply(tree, load(tmp_path), {"bd-address": ADDRESS}, Ui(color="never"))
    assert target.read_text(encoding="utf-8") == f"local-bd-address = {ADDRESS};\n"


def test_落点文件缺失时终止(tmp_path: Path) -> None:
    write_recipe(tmp_path)
    with pytest.raises(RecipeError, match="文件缺失"):
        apply(tmp_path, load(tmp_path), {"bd-address": ADDRESS}, Ui(color="never"))


def test_dry_run_列出占位项与缺值状态(tmp_path: Path, capsys) -> None:
    write_recipe(tmp_path)
    argv = ["-r", str(tmp_path), "--color", "never", "bake", "demo/mainline", "--dry-run"]
    assert main(argv) == 0
    out = capsys.readouterr().out
    assert "每机占位值" in out
    assert "缺值" in out

    capsys.readouterr()
    assert main([*argv, "--answer", f"bd-address={ADDRESS}"]) == 0
    assert "已给出" in capsys.readouterr().out
