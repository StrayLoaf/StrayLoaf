# SPDX-License-Identifier: GPL-3.0-or-later
"""配方文本材料的内容指纹：按消费方式去掉注释与格式差异。

Kconfig 片段、设备树、FIT 模板、C 头文件、YAML 配方卡与逐行清单的内容参与构建，
注释与空行对其产出的字节无影响。脚本、补丁以及逐字节复制进镜像的文件直接按原始
字节计算，注释与空白同样属于产物内容。
"""

from __future__ import annotations

import re
from pathlib import Path

import yaml

from gloves.digest import sha256_bytes, sha256_file

KCONFIG_DISABLED = re.compile(r"^#\s*CONFIG_[A-Za-z0-9_]+\s+is\s+not\s+set$")
YAML_SUFFIXES = frozenset({".yaml", ".yml"})
KCONFIG_SUFFIXES = frozenset({".fragment", ".frag"})
CSTYLE_SUFFIXES = frozenset({".dts", ".dtsi", ".its", ".h", ".c"})


def kind_of(path: Path, kind: str | None = None) -> str | None:
    """按扩展名与固定文件名判定归一化方式；未识别的文件返回 ``None``。"""
    if kind is not None:
        return kind
    suffix = path.suffix.lower()
    name = path.name
    if suffix in YAML_SUFFIXES:
        return "yaml"
    if suffix in KCONFIG_SUFFIXES:
        return "kconfig"
    if suffix in CSTYLE_SUFFIXES:
        return "cstyle"
    if suffix == ".list" or name == "ramdisk-dirs.txt":
        return "lines"
    if name == "cmdline" or name.endswith("-cmdline"):
        return "lines"
    if name == "bootconfig" or name.startswith("bootconfig-"):
        return "lines"
    return None


def digest(path: Path, kind: str | None = None) -> str:
    """按文件类型计算内容摘要；未识别类型按原始字节计算。"""
    selected = kind_of(path, kind)
    if selected is None:
        return sha256_file(path)
    text = path.read_text(encoding="utf-8")
    return sha256_bytes(normalize(text, selected).encode("utf-8"))


def normalize(text: str, kind: str) -> str:
    """按消费方式归一化一份文本材料。"""
    if kind == "yaml":
        return _yaml(text)
    if kind == "kconfig":
        return _kconfig(text)
    if kind == "cstyle":
        return _cstyle(text)
    if kind == "lines":
        return normalize_lines(text)
    raise ValueError(f"未知的配方材料类型: {kind}")


def normalize_lines(text: str) -> str:
    """逐行去掉 ``#`` 注释与空行，行尾统一保留换行。"""
    lines = []
    for raw in text.splitlines():
        entry = raw.split("#", 1)[0].strip()
        if entry:
            lines.append(entry)
    return "".join(f"{line}\n" for line in lines)


def _yaml(text: str) -> str:
    data = yaml.safe_load(text)
    return yaml.safe_dump(data, sort_keys=True, allow_unicode=True)


def _kconfig(text: str) -> str:
    lines = []
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#"):
            if KCONFIG_DISABLED.match(line):
                lines.append(" ".join(line.split()))
                continue
            continue
        lines.append(line)
    return "".join(f"{line}\n" for line in lines)


def _cstyle(text: str) -> str:
    stripped = _strip_c_comments(text)
    lines: list[str] = []
    continued = False
    for raw in stripped.splitlines():
        line = _collapse_line(raw)
        if line:
            lines.append(line)
            continued = line.endswith("\\")
        elif continued:
            lines.append("")
            continued = False
    return "".join(f"{line}\n" for line in lines)


def _strip_c_comments(text: str) -> str:
    """去掉 ``//`` 与 ``/* */`` 注释，字符串与字符字面量内部的字符原样保留。"""
    out: list[str] = []
    index = 0
    size = len(text)
    quote = ""
    while index < size:
        char = text[index]
        if quote:
            out.append(char)
            if char == "\\" and index + 1 < size:
                out.append(text[index + 1])
                index += 2
                continue
            if char == quote:
                quote = ""
            index += 1
            continue
        if char in "\"'":
            quote = char
            out.append(char)
            index += 1
            continue
        if char == "/" and index + 1 < size:
            following = text[index + 1]
            if following == "/":
                index += 2
                while index < size and text[index] != "\n":
                    index += 1
                continue
            if following == "*":
                index += 2
                while index + 1 < size and not (text[index] == "*" and text[index + 1] == "/"):
                    if text[index] == "\n":
                        out.append("\n")
                    index += 1
                index += 2
                out.append(" ")
                continue
        out.append(char)
        index += 1
    return "".join(out)


def _collapse_line(line: str) -> str:
    """折叠字符串字面量之外的连续空白，保留反斜杠续行。"""
    out: list[str] = []
    quote = ""
    pending = False
    index = 0
    size = len(line)
    while index < size:
        char = line[index]
        if quote:
            out.append(char)
            if char == "\\" and index + 1 < size:
                out.append(line[index + 1])
                index += 2
                continue
            if char == quote:
                quote = ""
            index += 1
            continue
        if char in "\"'":
            if pending:
                out.append(" ")
                pending = False
            quote = char
            out.append(char)
            index += 1
            continue
        if char.isspace():
            pending = True
            index += 1
            continue
        if pending:
            out.append(" ")
            pending = False
        out.append(char)
        index += 1
    return "".join(out).strip()
