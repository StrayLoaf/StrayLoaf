# SPDX-License-Identifier: GPL-3.0-or-later
"""每机占位值：配方里留给使用者的输入位。

同型号设备之间不一致的量（蓝牙地址、触摸校准、面板批次参数）在源码树里写成占位值，
配方在 ``inputs.placeholders`` 下声明键、占位值与落点文件。开烤前一次解析，占位值不进入
编译。
"""

from __future__ import annotations

import sys
from dataclasses import dataclass
from pathlib import Path

from .errors import RecipeError
from .recipe import Recipe
from .ui import Ui


@dataclass(frozen=True)
class Placeholder:
    key: str
    placeholder: str
    files: tuple[str, ...]
    prompt: str


def declared(recipe: Recipe) -> tuple[Placeholder, ...]:
    """校验并返回 ``inputs.placeholders``，未声明时为空。"""
    raw = (recipe.inputs or {}).get("placeholders") or []
    if not isinstance(raw, list):
        raise RecipeError("inputs.placeholders 须为列表")
    items: list[Placeholder] = []
    seen: set[str] = set()
    for index, entry in enumerate(raw):
        where = f"inputs.placeholders[{index}]"
        if not isinstance(entry, dict):
            raise RecipeError(f"{where} 须为映射")
        key = str(entry.get("key") or "").strip()
        placeholder = str(entry.get("placeholder") or "")
        files = entry.get("files")
        if not key:
            raise RecipeError(f"{where} 缺少 key")
        if key in seen:
            raise RecipeError(f"inputs.placeholders 的 key 重复: {key}")
        seen.add(key)
        if not placeholder:
            raise RecipeError(f"{where} 缺少 placeholder")
        if not isinstance(files, list) or not files:
            raise RecipeError(f"{where} 的 files 须为非空列表（相对源码树根）")
        items.append(
            Placeholder(
                key=key,
                placeholder=placeholder,
                files=tuple(str(item) for item in files),
                prompt=str(entry.get("prompt") or key),
            )
        )
    return tuple(items)


def resolve(recipe: Recipe, answers: dict[str, str], ui: Ui) -> dict[str, str]:
    """逐项解出实际值；缺值时询问，非终端下终止。"""
    values: dict[str, str] = {}
    for item in declared(recipe):
        provided = answers.get(item.key)
        value = str(provided).strip() if provided is not None else _ask(item, ui)
        if not value:
            raise RecipeError(f"占位值 {item.key} 的数值为空")
        if value == item.placeholder:
            raise RecipeError(f"占位值 {item.key} 的数值仍与占位值相同: {value}")
        values[item.key] = value
    return values


def apply(tree: Path, recipe: Recipe, values: dict[str, str], ui: Ui) -> int:
    """把值写进声明的文件，返回实际替换的文件数。"""
    replaced = 0
    for item in declared(recipe):
        value = values[item.key]
        for relative in item.files:
            path = tree / relative
            if not path.is_file():
                raise RecipeError(f"占位值 {item.key} 的文件缺失: {relative}（相对源码树根）")
            text = path.read_text(encoding="utf-8")
            if item.placeholder not in text:
                ui.debug(f"占位值 {item.key} 在 {relative} 里无出现，跳过")
                continue
            path.write_text(text.replace(item.placeholder, value), encoding="utf-8")
            replaced += 1
    return replaced


def _ask(item: Placeholder, ui: Ui) -> str:
    if not sys.stdin.isatty():
        raise RecipeError(
            f"{item.key} 仍是占位值 {item.placeholder}，用 --answer {item.key}=<值> 指定"
        )
    ui.warn(f"{item.key} 仍是占位值 {item.placeholder}：{item.prompt}")
    return input(f"{item.prompt}: ").strip()
