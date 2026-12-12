# SPDX-License-Identifier: GPL-3.0-or-later
"""rootfs 组装：基础原料展开、覆盖、单元启用、账户与密码、镜像打包。"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path

from support import require, require_sandbox

from gloves.cli import main
from gloves.digest import sha256_bytes
from gloves.layout import Layout
from gloves.recipe import load_recipe
from gloves.ui import Ui
from oven import crumb as crumb_mod
from oven import rootfs

HASH = "$y$j9T$9g1lZc.puZRK8eq64aRVh1$UCvorVTjtw2uHDgwkr8iwz4dpj1pvXa8tQFtStGh3A."

RECIPE = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    base:
      version: "1.0"
      source: prebuilt
  pantry: []
rootfs:
  base: base
  packages: []
  enable: [demo.service]
  files: overlay
  options:
    - {key: filesystem, type: choice, choices: [ext4, f2fs], default: ext4}
    - {key: desktop, type: choice, choices: [none, plasma], default: none,
       packages: {plasma: [plasma-meta]}}
    - {key: root_password, type: password, account: root, prompt: root 密码}
    - {key: create_user, type: confirm, default: true}
    - {key: user_name, type: text, default: stray, when: create_user}
    - {key: user_password, type: password, account: user, when: create_user}
    - {key: sudo, type: confirm, default: true, when: create_user}
slices:
  - name: rootfs
    format: "@filesystem"
    source: "@rootfs"
    size: 32M
    label: demo
"""

BASE = {
    "etc/passwd": "root:x:0:0::/root:/usr/bin/bash\n",
    "etc/group": "root:x:0:\nwheel:x:10:\n",
    "etc/shadow": "root:*:19000::::::\n",
    "etc/gshadow": "root:*::\n",
    "etc/default/useradd": "HOME=/home\nSHELL=/usr/bin/bash\n",
    "etc/sudoers": "@includedir /etc/sudoers.d\nroot ALL=(ALL:ALL) ALL\n",
    "etc/systemd/system/.keep": "",
    "usr/lib/systemd/system/demo.service": (
        "[Unit]\nDescription=demo\n\n[Service]\nExecStart=/bin/true\n\n"
        "[Install]\nWantedBy=multi-user.target\n"
    ),
    "var/spool/mail/.keep": "",
    "home/.keep": "",
    "root/.keep": "",
    "usr/bin/.keep": "",
}

OVERLAY = {
    "etc/motd": "hello from overlay\n",
    "etc/systemd/system/demo.service.d/override.conf": "[Service]\nExecStart=\n",
}


def write(root: Path, relative: str, content: str, mode: int | None = None) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    if mode is not None:
        path.chmod(mode)
    return path


def make_tree(root: Path) -> Path:
    for relative, content in BASE.items():
        mode = 0o600 if relative in ("etc/shadow", "etc/gshadow") else None
        write(root, f"ingredient/base/1.0/{relative}", content, mode)
    for relative, content in OVERLAY.items():
        write(root, f"recipe/demo/mainline/overlay/{relative}", content)
    write(root, "recipe/demo/mainline/recipe.yaml", RECIPE)
    return root


def passwords(root: Path, content: str = f"root:{HASH}\nstray:{HASH}\n") -> Path:
    path = write(root, "passwords", content)
    path.chmod(0o600)
    return path


def bake(root: Path, *extra: str, password_file: Path | None = None) -> int:
    # 这些是开烤前依赖核对的全部项：rootfs 装包、沙箱、ext4 与 f2fs 打包工具
    require(
        "cp",
        "pacman",
        "pacman-key",
        "systemctl",
        "useradd",
        "chpasswd",
        "visudo",
        "mkfs.ext4",
        "mkfs.f2fs",
        "sload.f2fs",
        "debugfs",
    )
    require_sandbox()
    argv = ["-r", str(root), "--color", "never", "bake", "demo/mainline", *extra]
    if password_file is not None:
        argv += ["--passwords", str(password_file)]
    return main(argv)


ANSWERS = [
    "--answer",
    "filesystem=ext4",
    "--answer",
    "desktop=none",
    "--answer",
    "create_user=true",
    "--answer",
    "user_name=stray",
]


def test_组装根文件系统(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "--stage", "mix", *ANSWERS, password_file=passwords(tmp_path)) == 0
    out = capsys.readouterr().out
    assert "rootfs: 组装完成" in out

    mix = tmp_path / "out/oven/demo/mainline/mix"
    root = mix / "rootfs"
    # 基础根文件系统
    assert (root / "etc/passwd").is_file()
    # 覆盖
    assert (root / "etc/motd").read_text(encoding="utf-8") == "hello from overlay\n"
    # 单元启用
    link = root / "etc/systemd/system/multi-user.target.wants/demo.service"
    assert link.is_symlink()
    assert os.readlink(link) == "/usr/lib/systemd/system/demo.service"
    assert (root / "usr/lib/systemd/system/demo.service").is_file()
    # 账户与密码
    shadow = (root / "etc/shadow").read_text(encoding="utf-8")
    assert f"root:{HASH}:" in shadow
    assert f"stray:{HASH}:" in shadow
    assert (root / "home/stray").is_dir()
    rule = root / "etc/sudoers.d/00_stray"
    assert rule.read_text(encoding="utf-8") == "stray ALL=(ALL:ALL) ALL\n"
    assert rule.stat().st_mode & 0o777 == 0o440
    # 交互结果与 crumb
    answers = json.loads((mix / "answers.json").read_text(encoding="utf-8"))
    assert answers == {
        "create_user": True,
        "desktop": "none",
        "filesystem": "ext4",
        "sudo": True,
        "user_name": "stray",
    }
    crumb = json.loads((mix / "crumb.json").read_text(encoding="utf-8"))
    assert crumb["rootfs"]["base"] == "base"
    assert crumb["rootfs"]["base_version"] == "1.0"
    assert crumb["rootfs"]["answers_sha256"]
    assert crumb["rootfs"]["tree"]


def test_交互项缺失时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    recipe = (tmp_path / "recipe/demo/mainline/recipe.yaml").read_text(encoding="utf-8")
    recipe = recipe.replace(
        "    - {key: root_password",
        "    - {key: hostname, type: text, prompt: 主机名}\n    - {key: root_password",
    )
    write(tmp_path, "recipe/demo/mainline/recipe.yaml", recipe)
    assert bake(tmp_path, "--stage", "mix", password_file=passwords(tmp_path)) == 1
    assert "stdin 不是终端" in capsys.readouterr().err


def test_占位值的答案不进_rootfs_交互项(tmp_path: Path) -> None:
    """命令行上同时给出每机占位值时，rootfs 交互项只取自己声明的键。"""
    make_tree(tmp_path)
    layout = Layout(tmp_path)
    recipe = load_recipe(layout, "demo/mainline")
    answers = rootfs.resolve_answers(
        recipe,
        Ui(verbose=False),
        overrides={"filesystem": "f2fs", "bd-address": "0e 2a 4b 6c 8d af"},
        saved={},
    )
    assert answers["filesystem"] == "f2fs"
    assert "bd-address" not in answers


def test_密码文件拒绝明文(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    plain = write(tmp_path, "plain-passwords", "root:secret\n")
    plain.chmod(0o600)
    code = bake(tmp_path, "--stage", "mix", *ANSWERS, password_file=plain)
    assert code == 1
    assert "明文密码不被接受" in capsys.readouterr().err


def test_复用时不重新询问(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "--stage", "mix", *ANSWERS, password_file=passwords(tmp_path)) == 0
    capsys.readouterr()
    # 第二次不再提供答案与密码文件，靠 answers.json 复用
    assert bake(tmp_path, "--stage", "mix", "--resume") == 0
    assert "mix: 输入与工具链未变化，复用" in capsys.readouterr().out


BUILD_RECIPE = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient:
    base:
      version: "1.0"
      source: prebuilt
    kernel:
      version: "1.0"
      source: prebuilt
      build:
        targets: []
        outputs:
          - {from: marker, to: marker}
        install:
          modules: true
          tree:
            - {from: firmware, to: lib/firmware}
            # 单个文件的两种落点：末字是斜线时铺进目录，否则整条当落点路径
            - {from: firmware/novatek/panel.bin, to: lib/firmware/single/}
            - {from: firmware/novatek/panel.bin, to: lib/firmware/renamed.bin}
  pantry: []
rootfs:
  base: base
  packages: []
slices: []
"""

KERNEL_MAKEFILE = """all:
\ttouch marker
modules_install:
\tmkdir -p $(INSTALL_MOD_PATH)/lib/modules/demo
\tcp module.ko $(INSTALL_MOD_PATH)/lib/modules/demo/module.ko
"""


def test_安装内核模块与固件(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    write(tmp_path, "recipe/demo/mainline/recipe.yaml", BUILD_RECIPE)
    write(tmp_path, "ingredient/kernel/1.0/Makefile", KERNEL_MAKEFILE)
    write(tmp_path, "ingredient/kernel/1.0/module.ko", "fake module\n")
    write(tmp_path, "ingredient/kernel/1.0/firmware/novatek/panel.bin", "firmware\n")

    assert bake(tmp_path, "--stage", "mix") == 0, capsys.readouterr().err
    root = tmp_path / "out/oven/demo/mainline/mix/rootfs"
    assert (root / "lib/modules/demo/module.ko").read_text(encoding="utf-8") == "fake module\n"
    assert (root / "lib/firmware/novatek/panel.bin").read_text(encoding="utf-8") == "firmware\n"
    assert (root / "lib/firmware/single/panel.bin").read_text(encoding="utf-8") == "firmware\n"
    assert (root / "lib/firmware/renamed.bin").read_text(encoding="utf-8") == "firmware\n"


def test_bake_按交互结果生成_ext4(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path, "--stage", "mix", *ANSWERS, password_file=passwords(tmp_path)) == 0
    capsys.readouterr()
    assert bake(tmp_path, "--stage", "bake", "--resume") == 0

    payload = tmp_path / "out/oven/demo/mainline/bake/payloads/rootfs/payload.img"
    assert payload.is_file()
    content = subprocess.run(
        ["debugfs", "-R", "cat /etc/motd", str(payload)],
        capture_output=True,
        text=True,
        check=True,
    )
    assert content.stdout == "hello from overlay\n"
    stat = subprocess.run(
        ["debugfs", "-R", "stat /etc/motd", str(payload)],
        capture_output=True,
        text=True,
        check=True,
    )
    assert "User:     0" in stat.stdout
    assert "Group:     0" in stat.stdout


def test_仓库数据库进入输入指纹(tmp_path: Path) -> None:
    """包版本由仓库数据库决定；数据库变化要让 mix 重做，指纹因此计入数据库内容。"""
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/mainline/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("packages: []", "packages: [zlib]"),
        encoding="utf-8",
    )
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    sync = tmp_path / "out/oven/demo/mainline/mix/pacman/db/sync"
    sync.mkdir(parents=True)
    (sync / "core.db").write_bytes(b"core")
    (sync / "extra.db").write_bytes(b"extra")
    ui = Ui(color="never", quiet=True)

    entries = rootfs.inputs(layout, recipe, {}, ui)
    labels = {entry["path"]: entry for entry in entries}
    assert labels["rootfs/repo/core.db"]["sha256"] == sha256_bytes(b"core")
    assert labels["rootfs/repo/extra.db"]["sha256"] == sha256_bytes(b"extra")

    first = crumb_mod.inputs_digest(entries)
    (sync / "core.db").write_bytes(b"core-updated")
    assert crumb_mod.inputs_digest(rootfs.inputs(layout, recipe, {}, ui)) != first


def test_全量烘烤刷新仓库数据库(tmp_path: Path, monkeypatch) -> None:
    """--resume 沿用缓存，全量烘烤重新下载数据库。"""
    make_tree(tmp_path)
    path = tmp_path / "recipe/demo/mainline/recipe.yaml"
    path.write_text(
        path.read_text(encoding="utf-8").replace("packages: []", "packages: [zlib]"),
        encoding="utf-8",
    )
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/mainline")
    sync = tmp_path / "out/oven/demo/mainline/mix/pacman/db/sync"
    sync.mkdir(parents=True)
    (sync / "core.db").write_bytes(b"cached")
    (sync / "extra.db").write_bytes(b"cached")
    calls: list[str] = []

    def fake(url: str, destination: Path, ui: Ui, label: str) -> int:
        calls.append(url)
        destination.write_bytes(b"fresh")
        return len(b"fresh")

    monkeypatch.setattr(rootfs.download, "fetch", fake)
    ui = Ui(color="never", quiet=True)
    rootfs.inputs(layout, recipe, {}, ui, refresh=True)
    assert calls == [
        "https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/aarch64/core/core.db",
        "https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm/aarch64/extra/extra.db",
    ]
    assert (sync / "core.db").read_bytes() == b"fresh"
