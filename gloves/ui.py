# SPDX-License-Identifier: GPL-3.0-or-later
"""输出格式：符号约定沿用 pacman 与 makepkg，颜色在非终端下自动关闭。"""

from __future__ import annotations

import sys

_CODES = {
    "step": "\033[1;34m",
    "task": "\033[1;32m",
    "warn": "\033[1;33m",
    "error": "\033[1;31m",
    "dim": "\033[2m",
    "reset": "\033[0m",
}


class Ui:
    def __init__(self, color: str = "auto", quiet: bool = False, verbose: bool = False) -> None:
        if color == "auto":
            color = "always" if sys.stdout.isatty() else "never"
        self._color = color == "always"
        self.quiet = quiet
        self.verbose = verbose

    def _paint(self, key: str, text: str) -> str:
        if not self._color:
            return text
        return f"{_CODES[key]}{text}{_CODES['reset']}"

    def step(self, message: str) -> None:
        if self.quiet:
            return
        print(f"{self._paint('step', '::')} {message}", flush=True)

    def task(self, message: str) -> None:
        if self.quiet:
            return
        print(f"{self._paint('task', '==>')} {message}", flush=True)

    def info(self, message: str) -> None:
        if self.quiet:
            return
        print(f"    {message}", flush=True)

    def plain(self, message: str = "") -> None:
        """原样输出一行，用于自我介绍一类自带排版的文本。"""
        if self.quiet:
            return
        print(message, flush=True)

    def debug(self, message: str) -> None:
        if self.verbose:
            print(f"    {self._paint('dim', message)}", flush=True)

    def warn(self, message: str) -> None:
        print(f"{self._paint('warn', 'warning:')} {message}", file=sys.stderr, flush=True)

    def error(self, message: str) -> None:
        print(f"{self._paint('error', 'error:')} {message}", file=sys.stderr, flush=True)
