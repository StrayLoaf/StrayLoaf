# SPDX-License-Identifier: GPL-3.0-or-later
"""补丁层次统计：series 的标注缺失与发布档判定都要能报出来。"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "tools" / "host" / "patch-kinds.py"


def run(series: Path, *args: str) -> subprocess.CompletedProcess[str]:
    """按命令行方式运行脚本，返回完整输出。"""
    return subprocess.run(
        [sys.executable, str(SCRIPT), str(series), *args],
        capture_output=True,
        text=True,
        check=False,
    )


def make_series(path: Path, body: str, patches: list[str]) -> Path:
    """造一份 series 与它列出的补丁文件。"""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8")
    for name in patches:
        (path.parent / name).write_text("", encoding="utf-8")
    return path


def test_仓库里的序列全部通过校验() -> None:
    done = subprocess.run(
        [sys.executable, str(SCRIPT)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stderr
    assert "合计" in done.stdout


def test_缺少层次标注时终止(tmp_path: Path) -> None:
    series = make_series(
        tmp_path / "patches" / "series",
        "0001-demo.patch\n",
        ["0001-demo.patch"],
    )
    done = run(series)
    assert done.returncode == 1
    assert "缺少 kind 标注" in done.stderr
    assert "0001-demo.patch" in done.stderr


def test_层次取值未知时终止(tmp_path: Path) -> None:
    series = make_series(
        tmp_path / "patches" / "series",
        "0001-demo.patch    # kind: 板级\n",
        ["0001-demo.patch"],
    )
    done = run(series)
    assert done.returncode == 1
    assert "层次取值未知" in done.stderr


def test_未列入序列的补丁被报出(tmp_path: Path) -> None:
    series = make_series(
        tmp_path / "patches" / "series",
        "0001-demo.patch    # kind: dt\n",
        ["0001-demo.patch", "0002-extra.patch"],
    )
    done = run(series)
    assert done.returncode == 1
    assert "0002-extra.patch" in done.stderr


def test_多重层次在两边各计一次(tmp_path: Path) -> None:
    series = make_series(
        tmp_path / "patches" / "series",
        "0001-demo.patch    # kind: new-driver+driver-patch\n",
        ["0001-demo.patch"],
    )
    done = run(series)
    assert done.returncode == 0, done.stderr
    for kind in ("new-driver", "driver-patch"):
        assert kind in done.stdout
    assert "合计 1 条" in done.stdout


def test_发布档遇到诊断补丁时终止(tmp_path: Path) -> None:
    series = make_series(
        tmp_path / "patches" / "series",
        "0001-demo.patch    # kind: core+diag\n",
        ["0001-demo.patch"],
    )
    assert run(series).returncode == 0
    done = run(series, "--profile", "release")
    assert done.returncode == 1
    assert "发布档里仍保留诊断补丁" in done.stderr
