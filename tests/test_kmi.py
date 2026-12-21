# SPDX-License-Identifier: GPL-3.0-or-later
"""KMI 符号核对：符号表解析、导出面比对与缺失时的提示。"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves.errors import GlovesError, RecipeError
from oven import kmi


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def test_符号表跳过段名与注释(tmp_path: Path) -> None:
    path = write(
        tmp_path,
        "base",
        "[abi_symbol_list]\n# 注释\n  module_layout\nfoo_bar\n",
    )
    assert kmi.read_list(path) == {"module_layout", "foo_bar"}


def test_导出面读_symvers_的符号列(tmp_path: Path) -> None:
    path = write(
        tmp_path,
        "Module.symvers",
        "0x11111111\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n"
        "0x22222222\tfoo_bar\tvmlinux\tEXPORT_SYMBOL_GPL\t\n",
    )
    assert kmi.read_exported(path) == {"module_layout", "foo_bar"}


def test_核对通过时返回统计(tmp_path: Path) -> None:
    write(tmp_path, "gki/aarch64/symbols/base", "[abi_symbol_list]\nmodule_layout\n")
    write(tmp_path, "Module.symvers", "0x1\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n")
    result = kmi.check(tmp_path, ["gki/aarch64/symbols/base"])
    assert result == {
        "lists": ["gki/aarch64/symbols/base"],
        "required": 1,
        "exported": 1,
        "missing": 0,
    }


def test_缺失符号时终止并列出名字(tmp_path: Path) -> None:
    write(tmp_path, "gki/aarch64/symbols/base", "[abi_symbol_list]\nmodule_layout\nkeep_me\n")
    write(tmp_path, "Module.symvers", "0x1\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n")
    with pytest.raises(GlovesError) as caught:
        kmi.check(tmp_path, ["gki/aarch64/symbols/base"])
    message = str(caught.value)
    assert "缺失 1 个" in message
    assert "keep_me" in message


def test_符号表缺失时指明路径(tmp_path: Path) -> None:
    with pytest.raises(RecipeError) as caught:
        kmi.check(tmp_path, ["gki/aarch64/symbols/base"])
    assert "gki/aarch64/symbols/base" in str(caught.value)


def test_kmi_exports_补充镜像外模块导出(tmp_path: Path) -> None:
    write(tmp_path, "gki-kmi/qcom", "[abi_symbol_list]\nmodule_layout\nextra_sym\n")
    write(tmp_path, "Module.symvers", "0x1\tmodule_layout\tvmlinux\tEXPORT_SYMBOL\t\n")
    write(tmp_path, "kmi.exports", "module_layout\nextra_sym\n")
    result = kmi.check(tmp_path, ["gki-kmi/qcom"])
    assert result["missing"] == 0
    assert result["exported"] == 2
