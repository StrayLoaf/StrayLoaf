# SPDX-License-Identifier: GPL-3.0-or-later
"""异常层次：内部逻辑直接抛出，只在 cli.main 转换为退出码。"""

from __future__ import annotations


class GlovesError(Exception):
    exit_code = 1


class UsageError(GlovesError):
    # 与 shell 惯例一致
    exit_code = 2


class RecipeError(GlovesError):
    pass


class CrumbError(GlovesError):
    pass


class LockError(GlovesError):
    pass


class NotAvailable(GlovesError):
    exit_code = 3
