# SPDX-License-Identifier: GPL-3.0-or-later
"""super 切片：按 liblp 推算成员尺寸、交给 lpmake 拼镜像、容量上限拦截。"""

from __future__ import annotations

import json
import subprocess
from pathlib import Path

import pytest
from support import require

from gloves.cli import main

MIB = 1 << 20
SIGNED_BYTES = 65536
SIGNED_PARTITION = 262144

HEAD = """schema: 1
device: demo
system: gki
hardware:
  kernel_flavor: gki
  libc: bionic
  partitions: {{super: {capacity}}}
inputs:
  ingredient:
    kernel: {{version: android17-6.18, source: prebuilt}}
    system: {{version: gsi-test, source: prebuilt}}
slices:
  - name: system
    format: image
    source: "@ingredient:system/system.img"
  - name: vendor
    format: image
    source: "file:vendor.img"
"""

SUPER = """  - name: super
    format: super
{fields}
    members:
      - {{partition: system_a, group: main, source: "@slice:system"{system_extra}}}
      - {{partition: vendor_a, group: main, source: "@slice:vendor"{vendor_extra}}}
"""

DECLARED_SYSTEM = '{partition: system_a, group: main, source: "@slice:system", size: 8M}'


def write(root: Path, relative: str, content: bytes | str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def make_tree(
    root: Path,
    *,
    capacity: str = "32M",
    fields: str = "",
    system_extra: str = ", size: 8M",
    vendor_extra: str = ", size: 4M",
    signed: bool = False,
) -> None:
    write(root, "ingredient/kernel/android17-6.18/Image.lz4", b"KERNELBYTES")
    if signed:
        signed_path = write(
            root, "ingredient/system/gsi-test/system.img", bytes(range(256)) * (SIGNED_BYTES // 256)
        )
        subprocess.run(
            [
                "avbtool",
                "add_hash_footer",
                "--image",
                str(signed_path),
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
    else:
        write(root, "ingredient/system/gsi-test/system.img", b"SYSTEM" * 4096)
    write(root, "pantry/demo/vendor.img", b"VENDOR" * 4096)
    body = HEAD.format(capacity=capacity)
    body += SUPER.format(fields=fields, system_extra=system_extra, vendor_extra=vendor_extra)
    write(root, "recipe/demo/gki/recipe.yaml", body)


def bake(root: Path) -> int:
    require("cp", "git", "make", "lpmake", "lpdump", "avbtool", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def bake_crumb(root: Path) -> dict:
    path = root / "out/oven/demo/gki/bake/crumb.json"
    return json.loads(path.read_text(encoding="utf-8"))


def lpdump(payload: Path) -> str:
    return subprocess.run(
        ["lpdump", "--slot", "0", str(payload)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout


def test_成员尺寸已指定时按声明拼镜像(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    payload = loaf / "super" / "payload.img"
    # 8 MiB + 4 MiB 成员、128 KiB 元数据，向上舍入到 1 MiB
    assert payload.stat().st_size == 13 * MIB

    info = lpdump(payload)
    assert "Name: system_a" in info
    assert "Name: vendor_a" in info
    # 8 MiB 与 4 MiB 换成扇区：16384 与 8192
    assert "0 .. 16383 linear super" in info
    assert "0 .. 8191 linear super" in info
    # main 组的上限为成员合计，不加元数据
    assert "Maximum size: 12582912 bytes" in info


def test_成员声明可写时属性为_none(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, vendor_extra=", size: 4M, readonly: false")
    assert bake(tmp_path) == 0, capsys.readouterr().err

    info = lpdump(only_loaf(tmp_path) / "super" / "payload.img")
    assert "Attributes: none" in info
    assert "Attributes: readonly" in info
    members = bake_crumb(tmp_path)["super"]["members"]
    assert [member["readonly"] for member in members] == [True, False]


def test_未声明_super_尺寸时由成员推算(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    assert (loaf / "super" / "payload.img").stat().st_size == 13 * MIB

    crumb = bake_crumb(tmp_path)
    assert crumb["super"]["size"] == 13 * MIB
    assert crumb["super"]["metadata"] == 128 * 1024
    assert [member["partition"] for member in crumb["super"]["members"]] == [
        "system_a",
        "vendor_a",
    ]
    assert crumb["super"]["members"][0]["size"] == 8 * MIB


def test_超出设备容量时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, capacity="8M")
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "超出设备容量" in err
    assert not (tmp_path / "out/loaf").exists()


def test_成员_erase_footer_按去尾部后的尺寸推算(tmp_path: Path, capsys) -> None:
    make_tree(
        tmp_path,
        signed=True,
        fields="",
        system_extra=", size: 8M, erase_footer: true",
        vendor_extra=", size: 4M",
    )
    assert bake(tmp_path) == 0, capsys.readouterr().err

    staged = tmp_path / "out/oven/demo/gki/bake/super/system_a.img"
    assert staged.stat().st_size == SIGNED_BYTES
    # 来源镜像保持原样，crumb 里的 image_bytes 记录去 footer 后的尺寸
    assert (tmp_path / "ingredient/system/gsi-test/system.img").stat().st_size == (SIGNED_PARTITION)
    members = {m["partition"]: m for m in bake_crumb(tmp_path)["super"]["members"]}
    assert members["system_a"]["image_bytes"] == SIGNED_BYTES


def test_引用未产出的切片时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("@slice:vendor", "@slice:missing"),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert "引用的切片尚未产出" in capsys.readouterr().err


def test_槽位成员按后缀用对应的展开口(tmp_path: Path, capsys) -> None:
    """成员名带槽位时 ``@slice:system`` 解析到 ``system_a``。"""
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    text = path.read_text(encoding="utf-8").replace(
        "  - name: system\n    format: image",
        "  - name: system\n    format: image\n    slots: ab",
    )
    path.write_text(text, encoding="utf-8")
    assert bake(tmp_path) == 0, capsys.readouterr().err

    loaf = only_loaf(tmp_path)
    assert (loaf / "system_a" / "payload.img").is_file()
    assert (loaf / "system_b" / "payload.img").is_file()
    info = lpdump(loaf / "super" / "payload.img")
    assert "Name: system_a" in info


def test_缺_members_时开烤前终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    text = path.read_text(encoding="utf-8")
    path.write_text(text.split("    members:")[0], encoding="utf-8")
    assert bake(tmp_path) == 1
    assert "需要 members 列表" in capsys.readouterr().err


@pytest.mark.parametrize(
    ("member", "message"),
    [
        ('{group: main, source: "@slice:system", size: 8M}', "缺少 partition"),
        ("{partition: system_x, size: 8M}", "缺少 source"),
    ],
)
def test_成员字段缺失时终止(tmp_path: Path, capsys, member: str, message: str) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    text = path.read_text(encoding="utf-8")
    path.write_text(
        text.replace(
            DECLARED_SYSTEM,
            member,
        ),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert message in capsys.readouterr().err
