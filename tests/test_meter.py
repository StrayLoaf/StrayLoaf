# SPDX-License-Identifier: GPL-3.0-or-later
"""阶段度量：实占增量、子进程 CPU、进程树读写与汇总表的复用规则。"""

from __future__ import annotations

import json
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
    # 同一个进程的写入按逻辑字节当场记录，采样线程负责其余字段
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
    """meter.py 的内容影响不到 payload 的字节，调整度量实现因此不触发烘烤重做。"""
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


def test_时序与进程明细写进_profile(tmp_path: Path) -> None:
    watched = tmp_path / "stage"
    watched.mkdir()

    gauge = meter.Meter([watched])
    probe = "open('probe.bin','wb').write(b'\\0' * (4 << 20)); __import__('time').sleep(0.9)"
    subprocess.run([sys.executable, "-c", probe], cwd=watched, check=True)
    metrics = gauge.stop()
    reference = gauge.write_profile(watched, stage="mix")

    assert reference["dir"] == "profile"
    lines = [
        json.loads(line)
        for line in (watched / "profile" / "samples.ndjson")
        .read_text(encoding="utf-8")
        .splitlines()
    ]
    assert len(lines) >= 2
    # 时刻只往前走，采样数记在 metrics 里，与文件行数对得上
    assert lines[0]["t"] <= lines[-1]["t"]
    assert metrics["samples"] == len(lines)
    assert {"procs", "rss", "cpu", "rchar", "wchar"} <= set(lines[-1])
    # 每行是相对上一次采样的增量，子进程的写入落在各段之和里
    assert sum(line["wchar"] for line in lines) >= 4 * MIB

    summary = json.loads((watched / "profile" / "processes.json").read_text(encoding="utf-8"))
    assert summary["stage"] == "mix"
    assert summary["samples"] == len(lines)
    names = {row["name"] for row in summary["processes"]}
    # 按进程名归并，解释器的名字（python3 或 python）在表里
    assert any(name.startswith("python") for name in names)
    assert metrics["top"] == summary["processes"][: meter.TOP_PROCESSES]


def test_压力读数写进度量与采样(tmp_path: Path) -> None:
    gauge = meter.Meter()
    metrics = gauge.stop()
    gauge.write_profile(tmp_path, stage="mix")

    # 内核没有 CONFIG_PSI 时两项都为空，有则逐项给出秒数
    pressure = metrics["pressure"]
    assert all(value >= 0 for value in pressure.values())
    sample = json.loads(
        (tmp_path / "profile" / "samples.ndjson").read_text(encoding="utf-8").splitlines()[-1]
    )
    if pressure:
        assert any(key.startswith("wait_io") for key in sample)
        assert any(key.startswith("wait_memory") for key in sample)


def test_命令记录挂在当前阶段(tmp_path: Path) -> None:
    from gloves import command

    gauge = meter.Meter()
    with meter.watching(gauge):
        result = command.execute([sys.executable, "-c", "print('hi')"])
        assert result.stdout.strip() == "hi"

    assert len(gauge.commands) == 1
    item = gauge.commands[0]
    assert item.code == 0
    assert item.elapsed_s > 0
    assert item.cpu_s >= 0
    assert item.rss_peak_bytes > 0

    gauge.write_profile(tmp_path, stage="mix")
    lines = (tmp_path / "profile" / "commands.ndjson").read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    assert json.loads(lines[0])["argv"][0] == sys.executable


def test_汇总表列出前三名与等待(capsys) -> None:
    ui = Ui(color="never", verbose=True)
    meter.report(
        ui,
        [
            {
                "stage": "mix",
                "reused": False,
                "elapsed_s": 60.0,
                "metrics": {
                    "cpu_self_s": 1.0,
                    "cpu_children_s": 119.0,
                    "rss_peak_bytes": 3 * 1024 * MIB,
                    "rchar": MIB,
                    "wchar": MIB,
                    "out_bytes": MIB,
                    "pressure": {"io_some_s": 372.0},
                    "top": [{"name": "clang", "cpu_s": 4112.0, "wchar": MIB}],
                },
                "profile": {"dir": "profile", "samples": "profile/samples.ndjson"},
                "dir": "out/oven/testdev/mainline/mix",
            }
        ],
    )
    out = capsys.readouterr().out
    assert "CPU 前三 clang 1:08:32" in out
    assert "等待 IO" in out
    assert "内存 3.0 GiB" in out
    assert "明细 out/oven/testdev/mainline/mix/profile" in out
