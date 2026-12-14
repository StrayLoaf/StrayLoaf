# SPDX-License-Identifier: GPL-3.0-or-later
"""外部命令的结算：退出码、子树峰值内存、日志尾部与阶段记账。"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

from gloves import command, meter
from gloves.errors import GlovesError
from gloves.ui import Ui

MIB = 1 << 20


def test_取回输出与退出码() -> None:
    result = command.execute(["bash", "-c", "echo 出到标准输出; echo 出到标准错误 >&2"])
    assert result.ok
    assert result.stdout.strip() == "出到标准输出"
    assert result.stderr.strip() == "出到标准错误"


def test_非零退出交给调用方判定() -> None:
    result = command.execute(["bash", "-c", "echo 失败原因 >&2; exit 3"])
    assert result.code == 3
    assert "失败原因" in result.stderr


def test_峰值内存取整棵进程树() -> None:
    """``os.wait4`` 的 rusage 统计整棵子树：bash 里那个占用内存的解释器才是峰值所在。"""
    result = command.execute(
        ["bash", "-c", f"{sys.executable} -c 'a=bytearray(120<<20)'"], stdin_text=None
    )
    assert result.ok
    # 120 MiB 的字节串加上解释器自身，留一成余量
    assert result.rss_peak_bytes >= 100 * MIB
    # CPU 时间按秒记录，子树里运行过解释器便不会为零
    assert result.cpu_s > 0


def test_标准输入按文本接住() -> None:
    result = command.execute(["bash", "-c", "wc -c"], stdin_text="五个字节")
    assert result.stdout.split()[0] == str(len("五个字节".encode()))


def test_标准输出直接写进文件(tmp_path: Path) -> None:
    target = tmp_path / "ramdisk.cpio"
    result = command.run_to_file(["bash", "-c", "printf 'abc\\000def'"], target=target)
    assert result.ok
    assert target.read_bytes() == b"abc\x00def"


def test_capture_失败时带标准错误() -> None:
    with pytest.raises(GlovesError) as info:
        command.capture(["bash", "-c", "echo 找不到原料 >&2; exit 2"])
    assert "找不到原料" in str(info.value)
    assert "命令失败" in str(info.value)


def test_run_落日志并在失败时带尾部(tmp_path: Path) -> None:
    log = tmp_path / "log" / "unit.log"
    log.parent.mkdir()
    ui = Ui(color="never")
    with pytest.raises(GlovesError) as info:
        command.run(
            ["bash", "-c", "echo 编译中; echo 第一处错误 >&2; exit 4"],
            cwd=tmp_path,
            env=None,
            log_path=log,
            ui=ui,
            failure="编译失败: kernel",
        )
    assert f"日志 {log}" in str(info.value)
    assert "第一处错误" in str(info.value)
    assert "第一处错误" in log.read_text(encoding="utf-8")


def test_命令结算记在当前阶段(tmp_path: Path) -> None:
    gauge = meter.Meter()
    with meter.watching(gauge):
        command.run(
            ["bash", "-c", "echo 编译中"],
            cwd=tmp_path,
            env=None,
            log_path=tmp_path / "unit.log",
            ui=Ui(color="never"),
            failure="编译失败",
            label="kernel zImage",
        )
    # 阶段之外的命令不进任何度量，这里只核对阶段之内记录的一条
    command.execute(["true"])

    assert len(gauge.commands) == 1
    item = gauge.commands[0]
    assert item.label == "kernel zImage"
    assert item.code == 0
    assert str(tmp_path) in item.cwd or item.cwd.startswith(".")

    gauge.write_profile(tmp_path, stage="mix")
    lines = (tmp_path / "profile" / "commands.ndjson").read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    record = json.loads(lines[0])
    assert record["label"] == "kernel zImage"
    assert record["argv"] == ["bash", "-c", "echo 编译中"]
    assert record["rss_peak_bytes"] > 0
    assert record["at"] >= 0


def test_标签缺省取可执行文件名() -> None:
    gauge = meter.Meter()
    with meter.watching(gauge):
        command.capture([sys.executable, "-c", "print(1)"])
    assert gauge.commands[0].label == Path(sys.executable).name
