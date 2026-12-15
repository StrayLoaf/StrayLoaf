# SPDX-License-Identifier: GPL-3.0-or-later
"""vendor 段：铺树、生成映射、接上带标签的 ext4 切片。"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main
from gloves.layout import Layout
from gloves.recipe import load_recipe
from gloves.ui import Ui
from oven import vendor

RECIPE = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel: {version: android17-6.18, source: prebuilt}
  # 外部构建产物目录，可按 --material 覆盖
  material:
    extra: extra-mat
vendor:
  roots:
    hal: "pantry:vendor-part"
    local: hal-local
    extra: "material:extra"
    firmware-extra: firmware-extra
  lists:
    - {list: vendor.list, roots: [hal, local]}
  files:
    - {from: "pantry:extra.prop", to: build.prop, label: vendor_file}
    - {from: "material:extra/note.txt", to: etc/note.txt, label: vendor_configs_file}
  trees:
    - {from: [firmware, firmware-extra], to: firmware, list: firmware.list,
       label: vendor_firmware_file}
  globs:
    - {from: sensor-config, pattern: "*.json", to: etc/sensors/config, label: vendor_configs_file}
  links:
    - {to: etc/persist, target: /mnt/vendor/persist, label: vendor_configs_file}
slices:
  - name: vendor
    format: ext4
    source: "@vendor@/tree"
    size: auto
    label: vendor
    mount: /vendor
    file_contexts: "@vendor@/file_contexts"
    labels: "@vendor@/labels"
"""

VENDOR_LIST = """# 路径 标签 [来源根]
bin/hw/foo hal_foo_exec
etc/init/foo.rc vendor_configs_file
etc/foo/ vendor_configs_file
lib64/libbar.so vendor_file local
"""

FIRMWARE_LIST = """# 末字符是 / 的条目整目录导入
a.bin
sub/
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
    write(root, "ingredient/kernel/android17-6.18/Image", b"KERNELBYTES")
    # pantry 里的参考 HAL
    write(root, "pantry/demo/vendor-part/bin/hw/foo", "#!/system/bin/sh\n")
    write(root, "pantry/demo/vendor-part/etc/init/foo.rc", "service foo /vendor/bin/hw/foo\n")
    write(root, "pantry/demo/vendor-part/lib64/libbar.so", b"BAR")
    write(root, "pantry/demo/extra.prop", "ro.vendor.demo=1\n")
    # 配方声明为 material 的外部目录，可以是同一轮构建的产物
    write(root, "extra-mat/note.txt", "built\n")
    # 配方目录里的本仓产物与固件
    write(root, "recipe/demo/gki/hal-local/lib64/libbar.so", b"LOCAL-BAR")
    write(root, "recipe/demo/gki/firmware/a.bin", b"AAA")
    write(root, "recipe/demo/gki/firmware/sub/b.bin", b"BBB")
    # 第二个根：同名文件以先出现的根为准，只在它里有的文件并进来
    write(root, "recipe/demo/gki/firmware-extra/a.bin", b"OTHER")
    write(root, "recipe/demo/gki/firmware-extra/sub/c.bin", b"CCC")
    write(root, "recipe/demo/gki/sensor-config/sns_a.json", "{}\n")
    write(root, "recipe/demo/gki/sensor-config/notes.txt", "skip\n")
    write(root, "recipe/demo/gki/vendor.list", VENDOR_LIST)
    write(root, "recipe/demo/gki/firmware.list", FIRMWARE_LIST)
    write(root, "recipe/demo/gki/recipe.yaml", RECIPE)


def bake(root: Path) -> int:
    require("cp", "git", "mke2fs", "e2fsdroid", "debugfs", "e2fsck", "tar", "zstd")
    return main(["-r", str(root), "--color", "never", "bake", "demo/gki"])


def only_loaf(root: Path) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    assert len(loaves) == 1
    return loaves[0]


def mix_crumb(root: Path) -> dict:
    path = root / "out" / "oven" / "demo" / "gki" / "mix" / "crumb.json"
    return json.loads(path.read_text(encoding="utf-8"))


def payload(root: Path) -> Path:
    return only_loaf(root) / "vendor" / "payload.img"


def debugfs(root: Path, command: str) -> str:
    return subprocess.run(
        ["debugfs", "-R", command, str(payload(root))],
        capture_output=True,
        text=True,
        check=False,
    ).stdout


def test_铺树与标签映射(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    record = mix_crumb(tmp_path)["vendor"]
    assert record["files"] == 10
    assert record["rules"] == 11

    tree = tmp_path / "out" / "oven" / "demo" / "gki" / "mix" / "vendor" / "tree"
    assert (tree / "lib64" / "libbar.so").read_bytes() == b"LOCAL-BAR"
    assert (tree / "etc" / "persist").is_symlink()
    assert str((tree / "etc" / "persist").readlink()) == "/mnt/vendor/persist"
    assert (tree / "etc" / "note.txt").read_text(encoding="utf-8") == "built\n"
    # 两个根的目录按并集合并，同名文件用第一个根
    assert (tree / "firmware" / "a.bin").read_bytes() == b"AAA"
    assert (tree / "firmware" / "sub" / "c.bin").read_bytes() == b"CCC"

    contexts = tmp_path / "out" / "oven" / "demo" / "gki" / "mix" / "vendor" / "file_contexts"
    text = contexts.read_text(encoding="utf-8")
    assert "/vendor/etc/foo u:object_r:vendor_configs_file:s0" in text
    assert "/vendor/lib64/libbar\\.so u:object_r:vendor_file:s0" in text
    assert "/vendor/etc/sensors/config/sns_a\\.json u:object_r:vendor_configs_file:s0" in text


def test_镜像内容与标签(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err

    assert "u:object_r:hal_foo_exec:s0" in debugfs(tmp_path, "ea_get /bin/hw/foo security.selinux")
    assert "u:object_r:vendor_configs_file:s0" in debugfs(
        tmp_path, "ea_get /etc/init/foo.rc security.selinux"
    )
    assert "u:object_r:vendor_firmware_file:s0" in debugfs(
        tmp_path, "ea_get /firmware/sub/b.bin security.selinux"
    )
    assert "ro.vendor.demo=1" in debugfs(tmp_path, "cat /build.prop")
    # globs 只挑匹配的那一份，同目录的其它文件不进树
    assert "{}" in debugfs(tmp_path, "cat /etc/sensors/config/sns_a.json")
    assert (payload(tmp_path).stat().st_size // 1048576) >= 32


def test_重复构建得到相同的哈希(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0, capsys.readouterr().err
    crumb = json.loads((only_loaf(tmp_path) / "crumb.json").read_text(encoding="utf-8"))
    first = {item["slice"]: item["sha256"] for item in crumb["payloads"]}["vendor"]

    shutil.rmtree(tmp_path / "out")
    assert bake(tmp_path) == 0, capsys.readouterr().err
    crumb = json.loads((only_loaf(tmp_path) / "crumb.json").read_text(encoding="utf-8"))
    assert {item["slice"]: item["sha256"] for item in crumb["payloads"]}["vendor"] == first


def test_清单缺文件时指出清单与路径(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    write(tmp_path, "recipe/demo/gki/vendor.list", "lib64/missing.so vendor_file\n")
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "vendor.list:1" in err and "lib64/missing.so" in err


def test_未知来源根时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    write(tmp_path, "recipe/demo/gki/vendor.list", "lib64/libbar.so vendor_file nope\n")
    assert bake(tmp_path) == 1
    assert "未知的来源根" in capsys.readouterr().err


def test_挂载点只能是_vendor(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("  roots:", "  mount: /odm\n  roots:"),
        encoding="utf-8",
    )
    assert bake(tmp_path) == 1
    assert "mount" in capsys.readouterr().err


def test_vendor_段可缺省(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/gki/recipe.yaml"
    text = path.read_text(encoding="utf-8")
    start = text.index("vendor:\n")
    end = text.index("slices:\n")
    path.write_text(text[:start] + text[end:], encoding="utf-8")
    # 没有 vendor 段时 mix 正常完成，记录里也不出现 vendor 键
    argv = ["-r", str(tmp_path), "--color", "never", "bake", "demo/gki"]
    assert main([*argv, "--stage", "mix"]) == 0
    assert "vendor" not in mix_crumb(tmp_path)


PREBUILT = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel: {version: android17-6.18, source: prebuilt}
    halx:
      version: dby-w09
      source: local
      path: hals/halx
      prebuilt: "pantry:halx"
      build:
        soong:
          stage: device/demo/hals/halx
          modules:
            - {name: halx, to: bin/hw/halx}
vendor:
  roots:
    halx: "@artifacts/halx"
  lists:
    - {list: halx.list, roots: [halx]}
slices:
  - name: vendor
    format: ext4
    source: "@vendor@/tree"
    size: auto
    label: vendor
    mount: /vendor
    file_contexts: "@vendor@/file_contexts"
    labels: "@vendor@/labels"
"""


def test_本阶段产出的根不计入输入(tmp_path: Path) -> None:
    """@artifacts 根由 mix 现编：产物未就位时也能算出输入指纹。"""
    write(tmp_path, "recipe/demo/gki/halx.list", "bin/hw/halx hal_foo_exec halx\n")
    write(tmp_path, "recipe/demo/gki/recipe.yaml", PREBUILT)
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")

    entries = vendor.inputs(layout, recipe, Ui())
    labels = {entry["path"] for entry in entries}
    assert "vendor/root/halx" not in labels
    # 清单与 vendor 段文本照旧计入：本阶段的产物不影响外部来源的判定
    assert "vendor/list/halx.list" in labels


def test_预制途径从_pantry_导入_HAL(tmp_path: Path, capsys) -> None:
    """--hal prebuilt：自编单元跳过编译，@artifacts 根换成 prebuilt 目录，测试脱离 AOSP 树运行。"""
    write(tmp_path, "ingredient/kernel/android17-6.18/Image", b"KERNELBYTES")
    write(tmp_path, "pantry/demo/halx/bin/hw/halx", "PREBUILT\n")
    write(tmp_path, "recipe/demo/gki/hals/halx/Android.bp", "cc_binary {}\n")
    write(tmp_path, "recipe/demo/gki/halx.list", "bin/hw/halx hal_foo_exec halx\n")
    write(tmp_path, "recipe/demo/gki/recipe.yaml", PREBUILT)

    require("cp", "git", "mke2fs", "e2fsdroid", "debugfs", "e2fsck", "tar", "zstd")
    argv = ["-r", str(tmp_path), "--color", "never", "bake", "demo/gki", "--hal", "prebuilt"]
    assert main(argv) == 0, capsys.readouterr().err

    tree = tmp_path / "out/oven/demo/gki/mix/vendor/tree"
    assert (tree / "bin/hw/halx").read_text(encoding="utf-8") == "PREBUILT\n"
    assert not (tmp_path / "out/oven/demo/gki/mix/artifacts/halx").exists()
    assert mix_crumb(tmp_path)["hal"] == "prebuilt"
    assert "PREBUILT" in debugfs(tmp_path, "cat /bin/hw/halx")
