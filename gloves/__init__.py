# SPDX-License-Identifier: GPL-3.0-or-later
"""StrayLoaf 的命令行界面。"""

from __future__ import annotations

from importlib.metadata import PackageNotFoundError, version

try:
    # 版本号只在 pyproject.toml 写一份，crumb 与工具快照都读这里
    __version__ = version("strayloaf")
except PackageNotFoundError:
    # 未经安装直接运行时读不到元数据，标记为源码运行
    __version__ = "0.0.0+source"
