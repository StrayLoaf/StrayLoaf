# SPDX-License-Identifier: GPL-3.0-or-later
"""配方文本材料的内容指纹：注释与格式差异从摘要排除，有效内容改动改变摘要。"""

from __future__ import annotations

from pathlib import Path

from gloves.digest import sha256_file
from oven import material


def write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def test_kconfig_忽略注释与空行并保留未设置项(tmp_path: Path) -> None:
    first = write(tmp_path / "board.fragment", "# 第一段说明\nCONFIG_FOO=y\n\n# 尾注\n")
    second = write(tmp_path / "other.fragment", "\nCONFIG_FOO=y\n# 换成另一段说明\n")
    assert material.digest(first) == material.digest(second)

    disabled = write(tmp_path / "disabled.fragment", "# 注释\n# CONFIG_FOO is not set\n")
    assert material.digest(disabled, kind="kconfig") != material.digest(first)
    spaced = write(tmp_path / "spaced.fragment", "#   CONFIG_FOO   is not set\n")
    assert material.digest(spaced, kind="kconfig") == material.digest(disabled, kind="kconfig")


def test_设备树忽略两种注释并保留字符串内容(tmp_path: Path) -> None:
    first = write(
        tmp_path / "board.dts",
        '// 行注释\n#include "sm8250.dtsi"\n/ {\n  /* 块注释 */\n'
        '  model = /* 内联 */ "a // b";\n};\n',
    )
    second = write(
        tmp_path / "other.dts",
        '#include "sm8250.dtsi"\n/ {\n  model = "a // b";\n};\n',
    )
    assert material.digest(first) == material.digest(second)

    changed = write(
        tmp_path / "changed.dts",
        '#include "sm8250.dtsi"\n/ {\n  model = "a /* b";\n};\n',
    )
    assert material.digest(changed) != material.digest(first)


def test_配方卡忽略_YAML_注释(tmp_path: Path) -> None:
    first = write(tmp_path / "recipe.yaml", "device: demo\n# 说明\ninputs: {}\n")
    second = write(tmp_path / "other.yaml", "device: demo\ninputs: {}\n# 尾注\n")
    assert material.digest(first) == material.digest(second)

    changed = write(tmp_path / "changed.yaml", "device: other\ninputs: {}\n")
    assert material.digest(changed) != material.digest(first)


def test_逐行清单与命令行忽略注释和空行(tmp_path: Path) -> None:
    first = write(tmp_path / "modules.list", "# 清单\nqcom-scm\n# 分组\nqcom-pdc\n")
    second = write(tmp_path / "other.list", "qcom-scm\n    qcom-pdc   # 行尾注释\n\n")
    assert material.digest(first) == material.digest(second)

    changed = write(tmp_path / "changed.list", "qcom-scm\nqcom-ipcc\n")
    assert material.digest(changed) != material.digest(first)


def test_FIT_模板与头文件忽略注释(tmp_path: Path) -> None:
    its = write(
        tmp_path / "fit.its",
        '// 模板说明\n/dts-v1/;\n/ { description = "demo"; };\n',
    )
    compact = write(tmp_path / "other.its", '/dts-v1/;\n/ { description = "demo"; };\n')
    assert material.digest(its) == material.digest(compact)

    header = write(
        tmp_path / "board.h",
        "/* SPDX-License-Identifier: GPL-2.0-only */\n#define DEMO 1 // 说明\n",
    )
    header_other = write(tmp_path / "other.h", "#define DEMO 1\n")
    assert material.digest(header) == material.digest(header_other)


def test_未识别类型保持原始字节摘要(tmp_path: Path) -> None:
    first = write(tmp_path / "payload.bin", "bytes # 原样参与\n")
    second = write(tmp_path / "other.bin", "bytes # 改动之后参与\n")
    assert material.digest(first) == sha256_file(first)
    assert material.digest(second) == sha256_file(second)
    assert material.digest(first) != material.digest(second)


def test_bootconfig_归一化去掉注释与空行() -> None:
    text = "# 说明\na=1\n\n# 尾注\nverifiedbootstate=orange\n"
    assert material.normalize_lines(text) == "a=1\nverifiedbootstate=orange\n"
