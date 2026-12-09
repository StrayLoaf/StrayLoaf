# SPDX-License-Identifier: GPL-3.0-or-later
"""阶段度量：实占增量、子进程 CPU、进程树读写与汇总表的复用口径。"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

from gloves import meter
from gloves.ui import Ui

MIB = 1 << 20


def test_实占增量只计本轮新写下的字节(tmp_path: Path) -> None:
    watched = tmp_path / "stage"
    watched.mkdir()
    (watched / "old.bin").write_bytes(b"\0" * (2 * MIB))

    gauge = meter.Meter([watched])
    (watched / "new.bin").write_bytes(b"\0" * (4 * MIB))
    metrics = gauge.stop()

    assert metrics["out_bytes"] >= 4 * MIB
    # 同一个进程的写入按逻辑字节记下，不必等采样线程
    assert metrics["wchar"] >= 4 * MIB
    assert metrics["cpu_self_s"] >= 0


def test_同一进程的第二个阶段不重复计数(tmp_path: Path) -> None:
    watched = tmp_path / "stage"
    watched.mkdir()

    first = meter.Meter([watched])
    (watched / "a.bin").write_bytes(b"\0" * (4 * MIB))
    assert first.stop()["wchar"] >= 4 * MIB

    second = meter.Meter([watched])
    metrics = second.stop()
    # 计数器在进程内累积，gloves 自己跨阶段存活，第二个阶段只算它自己那一段
    assert metrics["wchar"] < MIB
    assert metrics["out_bytes"] == 0


def test_子进程的_cpu_时间计入度量() -> None:
    gauge = meter.Meter()
    subprocess.run([sys.executable, "-c", "sum(range(5_000_000))"], check=True)
    metrics = gauge.stop()
    assert metrics["cpu_children_s"] > 0


def test_重复收尾返回同一份度量() -> None:
    gauge = meter.Meter()
    first = gauge.stop()
    assert gauge.stop() == first


def test_复用阶段不计入合计(capsys) -> None:
    ui = Ui(color="never", verbose=True)
    stages = [
        {"stage": "prepare", "reused": True, "elapsed_s": 12.0, "metrics": {"cpu_self_s": 1.0}},
        {
            "stage": "mix",
            "reused": False,
            "elapsed_s": 90.0,
            "metrics": {
                "cpu_self_s": 2.0,
                "cpu_children_s": 178.0,
                "rchar": 3 * MIB,
                "wchar": MIB,
                "out_bytes": MIB,
            },
        },
    ]
    meter.report(ui, stages)
    out = capsys.readouterr().out

    assert "复用" in out
    assert "01:30" in out
    assert "2.0 核" in out
    # 合计只含本轮执行过的阶段，复用阶段上一轮的用时不算进来
    assert "01:42" not in out


def test_未取到度量的阶段单独标注(capsys) -> None:
    ui = Ui(color="never", verbose=True)
    meter.report(ui, [{"stage": "mix", "reused": False, "elapsed_s": 1.0, "metrics": {}}])
    assert "无度量" in capsys.readouterr().out


def test_非调试模式不输出汇总(capsys) -> None:
    ui = Ui(color="never")
    meter.report(
        ui,
        [{"stage": "mix", "reused": False, "elapsed_s": 1.0, "metrics": {"cpu_self_s": 1.0}}],
    )
    assert capsys.readouterr().out == ""


def test_度量模块不进源码指纹() -> None:
    """调整度量口径不必让烘烤重做：meter.py 的内容影响不到 payload 的字节。"""
    from oven import crumb as crumb_mod

    assert "gloves/meter.py" in crumb_mod.SOURCE_EXCLUDES
    assert (crumb_mod.SOURCE_ROOT / "gloves/meter.py").is_file()


def test_实占为负时保留符号(tmp_path: Path) -> None:
    watched = tmp_path / "stage"
    watched.mkdir()
    (watched / "big.bin").write_bytes(b"\0" * (8 * MIB))

    gauge = meter.Meter([watched])
    (watched / "big.bin").unlink()
    metrics = gauge.stop()
    assert metrics["out_bytes"] < 0
