# SPDX-License-Identifier: GPL-3.0-or-later
"""印章：``stamp`` 段的密钥解析、crumb 签名与验签。

密钥放在 ``pantry/<设备>/keys/``，缺省一套名为 ``avb.pem``。签名只覆盖 crumb 正文。
"""

from __future__ import annotations

import json
import stat
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path

from .digest import sha256_bytes
from .errors import GlovesError, RecipeError
from .layout import Layout
from .recipe import AVB_ALGORITHMS, Recipe

# crumb 里签名字段的名字；它不参与签名范围
SIGNATURE = "signature"
# 缺省密钥名，对应 pantry/<设备>/keys/avb.pem
DEFAULT_KEY_ID = "avb"
# 私钥允许的权限位：其余用户或组可读时终止
PRIVATE_MODE = 0o600


@dataclass(frozen=True)
class Stamp:
    """一套印章密钥与算法。

    ``pkmd`` 是 public key metadata，avbtool 把它的内容写进 vbmeta blob；缺失时
    bootloader 改用镜像自带的公钥。
    """

    key_id: str
    algorithm: str
    key_path: Path
    pkmd_path: Path | None

    def public_key_sha256(self) -> str:
        return sha256_bytes(_public_der(self.key_path))

    def summary(self, root: Path) -> dict:
        entry = {
            "algorithm": self.algorithm,
            "key_id": self.key_id,
            "key_path": self.key_path.relative_to(root).as_posix(),
            "public_key_sha256": self.public_key_sha256(),
        }
        return entry

    def sign(self, data: bytes) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            signature = Path(tmp) / "signature"
            result = subprocess.run(
                [
                    "openssl",
                    "dgst",
                    "-sha256",
                    "-sign",
                    str(self.key_path),
                    "-out",
                    str(signature),
                ],
                input=data,
                capture_output=True,
                check=False,
            )
            if result.returncode != 0:
                detail = (result.stderr or result.stdout).decode("utf-8", "replace").strip()
                raise GlovesError(f"印章签名失败: {self.key_path}: {detail}")
            return signature.read_bytes().hex()


def declared(layout: Layout, recipe: Recipe) -> Stamp | None:
    spec = recipe.data.get("stamp")
    if spec is None:
        return None
    if not isinstance(spec, dict):
        raise RecipeError("stamp 段须为映射")
    key_id = str(spec.get("key_id") or DEFAULT_KEY_ID)
    algorithm = str(spec.get("algorithm", ""))
    if algorithm not in AVB_ALGORITHMS or algorithm == "NONE":
        raise RecipeError(
            f"stamp.algorithm 须为签名算法（{'、'.join(a for a in AVB_ALGORITHMS if a != 'NONE')}）"
            f"，收到 {algorithm!r}"
        )

    stem = DEFAULT_KEY_ID if key_id == DEFAULT_KEY_ID else f"{DEFAULT_KEY_ID}-{key_id}"
    keys = layout.pantry_dir(recipe.device) / "keys"
    key_path = keys / f"{stem}.pem"
    if not key_path.is_file():
        raise RecipeError(f"印章私钥缺失: {key_path}")
    mode = stat.S_IMODE(key_path.stat().st_mode)
    if mode & ~PRIVATE_MODE:
        raise RecipeError(f"印章私钥权限过宽: {key_path} 为 {mode:04o}，改为 0600")
    pkmd_path = keys / f"{stem}_pkmd.bin"
    return Stamp(
        key_id=key_id,
        algorithm=algorithm,
        key_path=key_path,
        pkmd_path=pkmd_path if pkmd_path.is_file() else None,
    )


def canonical(crumb: dict) -> bytes:
    """签名范围：去掉 ``built_at`` 与签名本身，其余按键排序后紧凑编码。"""
    body = {key: value for key, value in crumb.items() if key != "built_at"}
    entry = body.get("stamp")
    if isinstance(entry, dict):
        body["stamp"] = {key: value for key, value in entry.items() if key != SIGNATURE}
    return json.dumps(body, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()


def seal(crumb: dict, stamp: Stamp, summary: dict) -> dict:
    crumb["stamp"] = dict(summary)
    crumb["stamp"][SIGNATURE] = stamp.sign(canonical(crumb))
    return crumb


def verify_crumb(crumb: dict, root: Path) -> list[str]:
    """核对一份 crumb 的印章，返回问题清单；crumb 未签名时返回空清单。

    公钥按 crumb 记录的 ``key_path`` 读取，同时复算指纹，密钥被换掉时记录与实件对不上。
    """
    entry = crumb.get("stamp")
    if not isinstance(entry, dict):
        return []
    signature = entry.get(SIGNATURE)
    if not signature:
        return []
    declared_path = str(entry.get("key_path", ""))
    key_path = Path(declared_path)
    pem = key_path if key_path.is_absolute() else root / key_path
    if not pem.is_file():
        return [f"印章密钥缺失，无法验签: {pem}"]
    der = _public_der(pem)
    recorded = str(entry.get("public_key_sha256", ""))
    issues = []
    if recorded and recorded != sha256_bytes(der):
        issues.append(f"印章公钥与 crumb 记录的指纹不符: {pem}")
    try:
        bytes.fromhex(str(signature))
    except ValueError:
        return issues + [f"印章签名字段不是十六进制: {signature!r}"]
    with tempfile.TemporaryDirectory() as tmp:
        der_path = Path(tmp) / "public.der"
        der_path.write_bytes(der)
        sig_path = Path(tmp) / "signature"
        sig_path.write_bytes(bytes.fromhex(str(signature)))
        data_path = Path(tmp) / "crumb.json"
        data_path.write_bytes(canonical(crumb))
        result = subprocess.run(
            [
                "openssl",
                "dgst",
                "-sha256",
                "-verify",
                str(der_path),
                "-keyform",
                "DER",
                "-signature",
                str(sig_path),
                str(data_path),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        issues.append(f"印章验签失败: {detail}")
    return issues


def _public_der(key_path: Path) -> bytes:
    """从私钥导出公钥的 DER（SubjectPublicKeyInfo），供指纹与验签共用。"""
    result = subprocess.run(
        ["openssl", "rsa", "-in", str(key_path), "-pubout", "-outform", "DER"],
        capture_output=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).decode("utf-8", "replace").strip()
        raise GlovesError(f"读取印章公钥失败: {key_path}: {detail}")
    return result.stdout


__all__ = [
    "AVB_ALGORITHMS",
    "DEFAULT_KEY_ID",
    "Stamp",
    "canonical",
    "declared",
    "seal",
    "verify_crumb",
]
