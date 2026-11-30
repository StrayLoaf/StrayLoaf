# SPDX-License-Identifier: GPL-3.0-or-later
"""交互项解析与密码文件：选项类型、when 条件、非终端时的终止。"""

from __future__ import annotations

from pathlib import Path

import pytest

from gloves import prompt
from gloves.errors import GlovesError
from gloves.ui import Ui

UI = Ui(color="never", quiet=True)

OPTIONS = [
    {
        "key": "desktop",
        "type": "choice",
        "choices": ["none", "plasma"],
        "default": "none",
        "packages": {"plasma": ["plasma-meta"]},
    },
    {"key": "filesystem", "type": "choice", "choices": ["ext4", "f2fs"], "default": "ext4"},
    {"key": "create_user", "type": "confirm", "default": True},
    {"key": "user_name", "type": "text", "default": "stray", "when": "create_user"},
    {"key": "root_password", "type": "password", "account": "root"},
]


def resolve(overrides: dict[str, str] | None = None, saved: dict | None = None) -> dict:
    return prompt.resolve(OPTIONS, overrides=overrides or {}, saved=saved or {}, ui=UI)


def test_预置项覆盖默认值() -> None:
    answers = resolve({"desktop": "plasma", "filesystem": "f2fs", "create_user": "false"})
    assert answers == {"desktop": "plasma", "filesystem": "f2fs", "create_user": False}
    # create_user 为假时 user_name 不出现
    assert "user_name" not in answers


def test_上次答案沿用() -> None:
    answers = resolve(saved={"desktop": "plasma", "filesystem": "ext4", "create_user": False})
    assert answers["desktop"] == "plasma"
    assert answers["create_user"] is False


def test_未知键与非法数值() -> None:
    with pytest.raises(GlovesError, match="未知的 --answer"):
        resolve({"nope": "1"})
    with pytest.raises(GlovesError, match="数值须为"):
        resolve({"desktop": "kde"})
    with pytest.raises(GlovesError, match="需要布尔值"):
        resolve({"desktop": "none", "filesystem": "ext4", "create_user": "maybe"})


REQUIRED = [{"key": "hostname", "type": "text", "prompt": "主机名"}]


def test_非终端按默认值使用() -> None:
    answers = resolve()
    assert answers == {
        "desktop": "none",
        "filesystem": "ext4",
        "create_user": True,
        "user_name": "stray",
    }


def test_非终端缺少必填项时终止() -> None:
    with pytest.raises(GlovesError, match="stdin 不是终端"):
        prompt.resolve(REQUIRED, overrides={}, saved={}, ui=UI)


def test_密码文件只接受哈希(tmp_path: Path) -> None:
    good = tmp_path / "passwords"
    good.write_text(
        "# 说明\nroot:$y$j9T$9g1lZc.puZRK8eq64aRVh1$UCvorVTjtw2uHDgwkr8iwz4dpj1pvXa8tQFtStGh3A.\n",
        encoding="utf-8",
    )
    good.chmod(0o600)
    hashes = prompt.load_hashes(good, UI)
    assert hashes["root"].startswith("$y$")

    plain = tmp_path / "plain"
    plain.write_text("root:secret\n", encoding="utf-8")
    plain.chmod(0o600)
    with pytest.raises(GlovesError, match="明文密码不被接受"):
        prompt.load_hashes(plain, UI)

    open_file = tmp_path / "open"
    open_file.write_text(good.read_text(encoding="utf-8"), encoding="utf-8")
    open_file.chmod(0o666)
    with pytest.raises(GlovesError, match="可被他人写入"):
        prompt.load_hashes(open_file, UI)


def test_密码交互需要终端() -> None:
    option = {"key": "root_password", "type": "password", "account": "root"}
    with pytest.raises(GlovesError, match="需要交互输入"):
        prompt.resolve_password(option, UI)


def test_声明校验() -> None:
    with pytest.raises(GlovesError):
        prompt.validate([{"key": "x", "type": "choice", "choices": []}], "rootfs.options")
    with pytest.raises(GlovesError):
        prompt.validate(
            [{"key": "x", "type": "choice", "choices": ["a"], "default": "b"}], "rootfs.options"
        )
    with pytest.raises(GlovesError):
        prompt.validate(
            [{"key": "x", "type": "choice", "choices": ["a"], "packages": {"b": []}}],
            "rootfs.options",
        )
    prompt.validate(OPTIONS, "rootfs.options")
