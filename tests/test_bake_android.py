# SPDX-License-Identifier: GPL-3.0-or-later
"""android-boot 与 image 两种切片：头部字段、槽位展开、原样透传与去 footer。"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

SIGNED_BYTES = 65536
SIGNED_PARTITION = 262144

RECIPE = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel:
      version: android17-6.18
      source: prebuilt
    system:
      version: gsi-test
      source: prebuilt
slices:
  - name: boot
    format: android-boot
    slots: ab
    header_version: 4
    kernel: "@ingredient:kernel/Image.lz4"
    dtb: kernel.dtb
    cmdline: "console=ttyMSM0 androidboot.hardware=qcom"
    os_patch_level: "2026-05"
  - name: vendor_boot
    format: vendor_boot
    header_version: 4
    pagesize: "4096"
    vendor_cmdline: "console=ttyMSM0 androidboot.hardware=qcom"
    dtb: [kernel.dtb, second.dtb]
    vendor_bootconfig: [bootconfig, bootconfig-debug]
  - name: system
    format: image
    source: "@ingredient:system/system.img"
  - name: vendor
    format: image
    source: "file:vendor.img"
  - name: vendor_stripped
    format: image
    source: "file:signed.img"
    erase_footer: true
"""


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path) -> None:
    write(root, "ingredient/kernel/android17-6.18/Image.lz4", b"KERNELBYTES")
    write(root, "ingredient/system/gsi-test/system.img", b"SYSTEMBYTES")
    write(root, "recipe/demo/gki/kernel.dtb", b"DTBBYTES")
    write(root, "recipe/demo/gki/second.dtb", b"OVERLAYB")
    write(root, "recipe/demo/gki/bootconfig", "# 注释行忽略\na=1\n")
    write(root, "recipe/demo/gki/bootconfig-debug", "verifiedbootstate=orange\n")
    write(root, "recipe/demo/gki/recipe.yaml", RECIPE)
    write(root, "pantry/demo/vendor.img", b"VENDORBYTES")
    # 带 AVB footer 的镜像：先按分区尺寸补零附加 footer，再由切片声明 erase_footer 去掉
    signed = write(root, "pantry/demo/signed.img", bytes(range(256)) * (SIGNED_BYTES // 256))
    subprocess.run(
        [
            "avbtool",
            "add_hash_footer",
            "--image",
            str(signed),
            "--partition_size",
            str(SIGNED_PARTITION),
            "--partition_name",
            "system",
            "--algorithm",
            "NONE",
        ],
        check=True,
        capture_output=True,
    )


def bake(root: Path) -> int:
    require("cp", "git", "make", "mkbootimg", "avbtool", "unpack_bootimg", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def payloads(root: Path) -> dict[str, dict]:
    loaf = only_loaf(root)
    crumb = json.loads((loaf / "crumb.json").read_text(encoding="utf-8"))
    return {item["slice"]: item for item in crumb["payloads"]}


def test_槽位展开与头部字段(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    items = payloads(tmp_path)
    assert set(items) == {
        "boot_a",
        "boot_b",
        "vendor_boot",
        "system",
        "vendor",
        "vendor_stripped",
    }
    # 两槽的内容相同，只有名字不同
    assert items["boot_a"]["sha256"] == items["boot_b"]["sha256"]

    loaf = only_loaf(tmp_path)
    info = subprocess.run(
        [
            "unpack_bootimg",
            "--boot_img",
            str(loaf / "boot_a" / "payload.img"),
            # 显式指定 --out，输出落在用例目录内
            "--out",
            str(tmp_path / "unpacked"),
        ],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    assert "boot image header version: 4" in info
    assert "command line args: console=ttyMSM0 androidboot.hardware=qcom" in info
    assert "os patch level: 2026-05" in info


def test_image_原样透传两种定位(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    assert (loaf / "system" / "payload.img").read_bytes() == b"SYSTEMBYTES"
    assert (loaf / "vendor" / "payload.img").read_bytes() == b"VENDORBYTES"


def test_erase_footer_去掉尾部签名(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    payload = loaf / "vendor_stripped" / "payload.img"
    assert payload.stat().st_size == SIGNED_BYTES
    # 去 footer 之后不再是 AVB 镜像，info_image 应当拒绝
    refused = subprocess.run(
        ["avbtool", "info_image", "--image", str(payload)],
        capture_output=True,
        text=True,
        check=False,
    )
    assert refused.returncode != 0


def test_vendor_boot_的_dtb_串与_bootconfig(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    payload = loaf / "vendor_boot" / "payload.img"
    out = tmp_path / "unpacked"
    subprocess.run(
        ["unpack_bootimg", "--boot_img", str(payload), "--out", str(out)],
        capture_output=True,
        text=True,
        check=True,
    )
    # dtb 按声明顺序拼成一串，bootconfig 两个文件顺序拼接、注释原样保留
    assert (out / "dtb").read_bytes() == b"DTBBYTES" + b"OVERLAYB"
    bootconfig = (out / "bootconfig").read_text(encoding="utf-8")
    assert bootconfig.startswith("# 注释行忽略")
    assert "a=1" in bootconfig and "verifiedbootstate=orange" in bootconfig
    # 头部自身也读回来核对：版本与 vendor cmdline 落在 vendor_boot 段
    info = subprocess.run(
        [
            "unpack_bootimg",
            "--boot_img",
            str(payload),
            # 显式指定 --out，输出落在用例目录内
            "--out",
            str(tmp_path / "unpacked-head"),
        ],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    assert "vendor boot image header version: 4" in info
    assert "vendor command line args: console=ttyMSM0 androidboot.hardware=qcom" in info


def test_重复构建得到相同的_payload_哈希(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = {name: item["sha256"] for name, item in payloads(tmp_path).items()}

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    second = {name: item["sha256"] for name, item in payloads(tmp_path).items()}

    assert first == second
