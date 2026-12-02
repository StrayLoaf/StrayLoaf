# SPDX-License-Identifier: GPL-3.0-or-later
"""外部命令：输出落日志，失败时把日志尾部带进异常提示。

编译日志可达数十 MB，子进程的输出直接接到日志文件，失败提示只读最后一段。
"""

from __future__ import annotations

import os
import subprocess
from collections.abc import Sequence
from pathlib import Path

from .errors import GlovesError
from .ui import Ui

# 失败提示附带的日志行数与读取上限
TAIL_LINES = 30
TAIL_BYTES = 64 << 10


def tail(path: Path, lines: int = TAIL_LINES) -> str:
    """日志末尾若干行，只读尾部一段。"""
    with path.open("rb") as handle:
        handle.seek(0, os.SEEK_END)
        handle.seek(max(handle.tell() - TAIL_BYTES, 0))
        data = handle.read().decode("utf-8", "replace")
    return "\n".join(data.splitlines()[-lines:])


def run(
    argv: Sequence[str],
    *,
    cwd: Path,
    env: dict[str, str] | None,
    log_path: Path,
    ui: Ui,
    failure: str,
) -> None:
    """在 ``cwd`` 下执行一条命令并追加到日志；非零退出时带上日志尾部抛出。"""
    ui.debug(" ".join(argv))
    with log_path.open("a", encoding="utf-8") as log:
        log.write(f"$ {' '.join(argv)}\n")
        log.flush()
        result = subprocess.run(argv, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT)
    if result.returncode != 0:
        raise GlovesError(f"{failure}（日志 {log_path}）\n{tail(log_path)}")


def capture(argv: Sequence[str], *, cwd: Path | None = None) -> str:
    result = subprocess.run(argv, cwd=cwd, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"命令失败: {' '.join(argv)}（{detail}）")
    return result.stdout
