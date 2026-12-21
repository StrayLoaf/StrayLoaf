# SPDX-License-Identifier: GPL-3.0-or-later
"""板级模块：清单解析、依赖闭包、陈旧清理与扁平化。"""

from __future__ import annotations

from pathlib import Path

import pytest
from support import require

from gloves.errors import GlovesError
from gloves.ui import Ui
from oven import modules


def write(root: Path, relative: str, content: str = "") -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def test_清单解析跳过注释与空行(tmp_path: Path) -> None:
    path = write(
        tmp_path,
        "modules.list",
        "# 板级模块\nqcom-pdc\n\npinctrl-msm  # 引脚控制器\n",
    )
    assert modules.read_names(path) == ["qcom-pdc", "pinctrl-msm"]


def test_闭包依赖排在前面(tmp_path: Path) -> None:
    dep = write(
        tmp_path,
        "modules.dep",
        "drivers/soc/qcom/qcom-pdc.ko: drivers/soc/qcom/rpmhpd.ko\n"
        "drivers/clk/qcom/clk-rpmh.ko:\n"
        "drivers/soc/qcom/rpmhpd.ko: drivers/clk/qcom/clk-rpmh.ko\n",
    )
    ordered = modules.closure(dep, ["qcom-pdc"])
    assert ordered == [
        "drivers/clk/qcom/clk-rpmh.ko",
        "drivers/soc/qcom/rpmhpd.ko",
        "drivers/soc/qcom/qcom-pdc.ko",
    ]


def test_清单缺模块时终止(tmp_path: Path) -> None:
    dep = write(tmp_path, "modules.dep", "drivers/a.ko:\n")
    with pytest.raises(GlovesError) as caught:
        modules.closure(dep, ["drivers/a", "missing-module"])
    message = str(caught.value)
    assert "missing-module" in message
    assert "board.fragment" in message


def test_清理改回内建的陈旧模块(tmp_path: Path) -> None:
    tree = tmp_path / "build"
    write(tree, "include/config/kernel.release", "6.18.0\n")
    write(tree, "modules.builtin", "kernel/drivers/soc/qcom/cmd-db.ko\n")
    stale = write(tree, "drivers/soc/qcom/cmd-db.ko")
    kept = write(tree, "drivers/soc/qcom/qcom-pdc.ko")

    assert modules.prune_stale(tree, Ui(color="never")) == 1
    assert not stale.exists()
    assert kept.exists()


def test_平铺成安卓模块目录(tmp_path: Path) -> None:
    require("depmod")

    tree = tmp_path / "build"
    write(tree, "include/config/kernel.release", "6.18.0-strayloaf\n")
    write(tree, "modules.order", "drivers/clk/qcom/clk-rpmh.ko\ndrivers/soc/qcom/qcom-pdc.ko\n")
    write(tree, "modules.builtin", "")
    write(tree, "drivers/clk/qcom/clk-rpmh.ko")
    write(tree, "drivers/soc/qcom/qcom-pdc.ko")
    write(tree, "modules.dep", "drivers/soc/qcom/qcom-pdc.ko:\n")

    out = tmp_path / "artifacts" / "modules"
    stats = modules.collect(tree, out, ["qcom-pdc"], Ui(color="never"))

    flat = out / "lib/modules/6.18.0-strayloaf"
    assert (flat / "qcom-pdc.ko").is_file()
    index = (flat / "modules.dep").read_text(encoding="utf-8")
    assert "qcom-pdc.ko:" in index
    assert (flat / "modules.load").read_text(encoding="utf-8") == "qcom-pdc.ko\n"
    assert stats["release"] == "6.18.0-strayloaf"
    assert stats["modules"] == 1
    assert not (out.parent / ".modules-index").exists()


def test_从签名安装树收集模块(tmp_path: Path) -> None:
    require("depmod")

    install = tmp_path / "modules-install"
    modules_dir = install / "lib/modules/6.18.39-r4"
    write(modules_dir, "modules.order", "kernel/drivers/soc/qcom/qcom-pdc.ko\n")
    write(modules_dir, "modules.builtin", "kernel/drivers/soc/qcom/cmd-db.ko\n")
    write(modules_dir, "modules.builtin.modinfo", "")
    write(modules_dir, "kernel/drivers/soc/qcom/qcom-pdc.ko")
    stale = write(modules_dir, "kernel/drivers/soc/qcom/cmd-db.ko")
    write(modules_dir, "modules.dep", "kernel/drivers/soc/qcom/qcom-pdc.ko:\n")

    out = tmp_path / "artifacts" / "modules"
    stats = modules.collect(install, out, ["qcom-pdc"], Ui(color="never"))

    flat = out / "lib/modules/6.18.39-r4"
    assert (flat / "qcom-pdc.ko").is_file()
    assert (flat / "modules.load").read_text(encoding="utf-8") == "qcom-pdc.ko\n"
    assert stats == {"release": "6.18.39-r4", "modules": 1, "declared": 1, "pruned": 1}
    assert not stale.exists()
