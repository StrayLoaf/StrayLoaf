# SPDX-License-Identifier: GPL-3.0-or-later
"""taste：检查项校验、--check 收窄与期望判定。"""

from __future__ import annotations

from pathlib import Path

import pytest
from support import make_loaf, make_recipe

from gloves import taste as taste_mod
from gloves.cli import main
from gloves.layout import Layout
from gloves.recipe import load_recipe

RECIPE = "dby-w09/aosp16"

TASTE_BODY = """
taste:
  transport: adb
  checks:
    - {name: boot-complete, run: getprop sys.boot_completed, expect_contains: "1", timeout: 120}
    - {name: vendor, run: "mount | grep ' /vendor '", expect_contains: "/vendor"}
"""

# 同一检查项写成块映射，用于构造「两项期望」一类非法声明
BOOT_CHECK_BLOCK = """    - name: boot-complete
      run: getprop sys.boot_completed
      expect: '1'
      expect_nonempty: true
"""


def setup(root: Path, body: str = TASTE_BODY) -> Path:
    make_recipe(root, RECIPE, body)
    return make_loaf(root, RECIPE, {"fit": b"fit-data"})


def plan_for(root: Path, selected: list[str] | None = None) -> taste_mod.Plan:
    layout = Layout.discover(str(root))
    return taste_mod.build(load_recipe(layout, RECIPE), selected)


def taste(root: Path, *extra: str) -> int:
    return main(["-r", str(root), "--color", "never", "taste", "dby-w09-aosp16", *extra])


def test_adb_通道展开检查项(tmp_path: Path) -> None:
    setup(tmp_path)
    plan = plan_for(tmp_path)
    assert plan.transport == "adb"
    assert plan.tools == ("adb",)
    assert [check["name"] for check in plan.checks] == ["boot-complete", "vendor"]
    assert plan.checks[0]["timeout"] == 120
    # 未声明超时的检查用缺省值
    assert plan.checks[1]["timeout"] == taste_mod.DEFAULT_TIMEOUT


def test_ssh_通道用_ssh_工具(tmp_path: Path) -> None:
    setup(tmp_path, TASTE_BODY.replace("transport: adb", "transport: ssh-usb-ecm"))
    plan = plan_for(tmp_path)
    assert plan.transport == "ssh-usb-ecm"
    assert plan.tools == ("ssh",)


def test_未知通道时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, TASTE_BODY.replace("transport: adb", "transport: serial"))
    assert taste(tmp_path) == 1
    assert "taste.transport 未知" in capsys.readouterr().err


def test_缺少期望时终止(tmp_path: Path, capsys) -> None:
    setup(
        tmp_path,
        TASTE_BODY.replace(', expect_contains: "1", timeout: 120', ""),
    )
    assert taste(tmp_path) == 1
    assert "恰好声明一项期望" in capsys.readouterr().err


def test_两项期望时终止(tmp_path: Path, capsys) -> None:
    body = "\ntaste:\n  transport: adb\n  checks:\n" + BOOT_CHECK_BLOCK
    setup(tmp_path, body)
    assert taste(tmp_path) == 1
    assert "恰好声明一项期望" in capsys.readouterr().err


def test_检查项名重复时终止(tmp_path: Path, capsys) -> None:
    setup(
        tmp_path,
        TASTE_BODY + '    - {name: vendor, run: "true", expect_nonempty: true}\n',
    )
    assert taste(tmp_path) == 1
    assert "name 重复" in capsys.readouterr().err


def test_check_收窄清单(tmp_path: Path) -> None:
    setup(tmp_path)
    plan = plan_for(tmp_path, ["vendor"])
    assert [check["name"] for check in plan.checks] == ["vendor"]


def test_check_指向不存在的检查项时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path)
    assert taste(tmp_path, "--check", "audio") == 1
    assert "没有检查项 audio" in capsys.readouterr().err


def test_dry_run_打印检查清单(tmp_path: Path, capsys) -> None:
    setup(tmp_path)
    assert taste(tmp_path, "--dry-run") == 0
    out = capsys.readouterr().out
    assert "boot-complete" in out
    assert "getprop sys.boot_completed" in out


def test_期望判定() -> None:
    assert taste_mod.evaluate({"expect_contains": "running"}, "state: running\n") is None
    problem = taste_mod.evaluate({"expect_contains": "running"}, "state: degraded")
    assert problem is not None and "running" in problem

    assert taste_mod.evaluate({"expect": "0.4"}, " 0.4 \n") is None
    assert taste_mod.evaluate({"expect": "0.4"}, "0.5") is not None

    assert taste_mod.evaluate({"expect_nonempty": True}, "/dev/block/by-name/super\n") is None
    assert taste_mod.evaluate({"expect_nonempty": True}, " \n") == "输出为空"


def test_配方缺少_taste_段时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, "")
    assert taste(tmp_path) == 1
    assert "没有 taste 段" in capsys.readouterr().err


@pytest.mark.parametrize("key", ["expect", "expect_contains", "expect_nonempty"])
def test_三种期望各自可用(tmp_path: Path, key: str) -> None:
    value = "true" if key == "expect_nonempty" else "x"
    body = f"""
taste:
  transport: adb
  checks:
    - {{name: one, run: echo x, {key}: {value}}}
"""
    setup(tmp_path, body)
    assert [check["name"] for check in plan_for(tmp_path).checks] == ["one"]
