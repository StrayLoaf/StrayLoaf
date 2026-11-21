# SPDX-License-Identifier: GPL-3.0-or-later
"""构建锁与设备锁。

锁文件由 flock 持有，进程退出即释放。加锁时写入持有者信息，仅供人读，判定只依赖 flock。
构建锁遇到占用先报出持有者再等待，设备锁直接终止。
"""

from __future__ import annotations

import fcntl
import os
import sys
from collections.abc import Iterator
from contextlib import AbstractContextManager, contextmanager
from datetime import datetime
from pathlib import Path

from .errors import LockError
from .layout import Layout
from .ui import Ui


@contextmanager
def _flock(
    path: Path,
    describe: str,
    blocked: str,
    *,
    wait: bool = False,
    ui: Ui | None = None,
) -> Iterator[None]:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.touch(exist_ok=True)
    # r+ 保留其他会话写入的内容：抢锁失败时需要读出展示
    handle = path.open("r+", encoding="utf-8")
    try:
        try:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as exc:
            # 锁文件可能由其他工具持有，读到的内容按记录描述
            observed = handle.read().strip()
            detail = f"锁文件记录 {observed}" if observed else blocked
            if not wait:
                raise LockError(f"{describe}被占用: {path}（{detail}）") from exc
            if ui is not None:
                ui.warn(f"{describe}被占用: {path}（{detail}），等待持有方释放")
            # 阻塞加锁，Ctrl-C 由 cli.main 统一转成退出码 130
            fcntl.flock(handle, fcntl.LOCK_EX)
        handle.seek(0)
        handle.truncate()
        handle.write(_holder(describe))
        handle.flush()
        yield
    finally:
        handle.close()


def _holder(describe: str) -> str:
    now = datetime.now().astimezone().strftime("%Y-%m-%d %H:%M %z")
    command = " ".join(sys.argv)
    return f"pid={os.getpid()} 起始={now} 命令={command} 锁={describe}\n"


def build_lock(layout: Layout, ui: Ui | None = None) -> AbstractContextManager[None]:
    return _flock(
        layout.oven / ".kbuild.lock",
        "构建锁",
        "其他会话正在烘烤",
        wait=True,
        ui=ui,
    )


def device_lock(layout: Layout) -> AbstractContextManager[None]:
    return _flock(layout.run / "system-hold.lock", "设备锁", "其他会话正在实机测试")
