# SPDX-License-Identifier: GPL-3.0-or-later
"""bake 与 pack：FIT 打包、ext4 镜像、loaf 组装、归档与复用。"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import time
from pathlib import Path

import pytest
from support import require

from gloves import __version__
from gloves.cli import main
from gloves.errors import GlovesError
from gloves.layout import Layout
from gloves.loaf import compute_loaf_id, load_loaf, verify_loaf
from gloves.recipe import load_recipe
from gloves.ui import Ui
from oven import pack
from oven.bake import inputs as bake_inputs

MAKEFILE = "app: app.c\n\t$(CC) -O2 -o app app.c\n"
APP_C = '#include <stdio.h>\nint main(void){puts("baked");return 0;}\n'

ITS = """/dts-v1/;

/ {
\tdescription = "@device@ test fit";
\t#address-cells = <1>;

\timages {
\t\tkernel {
\t\t\tdata = /incbin/("@artifacts@/tool/app");
\t\t\ttype = "kernel";
\t\t\tarch = "arm64";
\t\t\tos = "linux";
\t\t\tcompression = "none";
\t\t\tload = <0x40080000>;
\t\t\tentry = <0x40080000>;
\t\t\thash-1 { algo = "sha256"; };
\t\t};
\t};

\tconfigurations {
\t\tdefault = "conf";
\t\tconf {
\t\t\tdescription = "demo";
\t\t\tkernel = "kernel";
\t\t};
\t};
};
"""

RECIPE = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    tool:
      version: "1.0"
      source: git
      ref: v1
      build:
        targets: [app]
        outputs:
          - {from: app, to: app}
  pantry: []
slices:
  - name: fit
    format: fit
    its: fit.its
  - name: rootfs
    format: ext4
    source: rootfs-tree
    size: 16M
    label: demo
"""


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path) -> Path:
    write(root, "ingredient/tool/1.0/Makefile", MAKEFILE)
    write(root, "ingredient/tool/1.0/app.c", APP_C)
    write(root, "recipe/demo/mainline/fit.its", ITS)
    write(root, "recipe/demo/mainline/rootfs-tree/hello.txt", "hello from rootfs\n")
    write(root, "recipe/demo/mainline/recipe.yaml", RECIPE)
    return root


def bake(root: Path, *extra: str) -> int:
    require("cp", "make", "cc", "mkimage", "mkfs.ext4", "debugfs", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/mainline", *extra])


def loaf_dir(root: Path) -> Path:
    loaves = sorted((root / "out" / "loaf").iterdir())
    directories = [p for p in loaves if p.is_dir()]
    assert len(directories) == 1
    return directories[0]


def test_卷标超长时提前终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/mainline/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("label: demo", "label: strayloaf-dby-w09"),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert "label" in capsys.readouterr().err


def test_全流程产出_loaf(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0

    loaf = loaf_dir(tmp_path)
    assert loaf.name.startswith("demo-mainline-")
    crumb = json.loads((loaf / "crumb.json").read_text(encoding="utf-8"))
    assert crumb["recipe"] == "demo/mainline"
    assert crumb["device"] == "demo"
    assert crumb["system"] == "mainline"

    fit_payload = loaf / "fit/payload.itb"
    assert fit_payload.is_file()
    listing = subprocess.run(
        ["mkimage", "-l", str(fit_payload)], capture_output=True, text=True, check=True
    )
    assert "test fit" in listing.stdout

    ext4_payload = loaf / "rootfs/payload.img"
    assert ext4_payload.is_file()
    content = subprocess.run(
        ["debugfs", "-R", "cat /hello.txt", str(ext4_payload)],
        capture_output=True,
        text=True,
        check=True,
    )
    assert content.stdout == "hello from rootfs\n"

    digests = {item["slice"]: item["sha256"] for item in crumb["payloads"]}
    assert crumb["loaf_id"] == compute_loaf_id(digests)
    assert loaf.name == f"demo-mainline-{crumb['loaf_id']}"
    assert crumb["stamp"] == {"algorithm": "none"}
    assert crumb["inputs"]["ingredient"][0]["id"] == "tool"
    assert crumb["inputs"]["ingredient"][0]["version"] == "1.0"
    assert crumb["inputs"]["ingredient"][0]["source"] == "git"
    assert crumb["inputs"]["ingredient"][0]["ref"] == "v1"

    slice_crumb = json.loads((loaf / "fit/crumb.json").read_text(encoding="utf-8"))
    assert slice_crumb["loaf_id"] == crumb["loaf_id"]
    assert slice_crumb["recipe"] == "demo/mainline"
    assert slice_crumb["payload"]["sha256"] == digests["fit"]

    assert (loaf / ".build-number").read_text(encoding="utf-8").strip() == "1"
    archive = loaf.parent / f"{loaf.name}.tar.zst"
    assert archive.read_bytes()[:4] == b"\x28\xb5\x2f\xfd"
    assert "pack: 完成" in capsys.readouterr().out

    unpacked = tmp_path / "unpacked"
    unpacked.mkdir()
    subprocess.run(["tar", "--zstd", "-xf", str(archive), "-C", str(unpacked)], check=True)
    image = unpacked / loaf.name / "rootfs/payload.img"
    assert image.stat().st_blocks * 512 < image.stat().st_size


def test_crumb_记录_tarball_来源(tmp_path: Path) -> None:
    """tarball 原料把 url 与 sha256 写进 crumb，拿到 loaf 即可追溯源码来源。"""
    make_tree(tmp_path)
    # 全为数字的 sha256 会被 YAML 当成整数，故用一个带字母的真实哈希
    digest = hashlib.sha256(b"tool-1.0").hexdigest()
    text = (tmp_path / "recipe/demo/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace(
        "      source: git\n      ref: v1\n",
        f"      source: tarball\n      url: https://example.invalid/tool-1.0.tar.gz\n"
        f"      sha256: {digest}\n",
    )
    write(tmp_path, "recipe/demo/mainline/recipe.yaml", text)

    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    sources = pack._sources(layout, recipe)
    entry = sources["ingredient"][0]
    assert entry["source"] == "tarball"
    assert entry["url"] == "https://example.invalid/tool-1.0.tar.gz"
    assert entry["sha256"] == digest
    assert "ref" not in entry
    assert sources["oven"]["version"] == __version__


def test_归档对同一目录可复现(tmp_path: Path) -> None:
    """时间戳不进入归档字节：同一份 loaf 目录重复归档得到相同内容。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    loaf = loaf_dir(tmp_path)

    first = tmp_path / "first.tar.zst"
    pack._archive(loaf, first)
    for path in [loaf, *loaf.rglob("*")]:
        os.utime(path, (1_600_000_000, 1_600_000_000))
    second = tmp_path / "second.tar.zst"
    pack._archive(loaf, second)

    assert first.read_bytes() == second.read_bytes()


def test_同一份输入重做_bake_得到相同_loaf_id(tmp_path: Path) -> None:
    """可复现的关键承诺：输入未变时，重做一遍产出的 payload 哈希与 loaf_id 保持一致。

    删除 bake 阶段与成品目录，保留 prepare 与 mix 的输出，让 bake 真正重新打包一次。
    FIT 的 timestamp 与文件系统的 UUID、hash_seed、superblock 时间都参与比对。
    """
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    first = loaf_dir(tmp_path)
    first_crumb = json.loads((first / "crumb.json").read_text(encoding="utf-8"))

    shutil.rmtree(tmp_path / "out/oven/demo/mainline/bake")
    shutil.rmtree(first)

    # mkimage 的 timestamp 精度到秒：隔开一秒，未固定的时间才会体现到字节上
    time.sleep(1.05)
    assert bake(tmp_path, "--resume") == 0
    second = loaf_dir(tmp_path)
    second_crumb = json.loads((second / "crumb.json").read_text(encoding="utf-8"))

    assert second.name == first.name
    assert second_crumb["loaf_id"] == first_crumb["loaf_id"]
    assert second_crumb["payloads"] == first_crumb["payloads"]


def test_verify_校验成品(tmp_path: Path) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    loaf = loaf_dir(tmp_path)
    code = main(["-r", str(tmp_path), "--color", "never", "verify", loaf.name])
    assert code == 0


def test_crumb_记录标称与实占字节(tmp_path: Path) -> None:
    """标称尺寸无法反映磁盘实占：每片同时记录 bytes 与 allocated。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    loaf = loaf_dir(tmp_path)

    top = json.loads((loaf / "crumb.json").read_text(encoding="utf-8"))
    for entry in top["payloads"]:
        assert entry["bytes"] > 0
        assert entry["allocated"] > 0
        slice_crumb = json.loads((loaf / entry["slice"] / "crumb.json").read_text(encoding="utf-8"))
        assert slice_crumb["payload"]["allocated"] == entry["allocated"]
        assert slice_crumb["payload"]["bytes"] == entry["bytes"]


def test_二次运行复用_pack(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    capsys.readouterr()
    assert bake(tmp_path, "--resume") == 0
    out = capsys.readouterr().out
    assert "pack: 输入与工具链未变化，复用" in out
    assert loaf_dir(tmp_path).name.startswith("demo-mainline-")
    assert (loaf_dir(tmp_path) / ".build-number").read_text(encoding="utf-8").strip() == "1"


def test_f2fs_切片(tmp_path: Path) -> None:
    require("mkfs.f2fs", "fsck.f2fs")
    make_tree(tmp_path)
    text = (tmp_path / "recipe/demo/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace("format: ext4", "format: f2fs").replace("size: 16M", "size: 64M")
    write(tmp_path, "recipe/demo/mainline/recipe.yaml", text)

    assert bake(tmp_path) == 0
    payload = loaf_dir(tmp_path) / "rootfs/payload.img"
    assert payload.stat().st_size == 64 * 1024 * 1024
    result = subprocess.run(["fsck.f2fs", "-f", str(payload)], capture_output=True, text=True)
    assert result.returncode == 0


def test_打包源目录缺失时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    (tmp_path / "recipe/demo/mainline/rootfs-tree").rename(tmp_path / "recipe/demo/mainline/gone")
    assert bake(tmp_path) == 1
    assert "打包源目录缺失" in capsys.readouterr().err
    crumb = json.loads(
        (tmp_path / "out/oven/demo/mainline/bake/crumb.json").read_text(encoding="utf-8")
    )
    assert crumb["status"] == "failed"


def test_bake_复用_mix_记录的_rootfs_指纹(tmp_path: Path, monkeypatch) -> None:
    """@rootfs 的打包源已在 mix crumb 里算过内容指纹，bake 直接使用而不重算。"""
    make_tree(tmp_path)
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    recipe.data["slices"][-1]["source"] = "@rootfs"
    root = tmp_path / "out/oven/demo/mainline/mix/rootfs"
    root.mkdir(parents=True)
    (root / "hello.txt").write_text("hi\n", encoding="utf-8")
    crumb = {"status": "ok", "output": {"tree": "mix-output"}, "rootfs": {"tree": "mix-rootfs"}}

    def refuse(*args, **kwargs):
        raise AssertionError("bake 不应重新计算 @rootfs 的内容指纹")

    monkeypatch.setattr(bake_inputs.crumb_mod, "tree_input", refuse)
    entries = bake_inputs.collect(layout, recipe, crumb, {}, Ui(color="never", quiet=True))
    trees = {entry["path"]: entry.get("tree") for entry in entries}
    assert trees["source/rootfs"] == "mix-rootfs"

    crumb.pop("rootfs")
    with pytest.raises(GlovesError, match="rootfs 指纹"):
        bake_inputs.collect(layout, recipe, crumb, {}, Ui(color="never", quiet=True))


def test_mix_的_vendor_记录进入打包输入(tmp_path: Path) -> None:
    """只改 vendor 段（rc、属性或策略）时 artifacts 保持原样，指纹需跟随 vendor 记录变化。"""
    make_tree(tmp_path)
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    ui = Ui(color="never", quiet=True)
    base = {"status": "ok", "output": {"tree": "mix-output"}}

    first = bake_inputs.collect(
        layout, recipe, {**base, "vendor": {"tree": "v1", "labels": "l1"}}, {}, ui
    )
    second = bake_inputs.collect(
        layout, recipe, {**base, "vendor": {"tree": "v1", "labels": "l2"}}, {}, ui
    )
    first_digest = {entry["path"]: entry.get("sha256") for entry in first}["mix/vendor"]
    second_digest = {entry["path"]: entry.get("sha256") for entry in second}["mix/vendor"]
    assert first_digest != second_digest

    plain = bake_inputs.collect(layout, recipe, base, {}, ui)
    assert all(entry["path"] != "mix/vendor" for entry in plain)


def test_pack_组装不重读_payload(tmp_path: Path, monkeypatch) -> None:
    """逐片哈希已在 bake 阶段算过，组装时只核对尺寸。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    bake_crumb = json.loads(
        (tmp_path / "out/oven/demo/mainline/bake/crumb.json").read_text(encoding="utf-8")
    )
    payloads = bake_crumb["payloads"]
    loaf_id = compute_loaf_id({item["slice"]: item["sha256"] for item in payloads})
    target = layout.loaves / "reassembled"
    archive = layout.loaves / "reassembled.tar.zst"
    calls: list[Path] = []
    original = pack.sha256_file

    def counting(path: Path) -> str:
        calls.append(path)
        return original(path)

    monkeypatch.setattr(pack, "sha256_file", counting)
    pack._assemble(
        layout, recipe, payloads, target, archive, loaf_id, Ui(color="never", quiet=True)
    )
    assert calls == []


def test_pack_复用核对跳过内容哈希(tmp_path: Path) -> None:
    """--resume 的结构核对察觉尺寸变化，内容哈希仍由 gloves verify 负责。"""
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    path = loaf_dir(tmp_path)
    archive = path.parent / f"{path.name}.tar.zst"
    loaf = load_loaf(path)
    payload = loaf.slices[0].payload
    data = bytearray(payload.read_bytes())
    data[0] ^= 0xFF
    payload.write_bytes(bytes(data))

    assert pack._intact(path, archive) is True
    assert verify_loaf(load_loaf(path))

    payload.write_bytes(b"truncated")
    assert pack._intact(path, archive) is False
