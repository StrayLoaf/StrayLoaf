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
    # 空 ko 无法让 depmod 推出依赖，夹具的 modules.dep 只声明无依赖的模块；
    # 依赖闭包的顺序由 test_闭包依赖排在前面 用合成索引单独核对
    write(tree, "modules.dep", "drivers/soc/qcom/qcom-pdc.ko:\n")

    out = tmp_path / "artifacts" / "modules"
    stats = modules.collect(tree, out, ["qcom-pdc"], Ui(color="never"))

    flat = out / "lib/modules/6.18.0-strayloaf"
    assert (flat / "qcom-pdc.ko").is_file()
    # 平铺后 modules.dep 由 depmod 按新布局重算，路径是扁平的名字
    index = (flat / "modules.dep").read_text(encoding="utf-8")
    assert "qcom-pdc.ko:" in index
    # modules.load 只列清单里的模块，依赖顺序交给 libmodprobe
    assert (flat / "modules.load").read_text(encoding="utf-8") == "qcom-pdc.ko\n"
    assert stats["release"] == "6.18.0-strayloaf"
    assert stats["modules"] == 1
    # 中间的索引目录用完即删
    assert not (out.parent / ".modules-index").exists()
