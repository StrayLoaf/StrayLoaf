# SPDX-License-Identifier: GPL-3.0-or-later
"""印章：stamp 段、crumb 签名与 AVB 真签名。"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

ABILITY = ("git", "cp", "mke2fs", "e2fsdroid", "debugfs", "e2fsck", "avbtool", "openssl")

RECIPE = """schema: 1
device: demo
system: gki
hardware:
  kernel_flavor: gki
  libc: bionic
  partitions: {vendor: 32M}
inputs:
  ingredient:
    kernel: {version: k1, source: prebuilt}
slices:
  - name: vendor
    format: ext4
    source: vendor-tree
    size: 8M
    label: vendor
    mount: /vendor
    file_contexts: file_contexts
    avb: {partition: vendor}
  - name: vbmeta
    format: vbmeta
    chain: ["@slice:vendor"]
    flags: 2
"""

STAMP = """stamp:
  key_id: avb
  algorithm: SHA256_RSA2048
"""

CONTEXTS = """/vendor u:object_r:vendor_file:s0
/vendor(/.*)? u:object_r:vendor_file:s0
/vendor/etc(/.*)? u:object_r:vendor_configs_file:s0
"""


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_key(root: Path, key_id: str = "avb", mode: int = 0o600) -> Path:
    """造一套印章密钥：私钥与 avbtool 的 public key metadata 成对放进 pantry。"""
    stem = "avb" if key_id == "avb" else f"avb-{key_id}"
    keys = root / "pantry/demo/keys"
    keys.mkdir(parents=True, exist_ok=True)
    key = keys / f"{stem}.pem"
    subprocess.run(["openssl", "genrsa", "-out", str(key), "2048"], capture_output=True, check=True)
    os.chmod(key, mode)
    subprocess.run(
        [
            "avbtool",
            "extract_public_key",
            "--key",
            str(key),
            "--output",
            str(keys / f"{stem}_pkmd.bin"),
        ],
        capture_output=True,
        check=True,
    )
    return key


def make_tree(root: Path, *, stamp: str = STAMP, recipe: str = RECIPE) -> None:
    write(root, "ingredient/kernel/k1/Image", b"KERNELBYTES")
    write(root, "recipe/demo/gki/vendor-tree/etc/a.conf", "demo\n")
    write(root, "recipe/demo/gki/file_contexts", CONTEXTS)
    write(root, "recipe/demo/gki/recipe.yaml", recipe + "\n" + stamp)


def bake(root: Path) -> int:
    require(*ABILITY)
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def info(path: Path) -> str:
    result = subprocess.run(
        ["avbtool", "info_image", "--image", str(path)],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout


def test_ext4_附加_hashtree_footer_并按印章签名(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    make_key(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = only_loaf(tmp_path) / "vendor" / "payload.img"
    # 分区尺寸来自 hardware.partitions，镜像按它补齐并追加 hashtree
    assert payload.stat().st_size == 32 * 1024 * 1024
    text = info(payload)
    assert "Hashtree descriptor:" in text
    assert "Partition Name:        vendor" in text
    assert "Algorithm:                SHA256_RSA2048" in text

    crumb = json.loads((tmp_path / "out/oven/demo/gki/bake/crumb.json").read_text("utf-8"))
    record = next(item for item in crumb["payloads"] if item["slice"] == "vendor")
    assert record["avb"]["kind"] == "hashtree"
    assert record["avb"]["algorithm"] == "SHA256_RSA2048"


def test_vbmeta_与_footer_共用印章密钥(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    make_key(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    text = info(only_loaf(tmp_path) / "vbmeta" / "payload.img")
    assert "Algorithm:                SHA256_RSA2048" in text
    assert "Flags:                    2" in text
    assert "Hashtree descriptor:" in text


def test_私钥名按_key_id_定(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, stamp=STAMP.replace("avb", "demo"))
    make_key(tmp_path, key_id="demo")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    crumb = json.loads((only_loaf(tmp_path) / "crumb.json").read_text("utf-8"))
    assert crumb["stamp"]["key_id"] == "demo"
    assert crumb["stamp"]["key_path"] == "pantry/demo/keys/avb-demo.pem"


def test_crumb_签名可复现且能验签(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    make_key(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = json.loads((only_loaf(tmp_path) / "crumb.json").read_text("utf-8"))["stamp"]
    assert len(first["signature"]) == 512  # RSA-2048 的 SHA-256 签名，十六进制后 512 字符

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    second = json.loads((only_loaf(tmp_path) / "crumb.json").read_text("utf-8"))["stamp"]
    # built_at 不参与签名范围，同一组输入重做得到同一个签名
    assert second["signature"] == first["signature"]

    assert main(["-r", str(tmp_path), "--color", "never", "verify", "demo-gki"]) == 0


def test_篡改_crumb_后验签失败(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    make_key(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    path = only_loaf(tmp_path) / "crumb.json"
    crumb = json.loads(path.read_text("utf-8"))
    crumb["payloads"][0]["sha256"] = "0" * 64
    path.write_text(json.dumps(crumb), encoding="utf-8")

    assert main(["-r", str(tmp_path), "--color", "never", "verify", "demo-gki"]) == 1
    assert "印章验签失败" in capsys.readouterr().err


def test_私钥权限过宽时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    make_key(tmp_path, mode=0o644)
    assert bake(tmp_path) == 1
    assert "私钥权限过宽" in capsys.readouterr().err


def test_私钥缺失时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 1
    assert "印章私钥缺失" in capsys.readouterr().err


def test_hashtree_放不下时终止(tmp_path: Path, capsys) -> None:
    recipe = RECIPE.replace("partitions: {vendor: 32M}", "partitions: {vendor: 8M}")
    make_tree(tmp_path, recipe=recipe)
    make_key(tmp_path)
    assert bake(tmp_path) == 1
    assert "超过分区 vendor" in capsys.readouterr().err


def test_印章算法未知时提前终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, stamp=STAMP.replace("SHA256_RSA2048", "SHA1"))
    make_key(tmp_path)
    assert bake(tmp_path) == 1
    assert "stamp.algorithm" in capsys.readouterr().err
