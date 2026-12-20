#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""modpost 包装脚本：从 modules.order 剔除官方 system_dlkm 已提供的模块。

混合构建按板级配置重编官方 system_dlkm 的模块时，同名本地产物与官方签名模块
导出同一批符号，modpost 会拒绝重复导出。收集阶段改用官方副本之后，本地同名
模块无须进入 modpost 与最终链接，wrapper 在调用 modpost 之前把这些条目从
modules.order 移除，最终链接与符号表因此只保留实际采用的模块。

环境变量：

    GKI_MODPOST_REAL        真实 modpost 可执行文件
    GKI_MODPOST_SKIP_FILE   官方模块名清单，每行一个省略 .ko 后缀的模块名
"""

from __future__ import annotations

import os
import sys
from pathlib import Path
from typing import Never


def fail(message: str) -> Never:
    sys.exit(f"modpost-filter: {message}")


def read_skip_names() -> set[str]:
    path_text = os.environ.get("GKI_MODPOST_SKIP_FILE")
    if not path_text:
        fail("缺少环境变量 GKI_MODPOST_SKIP_FILE")
    path = Path(path_text)
    if not path.is_file():
        fail(f"官方模块清单缺失: {path}")
    return {
        line.strip()
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    }


def filter_order_file(path: Path, skip: set[str]) -> None:
    if not path.is_file():
        fail(f"modules.order 缺失: {path}")
    lines = path.read_text(encoding="utf-8").splitlines()
    kept = [line for line in lines if Path(line.strip()).stem not in skip]
    path.write_text("".join(f"{line}\n" for line in kept), encoding="utf-8")


def main() -> None:
    real = os.environ.get("GKI_MODPOST_REAL")
    if not real:
        fail("缺少环境变量 GKI_MODPOST_REAL")
    if not Path(real).is_file():
        fail(f"真实 modpost 缺失: {real}")

    args = sys.argv[1:]
    skip = read_skip_names()
    index = 0
    while index < len(args):
        argument = args[index]
        if argument == "-T":
            if index + 1 >= len(args):
                fail("-T 缺少模块清单参数")
            filter_order_file(Path(args[index + 1]), skip)
            index += 2
            continue
        if argument.startswith("-T") and len(argument) > 2:
            filter_order_file(Path(argument[2:]), skip)
        index += 1

    os.execv(real, [real, *args])


if __name__ == "__main__":
    main()
