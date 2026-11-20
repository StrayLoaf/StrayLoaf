# SPDX-License-Identifier: GPL-3.0-or-later
"""进度显示与单位换算：终端下单行覆盖刷新，非终端按里程碑输出整行。"""

from __future__ import annotations

import sys
import time

from .ui import Ui

_UNITS = ("B", "KiB", "MiB", "GiB", "TiB")


def human_size(value: float) -> str:
    size = float(value)
    for unit in _UNITS:
        if size < 1024 or unit == _UNITS[-1]:
            return f"{size:.1f} {unit}" if unit != "B" else f"{int(size)} B"
        size /= 1024
    return f"{size:.1f} TiB"


def human_duration(seconds: float) -> str:
    total = int(max(seconds, 0))
    hours, rest = divmod(total, 3600)
    minutes, secs = divmod(rest, 60)
    if hours:
        return f"{hours:d}:{minutes:02d}:{secs:02d}"
    return f"{minutes:02d}:{secs:02d}"


class Progress:
    """一条进度的渲染器，全程只占一行，非终端下每跨过 10% 输出一行。"""

    def __init__(self, ui: Ui, label: str, total: int | None = None) -> None:
        self.ui = ui
        self.label = label
        self.total = total
        self._started = time.monotonic()
        self._last_render = 0.0
        self._milestone = -1
        self._interactive = not ui.quiet and sys.stdout.isatty()

    def update(
        self,
        done: int,
        total: int | None = None,
        rate: float | None = None,
        eta: float | None = None,
    ) -> None:
        if self.ui.quiet:
            return
        if total is not None:
            self.total = total
        if rate is None and done:
            elapsed = time.monotonic() - self._started
            rate = done / elapsed if elapsed > 0 else None
        if eta is None and self.total and rate:
            eta = max(self.total - done, 0) / rate

        line = self._line(done, rate, eta)
        if self._interactive:
            now = time.monotonic()
            # 限速刷新，每 0.1 秒至多一次
            if now - self._last_render < 0.1:
                return
            self._last_render = now
            sys.stdout.write("\r" + line + "\033[K")
            sys.stdout.flush()
            return

        milestone = self._milestone_of(done)
        if milestone > self._milestone:
            self._milestone = milestone
            print("    " + line, flush=True)

    def finish(self, note: str = "", done: int | None = None) -> None:
        if self.ui.quiet:
            return
        elapsed = human_duration(time.monotonic() - self._started)
        pieces = [self.label]
        if done is not None:
            pieces.append(human_size(done))
        elif self.total:
            pieces.append(human_size(self.total))
        if note:
            pieces.append(note)
        pieces.append(f"用时 {elapsed}")
        text = "  ".join(pieces)

        if self._interactive:
            sys.stdout.write("\r" + text + "\033[K\n")
            sys.stdout.flush()
        else:
            print("    " + text, flush=True)

    def _milestone_of(self, done: int) -> int:
        if not self.total:
            return int(time.monotonic() - self._started) // 5
        return int(done * 10 / max(self.total, 1))

    def _line(self, done: int, rate: float | None, eta: float | None) -> str:
        pieces = [self.label, human_size(done)]
        if self.total:
            percent = int(done * 100 / max(self.total, 1))
            pieces.append(f"/ {human_size(self.total)}")
            pieces.append(f"{percent:3d}%")
        if rate:
            pieces.append(f"{human_size(rate)}/s")
        if eta:
            pieces.append(human_duration(eta))
        return "  ".join(pieces)
