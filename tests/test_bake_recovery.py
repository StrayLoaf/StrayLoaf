# SPDX-License-Identifier: GPL-3.0-or-later
"""跨配方产物、ramdisk 底座与模块子集、android-boot 的地址与 gzip 内核。

用例按 skyward 配方的实际形态铺两条配方：一条编出内核（产物里有镜像、设备树与模块树），
另一条只打包，内核与模块都从第一条的产物里取。所有步骤调用宿主机上的真实工具。
"""

from __future__ import annotations

import gzip
import json
import subprocess
from pathlib import Path

import pytest
from support import require

from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe
from oven import depend

SEED_RECIPE = """schema: 1
device: demo
system: seed
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel:
      version: k1
      source: local
      path: ingredient/kernel
      build:
        script: build.sh
        outputs:
          - {from: Image, to: Image}
          - {from: board.dtb, to: board.dtb}
          - {from: modules, to: modules}
  pantry: []
slices:
  - name: boot
    format: android-boot
    header_version: 2
    kernel: "@artifacts@/kernel/Image"
    dtb: "@artifacts@/kernel/board.dtb"
"""

SEED_SCRIPT = """#!/bin/bash
set -euo pipefail
head -c 4096 /dev/zero | tr '\\0' 'K' > Image
printf 'DTB-BY-BUILD' > board.dtb
mkdir -p modules/lib/modules/6.18.0-demo
printf 'module a' > modules/lib/modules/6.18.0-demo/a.ko
printf 'module b' > modules/lib/modules/6.18.0-demo/b.ko
printf 'module unused' > modules/lib/modules/6.18.0-demo/unused.ko
printf 'b.ko: a.ko\\nunused.ko:\\na.ko:\\n' > modules/lib/modules/6.18.0-demo/modules.dep
printf 'alias: a\\n' > modules/lib/modules/6.18.0-demo/modules.alias
printf 'unused.ko\\na.ko\\nb.ko\\n' > modules/lib/modules/6.18.0-demo/modules.load
"""

RECOVERY_RECIPE = """schema: 1
device: demo
system: recovery
depends: [demo/seed]
hardware:
  kernel_flavor: gki
  libc: bionic
  partitions: {recovery: 8M}
inputs:
  ingredient:
    # mix 要求至少一个构建单元或 rootfs 段；这条只写一个标记文件
    stamp:
      version: "1"
      source: local
      path: ingredient/stamp
      build:
        script: build.sh
        outputs:
          - {from: stamp.txt, to: stamp.txt}
  pantry: []
ramdisk:
  base: base.cpio.gz
  compress: gzip
  modules:
    from: "@artifacts:demo/seed@/kernel/modules"
    list: modules.list
  files:
    - {from: fw.bin, to: lib/firmware/demo/fw.bin}
slices:
  - name: recovery
    format: android-boot
    header_version: 2
    pagesize: 4096
    base: 0
    kernel_offset: 0x8000
    ramdisk_offset: 0x02000000
    second_offset: 0
    tags_offset: 0x100
    dtb_offset: 0x01f00000
    kernel:
      from: "@artifacts:demo/seed@/kernel/Image"
      gzip: true
    ramdisk: "@ramdisk@"
    dtb: "@artifacts:demo/seed@/kernel/board.dtb"
    cmdline: "console=ttyMSM0 androidboot.hardware=demo"
    os_version: "11.0.0"
    os_patch_level: "2020-11"
    avb: {algorithm: NONE, rollback_index: 0}
"""

UNDECLARED_RECIPE = RECOVERY_RECIPE.replace("depends: [demo/seed]\n", "")

MODULES_LIST = "# 只写 b：闭包按 modules.dep 带上 a，unused 不出现\nb\n"

STAMP_SCRIPT = "#!/bin/bash\nset -euo pipefail\nprintf 'stamp' > stamp.txt\n"

TOOLS = ("cp", "git", "cpio", "gzip", "mkbootimg", "avbtool", "unpack_bootimg", "tar", "zstd")


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def make_base(root: Path) -> None:
    """底座归档：一项普通文件与一项可执行文件，用来核对权限位是否跟着底座走。"""
    work = root / ".tmp/base"
    write(work, "fstab.qcom", "system /system ext4 ro wait\n")
    write(work, "system/bin/tool", "#!/bin/sh\necho base\n")
    (work / "system/bin/tool").chmod(0o755)
    result = subprocess.run(
        ["sh", "-c", "printf '%s\\n' fstab.qcom system/bin/tool | cpio -o -H newc --quiet"],
        cwd=work,
        capture_output=True,
        check=True,
    )
    (root / "recipe/demo/recovery/base.cpio.gz").write_bytes(gzip.compress(result.stdout, mtime=0))


def make_tree(root: Path) -> None:
    write(root, "recipe/demo/seed/recipe.yaml", SEED_RECIPE)
    write(root, "recipe/demo/seed/build.sh", SEED_SCRIPT)
    write(root, "ingredient/kernel/.keep", "")
    write(root, "recipe/demo/recovery/recipe.yaml", RECOVERY_RECIPE)
    write(root, "recipe/demo/recovery/modules.list", MODULES_LIST)
    write(root, "recipe/demo/recovery/fw.bin", "FIRMWARE")
    write(root, "recipe/demo/recovery/build.sh", STAMP_SCRIPT)
    write(root, "ingredient/stamp/.keep", "")
    make_base(root)


def bake(root: Path, recipe: str, stage: str | None = None) -> int:
    require(*TOOLS)
    argv = ["-r", str(root), "--color", "never", "bake", recipe]
    if stage:
        argv += ["--stage", stage]
    return main(argv)


def loaf_payload(root: Path, recipe: str) -> Path:
    loaves = sorted(p for p in (root / "out" / "loaf").iterdir() if p.is_dir())
    hits = [item for item in loaves if item.name.startswith(recipe.replace("/", "-"))]
    assert len(hits) == 1, [item.name for item in loaves]
    return hits[0] / "recovery" / "payload.img"


def unpack(payload: Path, out: Path) -> str:
    result = subprocess.run(
        ["unpack_bootimg", "--boot_img", str(payload), "--out", str(out), "--format=mkbootimg"],
        capture_output=True,
        text=True,
        check=True,
    )
    return result.stdout


def cpio_names(archive: Path, work: Path) -> list[str]:
    work.mkdir(parents=True, exist_ok=True)
    listing = subprocess.run(
        ["cpio", "-it", "--quiet"],
        input=gzip.decompress(archive.read_bytes()),
        cwd=work,
        capture_output=True,
        check=True,
    )
    return [line for line in listing.stdout.decode().splitlines() if line]


def test_另一条配方编的内核被原样取用(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "demo/seed", "mix") == 0, capsys.readouterr().err
    assert (tmp_path / "out/oven/demo/seed/mix/artifacts/kernel/Image").is_file()

    assert bake(tmp_path, "demo/recovery") == 0, capsys.readouterr().err
    payload = loaf_payload(tmp_path, "demo/recovery")
    assert payload.stat().st_size == 8 * 1024 * 1024

    out = tmp_path / ".tmp/unpack"
    args = unpack(payload, out)
    for expected in (
        "--header_version 2",
        "--pagesize 0x00001000",
        "--base 0x00000000",
        "--kernel_offset 0x00008000",
        "--ramdisk_offset 0x02000000",
        "--second_offset 0x00000000",
        "--tags_offset 0x00000100",
        "--dtb_offset 0x0000000001f00000",
        "--cmdline 'console=ttyMSM0 androidboot.hardware=demo'",
    ):
        assert expected in args, f"头部缺少 {expected}: {args}"

    assert gzip.decompress((out / "kernel").read_bytes()) == b"K" * 4096
    assert (out / "dtb").read_bytes() == b"DTB-BY-BUILD"

    names = cpio_names(out / "ramdisk", tmp_path / ".tmp/listing")
    joined = "\n".join(names)
    assert "fstab.qcom" in joined
    assert "system/bin/tool" in joined
    assert "lib/modules/6.18.0-demo/a.ko" in joined
    assert "lib/modules/6.18.0-demo/b.ko" in joined
    assert "unused.ko" not in joined
    assert "lib/firmware/demo/fw.bin" in joined

    ramdisk = tmp_path / "out/oven/demo/recovery/bake/ramdisk"
    assert (ramdisk / "fstab.qcom").read_text(encoding="utf-8").startswith("system /system")
    assert (ramdisk / "system/bin/tool").stat().st_mode & 0o777 == 0o755
    modules = ramdisk / "lib/modules/6.18.0-demo"
    assert (modules / "modules.load").read_text(encoding="utf-8").split() == ["a.ko", "b.ko"]
    assert (modules / "modules.load.recovery").read_text(encoding="utf-8").split() == [
        "a.ko",
        "b.ko",
    ]
    assert (modules / "modules.dep").is_file()
    assert (modules / "modules.alias").is_file()

    crumb = json.loads((tmp_path / "out/oven/demo/recovery/bake/crumb.json").read_text("utf-8"))
    assert crumb["status"] == "ok"


def test_跨配方引用须写进_depends(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    write(tmp_path, "recipe/demo/recovery/recipe.yaml", UNDECLARED_RECIPE)
    assert bake(tmp_path, "demo/seed", "mix") == 0, capsys.readouterr().err
    assert bake(tmp_path, "demo/recovery", "bake") != 0
    assert "depends" in capsys.readouterr().err


def test_依赖配方自动烘烤并按_crumb_复用(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "demo/recovery") == 0, capsys.readouterr().err
    seed = tmp_path / "out/oven/demo/seed"
    stages = ("prepare", "mix", "bake", "pack")
    before = {
        stage: (
            (seed / stage / "crumb.json").stat().st_ino,
            (seed / stage / "crumb.json").stat().st_mtime_ns,
            (seed / stage / "crumb.json").read_bytes(),
        )
        for stage in stages
    }
    capsys.readouterr()

    assert bake(tmp_path, "demo/recovery") == 0, capsys.readouterr().err
    out = capsys.readouterr().out
    assert "依赖 demo/seed" in out
    assert "复用" in out
    for stage in stages:
        path = seed / stage / "crumb.json"
        assert (
            path.stat().st_ino,
            path.stat().st_mtime_ns,
            path.read_bytes(),
        ) == before[stage]


def test_依赖配方输入变化后重新烘烤(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "demo/recovery") == 0, capsys.readouterr().err
    seed = tmp_path / "out/oven/demo/seed"
    prepare = seed / "prepare" / "crumb.json"
    first = json.loads(prepare.read_text(encoding="utf-8"))
    capsys.readouterr()

    write(tmp_path, "ingredient/kernel/extra.txt", "extra\n")
    assert bake(tmp_path, "demo/recovery") == 0, capsys.readouterr().err
    second = json.loads(prepare.read_text(encoding="utf-8"))
    assert second["inputs_digest"] != first["inputs_digest"]


def test_无_slices_的依赖配方止于_mix(tmp_path: Path, capsys) -> None:
    write(
        tmp_path,
        "recipe/demo/base/recipe.yaml",
        """schema: 1
device: demo
system: base
stages: [prepare, mix]
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    kernel:
      version: k1
      source: local
      path: ingredient/kernel
      build:
        script: build.sh
        outputs:
          - {from: Image, to: Image}
  pantry: []
""",
    )
    write(tmp_path, "recipe/demo/base/build.sh", "#!/bin/bash\nprintf 'BASE' > Image\n")
    write(tmp_path, "ingredient/kernel/.keep", "")
    write(
        tmp_path,
        "recipe/demo/leaf/recipe.yaml",
        """schema: 1
device: demo
system: leaf
depends: [demo/base]
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    stamp:
      version: "1"
      source: local
      path: recipe/demo/leaf/stamp
      build:
        script: build.sh
        outputs:
          - {from: stamp.txt, to: stamp.txt}
  pantry: []
slices:
  - name: blob
    format: image
    source: "@artifacts:demo/base@/kernel/Image"
""",
    )
    write(tmp_path, "recipe/demo/leaf/stamp/.keep", "")
    write(tmp_path, "recipe/demo/leaf/build.sh", "#!/bin/bash\nprintf 'STAMP' > stamp.txt\n")

    assert bake(tmp_path, "demo/leaf", "mix") == 0, capsys.readouterr().err
    base = tmp_path / "out/oven/demo/base"
    assert (base / "mix/artifacts/kernel/Image").read_bytes() == b"BASE"
    assert (base / "prepare/crumb.json").is_file()
    assert not (base / "bake").exists()
    assert not (base / "pack").exists()
    capsys.readouterr()

    assert bake(tmp_path, "demo/base") == 0, capsys.readouterr().err
    err = capsys.readouterr().err
    assert "跳过 bake、pack" in err
    assert (base / "mix/crumb.json").is_file()
    assert not (base / "bake").exists()
    assert not (base / "pack").exists()


def test_依赖形成环时终止(tmp_path: Path) -> None:
    for system, other in (("a", "b"), ("b", "a")):
        write(
            tmp_path,
            f"recipe/demo/{system}/recipe.yaml",
            f"""schema: 1
device: demo
system: {system}
depends: [demo/{other}]
hardware: {{kernel_flavor: gki, libc: bionic}}
inputs:
  ingredient: {{}}
  pantry: []
slices:
  - name: blob
    format: image
    source: "@artifacts:demo/{other}@/kernel/Image"
""",
        )
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/a")
    with pytest.raises(RecipeError, match="依赖形成环"):
        depend.resolve(layout, recipe)
