# SPDX-License-Identifier: GPL-3.0-or-later
"""SimpleInit 配置合并：设备侧取值优先，仓库新增键补齐。"""

from __future__ import annotations

import pytest

from gloves import simpleinit
from gloves.errors import GlovesError


def test_嵌套与点分键按完整路径识别() -> None:
    nested = (
        'boot {\n    default = "android"\n    configs {\n        android {\n'
        "            show = true\n        }\n    }\n}\n"
    )
    flat = 'boot.default = "serial-shell"\nboot.configs.android.mode = "linux"\n'
    assert simpleinit._parse(nested, "仓库") == {
        "boot.default": '"android"',
        "boot.configs.android.show": "true",
    }
    assert simpleinit._parse(flat, "设备") == {
        "boot.default": '"serial-shell"',
        "boot.configs.android.mode": '"linux"',
    }


def test_合并保留设备取值并追加缺失块() -> None:
    device = (
        "// 设备侧注释\n"
        "boot {\n"
        '    default = "serial-shell"\n'
        "}\n"
        "device_only {\n"
        "    keep = true\n"
        "}\n"
    )
    repo = (
        "boot {\n"
        '    default = "android"\n'
        "    configs {\n"
        "        android17 {\n"
        '            mode = "linux"\n'
        "            enabled = true\n"
        "        }\n"
        "    }\n"
        "}\n"
    )
    result = simpleinit.merge(
        device, repo, device_label="设备 /simpleinit.uefi.cfg", source_label="仓库配置"
    )
    assert result.added == (
        "boot.configs.android17.mode",
        "boot.configs.android17.enabled",
    )
    text = result.text
    assert 'default = "serial-shell"' in text
    assert "device_only {" in text
    assert "// 设备侧注释" in text
    assert 'boot.configs.android17.mode = "linux"' in text
    assert "boot.configs.android17.enabled = true" in text


def test_设备已含仓库键时原文返回() -> None:
    device = 'boot.default = "serial-shell"\nboot.configs.android17.mode = "old"\n'
    repo = (
        "boot {\n"
        '    default = "android"\n'
        "    configs {\n"
        "        android17 {\n"
        '            mode = "linux"\n'
        "        }\n"
        "    }\n"
        "}\n"
    )
    result = simpleinit.merge(
        device, repo, device_label="设备 /simpleinit.uefi.cfg", source_label="仓库配置"
    )
    assert result.added == ()
    assert result.text == device


def test_标量与块前缀冲突时终止() -> None:
    device = 'boot = "scalar"\n'
    repo = 'boot {\n    default = "android"\n}\n'
    with pytest.raises(GlovesError, match="标量与块冲突"):
        simpleinit.merge(device, repo, device_label="设备", source_label="仓库")


def test_块未闭合时终止() -> None:
    with pytest.raises(GlovesError, match="配置块未闭合"):
        simpleinit._parse("boot {\n    default = 1\n", "设备")


def test_保留设备文件换行符() -> None:
    device = 'boot {\r\n    default = "serial-shell"\r\n}\r\n'
    repo = (
        "boot {\r\n"
        "    configs {\r\n"
        "        android17 {\r\n"
        '            mode = "linux"\r\n'
        "        }\r\n"
        "    }\r\n"
        "}\r\n"
    )
    result = simpleinit.merge(device, repo, device_label="设备", source_label="仓库")
    assert '\r\nboot.configs.android17.mode = "linux"\r\n' in result.text
    assert "\n" not in result.text.replace("\r\n", "")
