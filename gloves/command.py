# SPDX-License-Identifier: GPL-3.0-or-later
"""外部命令：输出落日志，失败时把日志尾部带进异常提示，并交出一份性能结算。

编译日志可达数十 MB，子进程的输出直接接到日志文件，失败提示只读最后一段。

每条命令结算时读取一次 ``os.wait4`` 的 rusage：退出码、子树峰值常驻内存与 CPU 时间都是
准确值，不依赖采样间隔。``ru_maxrss`` 对应子树里最大的那一个进程（Linux 的
``RUSAGE_BOTH``），``make -j`` 的峰值因此落在编译器上而不在 make 自己身上。

``Popen.communicate`` 自己回收子进程，回收之后的 rusage 再也读取不到；需要回读输出的命令
因此改用临时文件存放 stdout 与 stderr，既避开管道缓冲区上限，也能留下 rusage。
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import time
from collections.abc import Sequence
from dataclasses import dataclass, replace
from pathlib import Path
from typing import IO, Any, BinaryIO, TextIO

from . import meter
from .errors import GlovesError
from .ui import Ui

TAIL_LINES = 30
TAIL_BYTES = 64 << 10


@dataclass(frozen=True)
class Result:
    """一条外部命令的结算：退出码、回读的输出、用时、CPU 时间与子树峰值内存。"""

    code: int
    stdout: str
    stderr: str
    elapsed_s: float
    cpu_s: float
    rss_peak_bytes: int

    @property
    def ok(self) -> bool:
        return self.code == 0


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
    label: str | None = None,
) -> None:
    """在 ``cwd`` 下执行一条命令并追加到日志；非零退出时带上日志尾部抛出。"""
    ui.debug(" ".join(argv))
    with log_path.open("a", encoding="utf-8") as log:
        log.write(f"$ {' '.join(argv)}\n")
        log.flush()
        started = time.monotonic()
        process = subprocess.Popen(argv, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT)
        result = _settle(process, started)
    _record(argv, cwd=cwd, label=label, result=result, started=started)
    if not result.ok:
        raise GlovesError(f"{failure}（日志 {log_path}）\n{tail(log_path)}")


def capture(
    argv: Sequence[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    stdin_text: str | None = None,
    label: str | None = None,
) -> str:
    """执行一条命令并取回标准输出；非零退出时把标准错误的尾部带进提示。"""
    result = execute(argv, cwd=cwd, env=env, stdin_text=stdin_text, label=label)
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"命令失败: {' '.join(argv)}（{detail}）")
    return result.stdout


def execute(
    argv: Sequence[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    stdin_text: str | None = None,
    label: str | None = None,
) -> Result:
    """执行一条命令并取回两个输出流与结算，退出码交给调用方判定。

    输出经临时文件存放：管道与 ``wait4`` 不能并用，而构建命令的输出轻易超过管道缓冲区
    （64 KiB），先读后等或先等后读都会挂起。
    """
    with (
        tempfile.TemporaryFile() as out,
        tempfile.TemporaryFile() as err,
        tempfile.TemporaryFile(mode="w+", encoding="utf-8") as stdin,
    ):
        source = _stdin(stdin, stdin_text)
        started = time.monotonic()
        process = subprocess.Popen(argv, cwd=cwd, env=env, stdin=source, stdout=out, stderr=err)
        settled = _settle(process, started)
        result = replace(settled, stdout=_read(out), stderr=_read(err))
    _record(argv, cwd=cwd, label=label, result=result, started=started)
    return result


def _settle(process: subprocess.Popen, started: float) -> Result:
    """等子进程结束并取回它的结算。

    ``os.wait4`` 的 rusage 按子树统计：峰值常驻内存对应子孙里最大的一个进程，CPU 时间含已
    被回收的孙进程。回收之后把退出码写回 Popen，免得它析构时再等一次。
    """
    _, status, usage = os.wait4(process.pid, 0)
    process.returncode = os.waitstatus_to_exitcode(status)
    return Result(
        code=process.returncode,
        stdout="",
        stderr="",
        elapsed_s=time.monotonic() - started,
        cpu_s=usage.ru_utime + usage.ru_stime,
        rss_peak_bytes=usage.ru_maxrss * 1024,
    )


def _read(handle: BinaryIO) -> str:
    handle.seek(0)
    return handle.read().decode("utf-8", "replace")


def run_to_file(
    argv: Sequence[str],
    *,
    target: Path,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    stdin_text: str | None = None,
    label: str | None = None,
) -> Result:
    """执行命令并把标准输出直接写进 ``target``，供 cpio、lz4 一类二进制流使用。

    退出码交给调用方判定：失败时目标文件可能只写了半截，调用方本来就要终止这个阶段。
    """
    with (
        tempfile.TemporaryFile() as err,
        tempfile.TemporaryFile(mode="w+", encoding="utf-8") as stdin,
    ):
        source = _stdin(stdin, stdin_text)
        started = time.monotonic()
        with target.open("wb") as out:
            process = subprocess.Popen(argv, cwd=cwd, env=env, stdin=source, stdout=out, stderr=err)
            settled = _settle(process, started)
        result = replace(settled, stderr=_read(err))
    _record(argv, cwd=cwd, label=label, result=result, started=started)
    return result


def _stdin(handle: TextIO, stdin_text: str | None) -> IO[Any] | int:
    """命令的标准输入：给出文本时经临时文件提供，缺省连接 /dev/null。"""
    if stdin_text is None:
        return subprocess.DEVNULL
    handle.write(stdin_text)
    handle.flush()
    handle.seek(0)
    return handle


def _record(
    argv: Sequence[str], *, cwd: Path | None, label: str | None, result: Result, started: float
) -> None:
    """把结算交给当前阶段的度量器；没有阶段在采集时由 ``meter.record`` 丢弃。"""
    meter.record(
        meter.Command(
            label=label or Path(argv[0]).name,
            argv=tuple(str(item) for item in argv),
            cwd=str(cwd or Path.cwd()),
            started=started,
            elapsed_s=result.elapsed_s,
            code=result.code,
            cpu_s=result.cpu_s,
            rss_peak_bytes=result.rss_peak_bytes,
        )
    )
