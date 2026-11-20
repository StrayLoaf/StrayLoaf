# SPDX-License-Identifier: GPL-3.0-or-later
"""配方声明的交互项：预选项与运行时询问。

非密码项的结果写入 ``out/oven/<recipe>/mix/answers.json``，参与阶段指纹；密码只在内存
停留。
"""

from __future__ import annotations

import getpass
import re
import sys
from pathlib import Path

from .errors import GlovesError, RecipeError
from .ui import Ui

TYPES = ("choice", "text", "confirm", "password")
# crypt(3) 输出的形态：$id$salt$hash，常见 id 有 y（yescrypt）、6（sha512crypt）
CRYPT = re.compile(r"^\$[a-z0-9]+\$[^:\s]+\$[^:\s]+$")
TRUE_WORDS = ("1", "true", "yes", "y", "on")
FALSE_WORDS = ("0", "false", "no", "n", "off")


def validate(options: object, where: str) -> list[dict]:
    if options is None:
        return []
    if not isinstance(options, list):
        raise RecipeError(f"{where} 须为列表")
    seen: set[str] = set()
    for index, option in enumerate(options):
        if not isinstance(option, dict):
            raise RecipeError(f"{where}[{index}] 须为映射")
        key = option.get("key")
        kind = option.get("type")
        if not isinstance(key, str) or not key:
            raise RecipeError(f"{where}[{index}] 缺少 key")
        if key in seen:
            raise RecipeError(f"{where} 中 key 重复: {key}")
        seen.add(key)
        if kind not in TYPES:
            raise RecipeError(f"{where}.{key} 的 type 未知: {kind!r}，可选 {', '.join(TYPES)}")
        if kind == "choice":
            choices = option.get("choices")
            if not isinstance(choices, list) or not choices:
                raise RecipeError(f"{where}.{key} 的 choice 类型需要非空 choices")
            default = option.get("default")
            if default is not None and default not in choices:
                raise RecipeError(f"{where}.{key} 的 default 不在 choices 内: {default!r}")
            packages = option.get("packages", {})
            if not isinstance(packages, dict):
                raise RecipeError(f"{where}.{key} 的 packages 须为映射")
            for choice in packages:
                if choice not in choices:
                    raise RecipeError(f"{where}.{key} 的 packages 含未声明的选项: {choice!r}")
    return options


def resolve(
    options: list[dict],
    *,
    overrides: dict[str, str],
    saved: dict,
    ui: Ui,
) -> dict:
    """按声明顺序解析非密码项；``when`` 只引用已解析的答案。"""
    answers: dict = {}
    known = {option["key"] for option in options}
    unknown = set(overrides) - known
    if unknown:
        raise GlovesError(f"未知的 --answer 键: {', '.join(sorted(unknown))}")

    for option in options:
        key = option["key"]
        kind = option["type"]
        if kind == "password" or not _active(option, answers):
            continue
        if key in overrides:
            value = _coerce(overrides[key], option)
        elif key in saved:
            value = _coerce(str(saved[key]), option)
        else:
            value = _ask(option)
        answers[key] = value
        ui.debug(f"{key} = {value!r}")
    return answers


def resolve_password(option: dict, ui: Ui) -> str:
    """交互读取密码，要求二次输入一致；空输入表示保持账号锁定。"""
    key = option.get("account", option["key"])
    if not sys.stdin.isatty():
        raise GlovesError(
            f"账号 {key} 的密码需要交互输入，但 stdin 不是终端；用 --passwords 提供哈希"
        )
    first = getpass.getpass(f"{option.get('prompt', key)}（留空表示锁定账号）: ")
    if not first:
        ui.warn(f"账号 {key} 将保持锁定")
        return ""
    again = getpass.getpass("再输入一次: ")
    if first != again:
        raise GlovesError(f"账号 {key} 两次输入不一致")
    return first


def load_hashes(path: Path, ui: Ui) -> dict[str, str]:
    """读取 ``账号:哈希`` 形式的密码文件，拒绝非 crypt 哈希的内容。"""
    if not path.is_file():
        raise GlovesError(f"密码文件缺失: {path}")
    mode = path.stat().st_mode & 0o777
    if mode & 0o022:
        raise GlovesError(f"密码文件可被他人写入，先修正权限: {path}（{mode:04o}）")
    if mode & 0o044:
        ui.warn(f"密码文件对组或其他用户可读: {path}（{mode:04o}）")

    hashes: dict[str, str] = {}
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        account, sep, digest = line.partition(":")
        if not sep or not account or not digest:
            raise GlovesError(f"{path}:{number} 须为 账号:哈希 形式")
        if not CRYPT.match(digest):
            raise GlovesError(
                f"{path}:{number} 不是 crypt 哈希，明文密码不被接受（可用 openssl passwd -6 生成）"
            )
        hashes[account] = digest
    return hashes


def _active(option: dict, answers: dict) -> bool:
    when = option.get("when")
    if when is None:
        return True
    keys = [when] if isinstance(when, str) else list(when)
    return all(bool(answers.get(key)) for key in keys)


def _coerce(raw: str, option: dict) -> str | bool:
    kind = option["type"]
    key = option["key"]
    text = raw.strip()
    if kind == "confirm":
        lowered = text.lower()
        if lowered in TRUE_WORDS:
            return True
        if lowered in FALSE_WORDS:
            return False
        raise GlovesError(f"--answer {key} 需要布尔值，收到 {raw!r}")
    if kind == "choice":
        if text not in option["choices"]:
            raise GlovesError(
                f"--answer {key} 数值须为 {', '.join(map(str, option['choices']))}，收到 {raw!r}"
            )
        return text
    return text


def _ask(option: dict) -> str | bool:
    """询问一项数值。

    非终端下用配方声明的默认值，没有默认值则终止。
    """
    kind = option["type"]
    if not sys.stdin.isatty():
        default = option.get("default")
        if default is not None:
            return _coerce(str(default), option)
        raise GlovesError(
            f"缺少 {option['key']} 的数值，且 stdin 不是终端；用 --answer {option['key']}=<值> 预置"
        )
    key = option["key"]
    label = option.get("prompt", key)
    if kind == "confirm":
        default = bool(option.get("default", True))
        suffix = "[Y/n]" if default else "[y/N]"
        raw = input(f"{label} {suffix} ").strip().lower()
        if not raw:
            return default
        if raw in TRUE_WORDS:
            return True
        if raw in FALSE_WORDS:
            return False
        raise GlovesError(f"{key}: 无法识别的回答 {raw!r}")
    if kind == "choice":
        choices = [str(choice) for choice in option["choices"]]
        default = str(option.get("default", choices[0]))
        listing = "、".join(f"{index + 1}) {choice}" for index, choice in enumerate(choices))
        raw = input(f"{label}（{listing}，默认 {default}）: ").strip()
        if not raw:
            return default
        if raw.isdigit() and 1 <= int(raw) <= len(choices):
            return choices[int(raw) - 1]
        if raw in choices:
            return raw
        raise GlovesError(f"{key}: 数值须为 {', '.join(choices)}，收到 {raw!r}")
    default = option.get("default")
    hint = f"（默认 {default}）" if default is not None else ""
    raw = input(f"{label}{hint}: ").strip()
    if not raw and default is not None:
        return str(default)
    if not raw:
        raise GlovesError(f"{key}: 输入为空")
    return raw
