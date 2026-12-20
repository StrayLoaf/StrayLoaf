# SPDX-License-Identifier: GPL-3.0-or-later
"""内核模块签名密钥：声明校验、路径解析、权限检查与指纹计算。

配方只写 ``pantry:<相对路径>`` 引用；密钥与证书固定放在设备 pantry 目录内。
密钥正文与证书内容不进入日志或 crumb，记录只保留路径与内容摘要。
"""

from __future__ import annotations

import hashlib
from dataclasses import dataclass
from pathlib import Path, PurePosixPath

from .errors import RecipeError
from .layout import Layout

PREFIX = "pantry:"
PRIVATE_MODE = 0o600
DIRECTORY_MODE = 0o700


@dataclass(frozen=True)
class SigningKey:
    """一份已核对的模块签名密钥与配套公钥证书。"""

    declared: str
    device: str
    path: Path
    certificate: Path
    key_sha256: str
    certificate_sha256: str

    def summary(self) -> dict:
        relative = PurePosixPath(self.declared[len(PREFIX) :])
        return {
            "path": f"pantry/{self.device}/{relative}",
            "sha256": self.key_sha256,
            "certificate": f"pantry/{self.device}/{relative.with_suffix('.x509')}",
            "certificate_sha256": self.certificate_sha256,
        }

    def fingerprint(self) -> str:
        return self.certificate_sha256


def check_declaration(value: object, what: str) -> str:
    """静态校验 ``build.signing_key`` 的写法，只接受设备 pantry 目录内的相对路径。"""
    if not isinstance(value, str) or not value:
        raise RecipeError(f"{what} 须为非空字符串")
    if not value.startswith(PREFIX):
        raise RecipeError(f"{what} 须以 {PREFIX} 开头，指向设备 pantry 目录内的私钥: {value!r}")
    relative = value[len(PREFIX) :]
    path = PurePosixPath(relative)
    if not relative or path.is_absolute() or ".." in path.parts or "\\" in relative:
        raise RecipeError(f"{what} 的路径须位于设备 pantry 目录内: {value!r}")
    return value


def resolve(layout: Layout, device: str, declared: str) -> SigningKey:
    """解析密钥并核对归属、权限与配套证书。"""
    check_declaration(declared, "build.signing_key")
    relative = declared[len(PREFIX) :]
    base = layout.pantry_dir(device).resolve()
    candidate = (base / relative).resolve()
    if not candidate.is_relative_to(base):
        raise RecipeError(f"签名私钥越出设备 pantry 目录: {declared}")
    if not candidate.is_file():
        raise RecipeError(f"签名私钥缺失: {candidate}")
    mode = _mode(candidate)
    if mode & ~PRIVATE_MODE:
        raise RecipeError(f"签名私钥权限过宽: {candidate} 为 {mode:04o}，改为 0600")
    directory = candidate.parent
    directory_mode = _mode(directory)
    if directory_mode & ~DIRECTORY_MODE:
        raise RecipeError(f"签名私钥目录权限过宽: {directory} 为 {directory_mode:04o}，改为 0700")
    certificate = candidate.with_suffix(".x509")
    if not certificate.is_file():
        raise RecipeError(f"签名证书缺失: {certificate}")
    return SigningKey(
        declared=declared,
        device=device,
        path=candidate,
        certificate=certificate.resolve(),
        key_sha256=_sha256(candidate),
        certificate_sha256=_sha256(certificate.resolve()),
    )


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _mode(path: Path) -> int:
    return path.stat().st_mode & 0o777


def recipe_declarations(recipe_specs: dict) -> list[tuple[str, str]]:
    """从配方各原料的 build 段取出签名密钥声明，按角色索引。"""
    found: list[tuple[str, str]] = []
    for role, spec in recipe_specs.items():
        if not isinstance(spec, dict):
            continue
        build = spec.get("build")
        if not isinstance(build, dict):
            continue
        declared = build.get("signing_key")
        if declared is not None:
            found.append((str(role), check_declaration(declared, f"ingredient/{role} 的签名密钥")))
    return found


def resolve_recipe(
    layout: Layout, device: str, declarations: list[tuple[str, str]]
) -> SigningKey | None:
    """解析整份配方的签名密钥；多处声明须指向同一份密钥。"""
    resolved: list[SigningKey] = []
    for role, declared in declarations:
        key = resolve(layout, device, declared)
        if any(
            other.path != key.path or other.certificate_sha256 != key.certificate_sha256
            for other in resolved
        ):
            raise RecipeError(f"配方内多处签名密钥声明不一致: {role} 的 {declared}")
        resolved.append(key)
    return resolved[0] if resolved else None
