# SPDX-License-Identifier: GPL-3.0-or-later
"""prepare 阶段：补丁叠加、阶段 crumb、复用与失败留痕。"""

from __future__ import annotations

import json
from pathlib import Path

import pytest
from support import require

from gloves.cli import main
from gloves.errors import GlovesError
from oven import crumb as crumb_mod

RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: mainline
  libc: glibc
inputs:
  ingredient:
    kernel:
      version: "1.0"
      source: git
      ref: v1
      patches: patches/*.patch
  pantry: []
slices:
  - name: fit
    format: fit
    its: fit.its
"""


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def make_tree(root: Path, patch: str | None = None) -> Path:
    write(root, "ingredient/kernel/1.0/version.txt", "hello\n")
    write(root, "recipe/testdev/mainline/recipe.yaml", RECIPE)
    if patch is not None:
        write(root, "recipe/testdev/mainline/patches/0001-greet.patch", patch)
    return root


PATCH = """--- a/version.txt
+++ b/version.txt
@@ -1 +1 @@
-hello
+hello world
"""


def bake(root: Path, *extra: str) -> int:
    require("cp", "git")
    argv = [
        "-r",
        str(root),
        "--color",
        "never",
        "bake",
        "testdev/mainline",
        "--stage",
        "prepare",
    ]
    return main([*argv, *extra])


def fetch(root: Path) -> int:
    return main(["-r", str(root), "--color", "never", "fetch", "testdev/mainline"])


PANTRY_RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: mainline
  libc: glibc
inputs:
  ingredient: {}
  pantry:
    - id: copy.bin
      from: file:board.bin
      steps:
        - op: command
          run: [python3, tools/emit.py]
          args: ["{in}", "{out}", tools/marker.txt]
      target: copy.bin
slices:
  - name: fit
    format: fit
    its: fit.its
"""

EMIT = """import sys

source, target, marker = sys.argv[1:4]
with open(source, "rb") as first, open(marker, "rb") as second, open(target, "wb") as out:
    out.write(first.read() + second.read())
"""


def make_pantry(root: Path, recorded: bool) -> None:
    """造一份已有 pantry 产物的仓库；``recorded`` 决定是否先走一轮 fetch。"""
    write(root, "pantry/testdev/board.bin", "board\n")
    write(root, "tools/marker.txt", "one\n")
    write(root, "tools/emit.py", EMIT)
    write(root, "recipe/testdev/mainline/recipe.yaml", PANTRY_RECIPE)
    if recorded:
        assert fetch(root) == 0
    else:
        write(root, "pantry/testdev/copy.bin", "board\none\n")


def stage_crumb(root: Path) -> dict:
    path = root / "out" / "oven" / "testdev" / "mainline" / "prepare" / "crumb.json"
    return json.loads(path.read_text(encoding="utf-8"))


def test_prepare_应用补丁并写阶段_crumb(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, PATCH)
    assert bake(tmp_path) == 0

    applied = tmp_path / "out/oven/testdev/mainline/prepare/src/kernel/1.0/version.txt"
    assert applied.read_text(encoding="utf-8") == "hello world\n"

    crumb = stage_crumb(tmp_path)
    assert crumb["stage"] == "prepare"
    assert crumb["status"] == "ok"
    assert crumb["output"]["units"]["kernel"]
    assert any(item["path"].startswith("patch/") for item in crumb["inputs"])
    assert any(item["path"] == "ingredient/kernel/1.0" for item in crumb["inputs"])
    assert set(crumb["metrics"]) >= {"cpu_self_s", "cpu_children_s", "rchar", "wchar"}
    assert crumb["metrics"]["out_bytes"] >= 0
    assert crumb["metrics"]["samples"] >= 1
    stage = tmp_path / "out/oven/testdev/mainline/prepare"
    assert crumb["profile"]["samples"] == "profile/samples.ndjson"
    for name in ("samples.ndjson", "commands.ndjson", "processes.json"):
        assert (stage / "profile" / name).is_file()
    sample = json.loads(
        (stage / "profile/samples.ndjson").read_text(encoding="utf-8").splitlines()[-1]
    )
    assert {"t", "procs", "rss", "cpu", "rchar", "wchar"} <= set(sample)
    summary = json.loads((stage / "profile/processes.json").read_text(encoding="utf-8"))
    assert summary["stage"] == "prepare"
    assert summary["processes"]
    out = capsys.readouterr().out
    assert "应用补丁" in out
    assert "阶段度量" not in out


def test_调试模式打印阶段度量(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, PATCH)
    argv = [
        "-r",
        str(tmp_path),
        "--color",
        "never",
        "-v",
        "bake",
        "testdev/mainline",
        "--stage",
        "prepare",
    ]
    assert main(argv) == 0
    out = capsys.readouterr().out
    assert "阶段度量" in out
    assert "CPU" in out
    assert "明细" in out
    assert "prepare/profile" in out


def test_复用时不重做(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, PATCH)
    assert bake(tmp_path) == 0
    before = stage_crumb(tmp_path)
    samples = tmp_path / "out/oven/testdev/mainline/prepare/profile/samples.ndjson"
    recorded = samples.read_text(encoding="utf-8")
    capsys.readouterr()

    assert bake(tmp_path, "--resume") == 0
    assert "复用" in capsys.readouterr().out
    assert stage_crumb(tmp_path) == before
    assert samples.read_text(encoding="utf-8") == recorded


def test_配方卡注释变化后复用(tmp_path: Path, capsys) -> None:
    """YAML 配方卡的注释从内容指纹排除，值改动仍触发 prepare 重做。"""
    make_tree(tmp_path, PATCH)
    assert bake(tmp_path) == 0
    first = stage_crumb(tmp_path)
    capsys.readouterr()

    recipe = tmp_path / "recipe/testdev/mainline/recipe.yaml"
    recipe.write_text(recipe.read_text(encoding="utf-8") + "# 仅修改注释\n", encoding="utf-8")
    assert bake(tmp_path, "--resume") == 0
    assert "复用" in capsys.readouterr().out
    assert stage_crumb(tmp_path)["inputs_digest"] == first["inputs_digest"]


def test_补丁变化时重做(tmp_path: Path) -> None:
    make_tree(tmp_path, PATCH)
    assert bake(tmp_path) == 0
    first = stage_crumb(tmp_path)

    new_patch = PATCH.replace("hello world", "hello cat")
    write(tmp_path, "recipe/testdev/mainline/patches/0001-greet.patch", new_patch)
    assert bake(tmp_path, "--resume") == 0

    applied = tmp_path / "out/oven/testdev/mainline/prepare/src/kernel/1.0/version.txt"
    assert applied.read_text(encoding="utf-8") == "hello cat\n"
    assert stage_crumb(tmp_path)["inputs_digest"] != first["inputs_digest"]


def test_原料缺失时终止并留痕(tmp_path: Path, capsys) -> None:
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", RECIPE)
    assert bake(tmp_path) == 1
    assert "原料缺失" in capsys.readouterr().err
    crumb = stage_crumb(tmp_path)
    assert crumb["status"] == "failed"
    assert crumb["profile"]["samples"] == "profile/samples.ndjson"
    stage = tmp_path / "out/oven/testdev/mainline/prepare"
    assert (stage / "profile/samples.ndjson").is_file()


def test_补丁无法应用时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, PATCH.replace("-hello", "-nonsense"))
    assert bake(tmp_path) == 1
    assert "补丁应用失败" in capsys.readouterr().err


def test_pantry_哈希不符时终止(tmp_path: Path, capsys) -> None:
    write(tmp_path, "ingredient/kernel/1.0/version.txt", "hello\n")
    write(tmp_path, "pantry/testdev/board.bin", "payload")
    write(
        tmp_path,
        "recipe/testdev/mainline/recipe.yaml",
        RECIPE.replace(
            "  pantry: []",
            "  pantry:\n    - id: board.bin\n      from: partition:vendor\n      hash: sha256:00",
        ),
    )
    assert bake(tmp_path) == 1
    assert "哈希不符" in capsys.readouterr().err


def test_pantry_缺少指纹记录时提示先执行_fetch(tmp_path: Path, capsys) -> None:
    """盘上产物早于步骤指纹，开烤之前就停下来，不拿旧产物继续。"""
    make_pantry(tmp_path, recorded=False)
    assert bake(tmp_path) == 1
    assert "尚无步骤指纹记录，先执行 gloves fetch" in capsys.readouterr().err


def test_pantry_引用输入变化时提示先执行_fetch(tmp_path: Path, capsys) -> None:
    """改了命令步骤引用的文件，prepare 终止；重跑 fetch 之后照常开烤。"""
    make_pantry(tmp_path, recorded=True)
    write(tmp_path, "tools/marker.txt", "two\n")
    assert bake(tmp_path) == 1
    assert "引用输入已变，先执行 gloves fetch" in capsys.readouterr().err

    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/testdev/copy.bin").read_text(encoding="utf-8") == "board\ntwo\n"
    assert bake(tmp_path) == 0


def test_拒绝设备代号充当配方全名(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    code = main(["-r", str(tmp_path), "--color", "never", "bake", "testdev"])
    assert code == 1
    assert "配方名须为 <设备>/<系统> 形式" in capsys.readouterr().err


def test_crumb_原子写入不留临时文件(tmp_path: Path) -> None:
    """写入经临时文件加替换，覆盖后内容完整且目录里没有残留。"""
    path = tmp_path / "stage" / "crumb.json"
    crumb_mod.write_crumb(path, {"schema": 1, "status": "ok"})
    crumb_mod.write_crumb(path, {"schema": 1, "status": "failed", "error": "测试"})

    assert json.loads(path.read_text(encoding="utf-8"))["status"] == "failed"
    assert [entry.name for entry in path.parent.iterdir()] == ["crumb.json"]


def test_半截_crumb_给出可读的终止(tmp_path: Path, capsys) -> None:
    """半截 crumb 要指明原因，JSON 栈回溯不输出给使用者。"""
    make_tree(tmp_path, PATCH)
    assert bake(tmp_path) == 0
    path = tmp_path / "out/oven/testdev/mainline/prepare/crumb.json"
    text = path.read_text(encoding="utf-8")
    path.write_text(text[: len(text) // 2], encoding="utf-8")
    capsys.readouterr()

    assert bake(tmp_path, "--resume") == 1
    assert "内容不完整" in capsys.readouterr().err


def test_可复现时间戳与_uuid_稳定(tmp_path: Path, monkeypatch) -> None:
    """时间戳与 UUID 只由构建上下文决定，不受构建时刻与运行次数影响。"""
    monkeypatch.delenv("SOURCE_DATE_EPOCH", raising=False)
    assert crumb_mod.source_date_epoch() == crumb_mod.REPRO_EPOCH
    assert crumb_mod.repro_env()["SOURCE_DATE_EPOCH"] == str(crumb_mod.REPRO_EPOCH)

    monkeypatch.setenv("SOURCE_DATE_EPOCH", "1700000000")
    assert crumb_mod.source_date_epoch() == 1_700_000_000

    monkeypatch.setenv("SOURCE_DATE_EPOCH", "不是整数")
    with pytest.raises(GlovesError, match="SOURCE_DATE_EPOCH"):
        crumb_mod.source_date_epoch()

    first = crumb_mod.stable_uuid("demo/mainline/rootfs/fs")
    assert first == crumb_mod.stable_uuid("demo/mainline/rootfs/fs")
    assert first != crumb_mod.stable_uuid("demo/mainline/fit/fs")
    assert first[14] == "5"
    assert first[19] in "89ab"


def test_内核构建环境固定(tmp_path: Path, monkeypatch) -> None:
    """UTS_VERSION 的四个来源都取自环境，内核环境要把它们固定下来。"""
    monkeypatch.delenv("KBUILD_BUILD_TIMESTAMP", raising=False)
    monkeypatch.setenv("SOURCE_DATE_EPOCH", "1700000000")
    env = crumb_mod.kernel_env("dby-w09", {"ARCH": "arm64"})
    assert env["KBUILD_BUILD_TIMESTAMP"] == "2023-11-14 22:13:20 UTC"
    assert env["KBUILD_BUILD_VERSION"] == crumb_mod.KERNEL_BUILD_VERSION
    assert env["KBUILD_BUILD_USER"] == crumb_mod.KERNEL_BUILD_USER
    assert env["KBUILD_BUILD_HOST"] == "dby-w09"
    assert env["SOURCE_DATE_EPOCH"] == "1700000000"
    assert env["ARCH"] == "arm64"

    monkeypatch.delenv("SOURCE_DATE_EPOCH", raising=False)
    assert crumb_mod.kernel_env("dby-w09")["KBUILD_BUILD_TIMESTAMP"] == ("1970-01-01 00:00:00 UTC")


def test_源码指纹跟着实现变化(tmp_path: Path, monkeypatch) -> None:
    """改了阶段实现而没升版本号时，工具快照同样变化，--resume 因此无法复用旧产物。"""
    root = tmp_path
    (root / "gloves" / "sub").mkdir(parents=True)
    (root / "oven").mkdir()
    main = root / "gloves" / "cli.py"
    main.write_text("VALUE = 1\n", encoding="utf-8")
    (root / "gloves" / "sub" / "sandbox.sh").write_text("echo 1\n", encoding="utf-8")
    (root / "__pycache__").mkdir()
    (root / "__pycache__" / "cli.pyc").write_bytes(b"bytecode")
    monkeypatch.setattr(crumb_mod, "SOURCE_ROOT", root)

    first = crumb_mod.source_digest()
    assert len(first) == 16
    assert crumb_mod.tools_snapshot()["source"] == first

    main.write_text("VALUE = 2\n", encoding="utf-8")
    assert crumb_mod.source_digest() != first

    before = crumb_mod.source_digest()
    (root / "__pycache__" / "cli.pyc").write_bytes(b"different")
    assert crumb_mod.source_digest() == before


LOCAL_RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: mainline
  libc: glibc
inputs:
  ingredient:
    hal:
      version: "1.0"
      source: local
      path: recipe/testdev/mainline/hal
slices:
  - name: fit
    format: fit
    its: fit.its
"""


def test_local_源码改动后重新展开(tmp_path: Path, capsys) -> None:
    """local 源码就地读取：配方目录那一份改动直接进指纹，ingredient 的旧副本无法覆盖它。"""
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", LOCAL_RECIPE)
    write(tmp_path, "recipe/testdev/mainline/hal/main.c", "a\n")
    assert bake(tmp_path) == 0
    first = stage_crumb(tmp_path)

    expanded = tmp_path / "out/oven/testdev/mainline/prepare/src/hal/1.0/main.c"
    assert expanded.read_text(encoding="utf-8") == "a\n"
    assert not (tmp_path / "ingredient/hal/1.0").exists()
    assert any(item["path"] == "local/hal" for item in first["inputs"])
    capsys.readouterr()

    write(tmp_path, "recipe/testdev/mainline/hal/main.c", "b\n")
    assert bake(tmp_path, "--resume") == 0
    assert expanded.read_text(encoding="utf-8") == "b\n"
    assert stage_crumb(tmp_path)["inputs_digest"] != first["inputs_digest"]
    assert "复用" not in capsys.readouterr().out


def test_local_源码缺失时终止(tmp_path: Path, capsys) -> None:
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", LOCAL_RECIPE)
    assert bake(tmp_path) == 1
    assert "local 源码缺失" in capsys.readouterr().err
