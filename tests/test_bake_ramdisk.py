# SPDX-License-Identifier: GPL-3.0-or-later
"""ramdisk 段与两片引导载荷：合成、可复现、cmdline 拼接与 FIT 的 incbin 布局。"""

from __future__ import annotations

import gzip
import json
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

RECIPE = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel:
      version: k1
      source: prebuilt
  pantry: []
ramdisk:
  init: init
  dirs: dirs.txt
  files:
    - {from: fstab, to: fstab.qcom, mode: "0640"}
  compress: gzip
  debug: {marker: force_debuggable, prop: adb.prop}
slices:
  - name: fit
    format: fit
    its: fit.its
    data:
      - {name: Image.gz, from: "@ingredient:kernel/Image", gzip: true}
      - {name: board.dtb, from: "@ingredient:kernel/dtb"}
      - {name: ramdisk.cpio.gz, from: "@ramdisk@"}
  - name: boot
    format: android-boot
    header_version: 4
    pagesize: "4096"
    kernel: "@ingredient:kernel/Image"
    ramdisk: "@ramdisk@"
    cmdline_files: [cmdline, extra-cmdline]
  - name: vendor_boot
    format: vendor_boot
    header_version: 4
    dtb: [board.dtb]
    ramdisk: "@ramdisk:lz4"
"""

ITS = """// 最小 FIT 模板：incbin 名与配方 data 段对应
/dts-v1/;
/ {
    description = "demo fit";
    images {
        kernel {
            description = "kernel";
            data = /incbin/("Image.gz");
            type = "kernel";
            arch = "arm64";
            os = "linux";
            compression = "gzip";
        };
        fdt {
            description = "dtb";
            data = /incbin/("board.dtb");
            type = "flat_dt";
            arch = "arm64";
            compression = "none";
        };
        ramdisk {
            description = "ramdisk";
            data = /incbin/("ramdisk.cpio.gz");
            type = "ramdisk";
            arch = "arm64";
            os = "linux";
            compression = "gzip";
        };
    };
    configurations {
        default = "conf";
        conf { kernel = "kernel"; fdt = "fdt"; ramdisk = "ramdisk"; };
    };
};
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
    write(root, "ingredient/kernel/k1/Image", b"KERNELBYTES" * 64)
    write(root, "ingredient/kernel/k1/dtb", b"DTBBYTES")
    recipe = root / "recipe/demo/gki"
    write(recipe, "recipe.yaml", RECIPE)
    write(recipe, "init", "#!/bin/sh\n")
    write(recipe, "dirs.txt", "# 首阶段挂载点\ndev\nproc\nsys\n")
    write(recipe, "fstab", "system /system ext4 ro wait,logical\n")
    write(recipe, "adb.prop", "ro.adb.secure=0\n")
    write(recipe, "cmdline", "# 注释行忽略\nconsole=ttyMSM0,115200n8\n")
    write(recipe, "extra-cmdline", "androidboot.hardware=demo\n")
    write(recipe, "fit.its", ITS)
    write(recipe, "board.dtb", b"DTBBYTES")


def bake(root: Path) -> int:
    require("cp", "git", "cpio", "gzip", "mkimage", "mkbootimg", "unpack_bootimg", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki", "--stage", "bake"])


def crumb(root: Path) -> dict:
    path = root / "out/oven/demo/gki/bake/crumb.json"
    return json.loads(path.read_text(encoding="utf-8"))


def cpio_entries(ramdisk: Path) -> list[str]:
    result = subprocess.run(
        ["sh", "-c", f"gzip -dc {ramdisk} | cpio -t --quiet"],
        capture_output=True,
        text=True,
        check=True,
    )
    return [line for line in result.stdout.splitlines() if line]


def test_ramdisk_合成与两片载荷(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    stage = tmp_path / "out/oven/demo/gki/bake"
    # init 与挂载点、逐项文件、调试项都在树里
    assert (stage / "ramdisk/init").stat().st_mode & 0o777 == 0o750
    for name in ("dev", "proc", "sys"):
        assert (stage / f"ramdisk/{name}").is_dir()
    assert (stage / "ramdisk/fstab.qcom").read_text(encoding="utf-8").startswith("system")
    assert (stage / "ramdisk/fstab.qcom").stat().st_mode & 0o777 == 0o640
    assert (stage / "ramdisk/force_debuggable").is_file()
    assert (stage / "ramdisk/adb_debug.prop").is_file()

    # 归档按名字排序，条目与树一致
    entries = cpio_entries(stage / "ramdisk.cpio.gz")
    assert entries == sorted(entries)
    assert {"init", "dev", "fstab.qcom", "force_debuggable"} <= set(entries)

    records = crumb(tmp_path)
    packed = records["ramdisk"]["packed"]
    # 缺省形态供 fit 与 boot，切片显式写的 lz4 形态另产一份
    assert [item["compress"] for item in packed] == ["gzip", "lz4"]
    assert all(item["bytes"] == (stage / item["path"]).stat().st_size for item in packed)
    assert {item["slice"] for item in records["payloads"]} == {"fit", "boot", "vendor_boot"}


def test_同一输入产出相同字节(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    first = crumb(tmp_path)["ramdisk"]["packed"][0]["sha256"]
    # 第二次运行不带 --resume，重做所有阶段；输入未变时归档字节相同
    assert bake(tmp_path) == 0, capsys.readouterr().err
    second = crumb(tmp_path)["ramdisk"]["packed"][0]["sha256"]
    assert first == second


def test_boot_的_cmdline_由多个文件拼成(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    payload = tmp_path / "out/oven/demo/gki/bake/payloads/boot/payload.img"
    result = subprocess.run(
        [
            "unpack_bootimg",
            "--boot_img",
            str(payload),
            # 显式指定 --out，输出落在用例目录内
            "--out",
            str(tmp_path / "unpacked"),
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "console=ttyMSM0,115200n8" in result.stdout
    assert "androidboot.hardware=demo" in result.stdout
    # 注释行不进入 cmdline
    assert "# 注释行忽略" not in result.stdout


def test_fit_把_incbin_部件摆到模板旁(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    work = tmp_path / "out/oven/demo/gki/bake/its/fit.d"
    assert {path.name for path in work.iterdir()} == {
        "fit.its",
        "Image.gz",
        "board.dtb",
        "ramdisk.cpio.gz",
    }
    # Image.gz 以固定时间戳压缩，解压后与内核产物一致
    assert (
        gzip.decompress((work / "Image.gz").read_bytes())
        == (tmp_path / "ingredient/kernel/k1/Image").read_bytes()
    )
    result = subprocess.run(
        ["mkimage", "-l", str(tmp_path / "out/oven/demo/gki/bake/payloads/fit/payload.itb")],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "ramdisk" in result.stdout


def test_同一棵树按两种形态打包(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    stage = tmp_path / "out/oven/demo/gki/bake"
    packed = {item["compress"]: item for item in crumb(tmp_path)["ramdisk"]["packed"]}
    # 两种形态包的是同一棵树：条目名单一次列出，逐项比对
    listed = {}
    for compress, decompress in (("gzip", "gzip -dc"), ("lz4", "lz4 -dc")):
        result = subprocess.run(
            ["sh", "-c", f"{decompress} {stage / packed[compress]['path']} | cpio -t --quiet"],
            capture_output=True,
            text=True,
            check=True,
        )
        listed[compress] = [line for line in result.stdout.splitlines() if line]
    assert listed["gzip"] == listed["lz4"] == sorted(listed["gzip"])

    # vendor_boot 的 vendor ramdisk 就是 lz4 那一份的字节
    out = tmp_path / "unpacked"
    subprocess.run(
        [
            "unpack_bootimg",
            "--boot_img",
            str(stage / "payloads/vendor_boot/payload.img"),
            "--out",
            str(out),
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    assert (out / "vendor_ramdisk00").read_bytes() == (stage / packed["lz4"]["path"]).read_bytes()
