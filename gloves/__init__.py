# SPDX-License-Identifier: GPL-3.0-or-later
"""StrayLoaf 的命令行界面。"""

from __future__ import annotations

from importlib.metadata import PackageNotFoundError, version

try:
    __version__ = version("strayloaf")
except PackageNotFoundError:
    __version__ = "0.0.0+source"
