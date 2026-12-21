# SPDX-License-Identifier: GPL-3.0-or-later
"""内核模块签名密钥：路径归属、权限检查与指纹记录。"""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from gloves import signing
from gloves.errors import RecipeError
from gloves.layout import Layout


def make_key(tmp_path: Path, mode: int = 0o700) -> Path:
    directory = tmp_path / "pantry/demo/keys/cowave-fall"
    directory.mkdir(parents=True, exist_ok=True)
    os.chmod(directory, mode)
    key = directory / "kernel-signing.pem"
    key.write_text("private key body\n", encoding="utf-8")
    os.chmod(key, 0o600)
    certificate = directory / "kernel-signing.x509"
    certificate.write_text("certificate body\n", encoding="utf-8")
    return key


def test_解析_pantry_密钥并记录摘要(tmp_path: Path) -> None:
    make_key(tmp_path)
    layout = Layout(tmp_path)
    resolved = signing.resolve(layout, "demo", "pantry:keys/cowave-fall/kernel-signing.pem")
    assert resolved.path == (tmp_path / "pantry/demo/keys/cowave-fall/kernel-signing.pem").resolve()
    assert len(resolved.key_sha256) == 64
    assert len(resolved.certificate_sha256) == 64
    summary = resolved.summary()
    assert summary["path"] == "pantry/demo/keys/cowave-fall/kernel-signing.pem"
    assert summary["certificate"] == "pantry/demo/keys/cowave-fall/kernel-signing.x509"
    assert summary["certificate_sha256"] == resolved.certificate_sha256


def test_私钥权限过宽时终止(tmp_path: Path) -> None:
    key = make_key(tmp_path)
    os.chmod(key, 0o640)
    with pytest.raises(RecipeError, match="权限过宽"):
        signing.resolve(Layout(tmp_path), "demo", "pantry:keys/cowave-fall/kernel-signing.pem")


def test_密钥目录权限过宽时终止(tmp_path: Path) -> None:
    make_key(tmp_path, mode=0o755)
    with pytest.raises(RecipeError, match="目录权限过宽"):
        signing.resolve(Layout(tmp_path), "demo", "pantry:keys/cowave-fall/kernel-signing.pem")


def test_密钥缺失或证书缺失时终止(tmp_path: Path) -> None:
    key = make_key(tmp_path)
    key.unlink()
    with pytest.raises(RecipeError, match="私钥缺失"):
        signing.resolve(Layout(tmp_path), "demo", "pantry:keys/cowave-fall/kernel-signing.pem")
    key.write_text("private key body\n", encoding="utf-8")
    os.chmod(key, 0o600)
    (key.parent / "kernel-signing.x509").unlink()
    with pytest.raises(RecipeError, match="证书缺失"):
        signing.resolve(Layout(tmp_path), "demo", "pantry:keys/cowave-fall/kernel-signing.pem")


def test_越出_pantry_的路径被拒绝(tmp_path: Path) -> None:
    with pytest.raises(RecipeError, match="pantry"):
        signing.check_declaration("../kernel.pem", "build.signing_key")
    escape = tmp_path / "pantry/demo/keys/escape.pem"
    escape.parent.mkdir(parents=True)
    target = tmp_path / "kernel.pem"
    target.write_text("x\n", encoding="utf-8")
    escape.symlink_to(target)
    with pytest.raises(RecipeError, match="越出"):
        signing.resolve(Layout(tmp_path), "demo", "pantry:keys/escape.pem")


def test_多处声明指向不同密钥时终止(tmp_path: Path) -> None:
    make_key(tmp_path)
    other = tmp_path / "pantry/demo/keys/cowave-fall/other.pem"
    other.write_text("other key\n", encoding="utf-8")
    os.chmod(other, 0o600)
    (other.parent / "other.x509").write_text("other cert\n", encoding="utf-8")
    declarations = [
        ("kernel", "pantry:keys/cowave-fall/kernel-signing.pem"),
        ("module", "pantry:keys/cowave-fall/other.pem"),
    ]
    with pytest.raises(RecipeError, match="不一致"):
        signing.resolve_recipe(Layout(tmp_path), "demo", declarations)
