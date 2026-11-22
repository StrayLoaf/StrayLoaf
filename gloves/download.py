# SPDX-License-Identifier: GPL-3.0-or-later
"""带进度的下载。

http(s) 且有 aria2c 时交给它多连接下载，其余情况经 urllib 分块读取。超时缺省 60 秒，
可由 ``STRAYLOAF_DOWNLOAD_TIMEOUT`` 覆盖。
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import urllib.error
import urllib.request
from pathlib import Path

from .errors import GlovesError
from .progress import Progress, human_size
from .ui import Ui

ARIA2 = "aria2c"
ARIA2_LINE = re.compile(r"SIZE:([\d.]+)([KMG]iB)/([\d.]+)([KMG]iB)\((\d+)%\)")
ARIA2_RATE = re.compile(r"DL:([\d.]+)([KMG]iB)")
ARIA2_ETA = re.compile(r"ETA:(\S+)")
_SCALE = {"KiB": 1 << 10, "MiB": 1 << 20, "GiB": 1 << 30}
DEFAULT_TIMEOUT = 60
TIMEOUT_ENV = "STRAYLOAF_DOWNLOAD_TIMEOUT"
# aria2 的 --timeout 与 --connect-timeout 数值上限为 600 秒
ARIA2_MAX_TIMEOUT = 600


def timeout() -> int:
    raw = os.environ.get(TIMEOUT_ENV, "").strip()
    if not raw:
        return DEFAULT_TIMEOUT
    try:
        value = int(raw)
    except ValueError:
        value = 0
    if value <= 0:
        raise GlovesError(f"{TIMEOUT_ENV} 须为正整数秒: {raw!r}")
    return value


def fetch(url: str, destination: Path, ui: Ui, label: str) -> int:
    destination.parent.mkdir(parents=True, exist_ok=True)
    limit = timeout()
    if url.startswith(("http://", "https://")) and shutil.which(ARIA2):
        return _aria2(url, destination, ui, label, limit)
    return _urllib(url, destination, ui, label, limit)


def _aria2(url: str, destination: Path, ui: Ui, label: str, limit: int) -> int:
    ui.debug(f"下载工具 {ARIA2}（多连接，超时 {limit} 秒）")
    argv = [
        ARIA2,
        "--quiet=true",
        f"--timeout={min(limit, ARIA2_MAX_TIMEOUT)}",
        f"--connect-timeout={min(limit, ARIA2_MAX_TIMEOUT)}",
        "--summary-interval=1",
        "--show-console-readout=false",
        "--console-log-level=notice",
        "--allow-overwrite=true",
        "--auto-file-renaming=false",
        "-x16",
        "-s16",
        "-k1M",
        "-d",
        str(destination.parent),
        "-o",
        destination.name,
        url,
    ]
    progress = Progress(ui, label)
    process = subprocess.Popen(
        argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1
    )
    tail: list[str] = []
    assert process.stdout is not None
    for line in process.stdout:
        tail.append(line.rstrip())
        del tail[:-8]
        match = ARIA2_LINE.search(line)
        if not match:
            continue
        done = float(match.group(1)) * _SCALE[match.group(2)]
        total = float(match.group(3)) * _SCALE[match.group(4)]
        rate_match = ARIA2_RATE.search(line)
        rate = float(rate_match.group(1)) * _SCALE[rate_match.group(2)] if rate_match else None
        eta_match = ARIA2_ETA.search(line)
        eta = _parse_eta(eta_match.group(1)) if eta_match else None
        progress.update(int(done), int(total), rate, eta)
    code = process.wait()
    if code != 0 or not destination.is_file():
        _discard(destination)
        raise GlovesError(
            f"下载失败（aria2c 退出码 {code}，超时 {min(limit, ARIA2_MAX_TIMEOUT)} 秒）: {url}\n"
            + "\n".join(tail[-4:])
        )
    size = destination.stat().st_size
    progress.finish(note="完成", done=size)
    return size


def _urllib(url: str, destination: Path, ui: Ui, label: str, limit: int) -> int:
    progress = Progress(ui, label)
    try:
        with urllib.request.urlopen(url, timeout=limit) as response:
            total = int(response.headers.get("Content-Length") or 0) or None
            if total:
                progress.update(0, total)
            done = 0
            with destination.open("wb") as handle:
                while True:
                    block = response.read(1 << 20)
                    if not block:
                        break
                    handle.write(block)
                    done += len(block)
                    progress.update(done, total)
    except urllib.error.URLError as exc:
        _discard(destination)
        # 握手或等响应头时的超时以 URLError 包装出现，reason 是 socket 的内建异常
        if isinstance(exc.reason, TimeoutError):
            raise GlovesError(_timeout_message(url, limit)) from exc
        raise GlovesError(f"下载失败: {url}: {exc.reason}") from exc
    except TimeoutError as exc:
        # 读已建立的连接时，超时以 socket 的内建异常出现
        _discard(destination)
        raise GlovesError(_timeout_message(url, limit)) from exc
    size = destination.stat().st_size
    # 长度对不上说明连接在传完之前断了；无哈希校验的下载会带着半截内容直至解包才失败
    if total is not None and size != total:
        _discard(destination)
        raise GlovesError(f"下载内容不完整: {url}: 收到 {size} / {total} 字节")
    progress.finish(note="完成", done=size)
    if size == 0:
        _discard(destination)
        raise GlovesError(f"下载内容为空: {url}（{human_size(size)}）")
    return size


def _timeout_message(url: str, limit: int) -> str:
    return f"下载超时（{limit} 秒内无进展）: {url}；用 {TIMEOUT_ENV} 调整等待时长"


def _discard(destination: Path) -> None:
    destination.unlink(missing_ok=True)


def _parse_eta(text: str) -> float | None:
    """aria2 的 ETA 形如 ``12s``、``3m20s``、``1h``。"""
    parts = re.findall(r"(\d+)([hms])", text)
    if not parts:
        return None
    scale = {"h": 3600, "m": 60, "s": 1}
    return float(sum(int(value) * scale[unit] for value, unit in parts))
