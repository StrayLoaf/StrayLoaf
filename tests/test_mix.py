# SPDX-License-Identifier: GPL-3.0-or-later
"""mix 阶段：真实编译、产物收集、复用与失败留痕。"""

from __future__ import annotations

import gzip
import json
import subprocess
from pathlib import Path

from support import require

from gloves.cli import main

MAKEFILE = "hello: hello.c\n\t$(CC) -o hello hello.c\n"
HELLO_C = """#include <stdio.h>

int main(void) {
    printf("hello from mix\\n");
    return 0;
}
"""

RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: mainline
  libc: glibc
inputs:
  ingredient:
    tool:
      version: "1.0"
      source: git
      ref: v1
      build:
        files:
          - from: marker.txt
            to: marker.txt
        targets: [hello]
        outputs:
          - from: hello
            to: hello
          - from: hello
            to: hello.gz
            gzip: true
          - from: marker.txt
            to: marker.txt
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


def make_tree(root: Path, source: str = HELLO_C) -> Path:
    write(root, "ingredient/tool/1.0/Makefile", MAKEFILE)
    write(root, "ingredient/tool/1.0/hello.c", source)
    write(root, "pantry/testdev/marker.txt", "from pantry\n")
    write(root, "recipe/testdev/mainline/recipe.yaml", RECIPE)
    return root


def bake(root: Path, *extra: str) -> int:
    require("cp", "make", "cc")
    argv = [
        "-r",
        str(root),
        "--color",
        "never",
        "bake",
        "testdev/mainline",
        "--stage",
        "mix",
    ]
    return main([*argv, *extra])


def mix_crumb(root: Path) -> dict:
    path = root / "out" / "oven" / "testdev" / "mainline" / "mix" / "crumb.json"
    return json.loads(path.read_text(encoding="utf-8"))


def test_mix_编译并收集产物(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0

    artifacts = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool"
    binary = artifacts / "hello"
    assert binary.is_file()
    result = subprocess.run([str(binary)], capture_output=True, text=True, check=True)
    assert result.stdout == "hello from mix\n"

    assert gzip.decompress((artifacts / "hello.gz").read_bytes()) == binary.read_bytes()
    assert (artifacts / "marker.txt").read_text(encoding="utf-8") == "from pantry\n"

    crumb = mix_crumb(tmp_path)
    assert crumb["stage"] == "mix"
    assert crumb["status"] == "ok"
    assert crumb["jobs"] >= 1
    assert {item["path"].split("/")[-1] for item in crumb["artifacts"]} == {
        "hello",
        "hello.gz",
        "marker.txt",
    }
    assert all(len(item["sha256"]) == 64 for item in crumb["artifacts"])
    assert "编译 ingredient/tool/1.0" in capsys.readouterr().out


def test_mix_复用时不重做(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    before = mix_crumb(tmp_path)
    capsys.readouterr()

    assert bake(tmp_path, "--resume") == 0
    assert "mix: 输入与工具链未变化，复用" in capsys.readouterr().out
    assert mix_crumb(tmp_path) == before


def test_源码变化时重做(tmp_path: Path) -> None:
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    first = mix_crumb(tmp_path)

    write(tmp_path, "ingredient/tool/1.0/hello.c", HELLO_C.replace("hello from mix", "hello again"))
    assert bake(tmp_path, "--resume") == 0

    binary = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/hello"
    result = subprocess.run([str(binary)], capture_output=True, text=True, check=True)
    assert result.stdout == "hello again\n"
    assert mix_crumb(tmp_path)["inputs_digest"] != first["inputs_digest"]


def test_编译失败时终止并留痕(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, source="int main(void) { return missing_symbol; }\n")
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "编译失败" in err
    # 失败提示带回来日志尾部，源文件里的缺失符号会出现在里面
    assert "missing_symbol" in err
    crumb = mix_crumb(tmp_path)
    assert crumb["status"] == "failed"
    assert "编译失败" in crumb["error"]
    log = tmp_path / "out/oven/testdev/mainline/mix/log/tool.log"
    text = log.read_text(encoding="utf-8")
    assert text.startswith("$ make hello")
    assert "missing_symbol" in text


def test_交叉编译器缺失时终止(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path)
    toolchain = "  pantry: []\n  toolchain:\n    cross: not-a-real-toolchain-"
    write(
        tmp_path,
        "recipe/testdev/mainline/recipe.yaml",
        RECIPE.replace("  pantry: []", toolchain),
    )
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    # 交叉编译器属于宿主依赖，开烤前的依赖核对先手终止，不再等到 mix 阶段
    assert "宿主依赖缺失" in err
    assert "not-a-real-toolchain-gcc" in err


def test_片段合并要求内核树自带脚本(tmp_path: Path, capsys) -> None:
    """片段合并经内核树的 merge_config.sh 完成。"""
    make_tree(tmp_path)
    write(tmp_path, "recipe/testdev/mainline/board.fragment", "CONFIG_FOO=y\n")
    text = (tmp_path / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace(
        "        targets: [hello]", "        fragments: [board.fragment]\n        targets: [hello]"
    )
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)

    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "build.fragments 无从合并" in err
    assert "merge_config.sh" in err


def test_模块清单缺失时终止(tmp_path: Path, capsys) -> None:
    """模块清单按配方目录解析，缺失时在编译开始前就拦住。"""
    make_tree(tmp_path)
    text = (tmp_path / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace(
        "        targets: [hello]",
        "        targets: [hello]\n        modules:\n          list: modules.list",
    )
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)

    assert bake(tmp_path) == 1
    assert "文件缺失: modules.list" in capsys.readouterr().err


def test_外部工具缺失时留痕并给单行提示(tmp_path: Path, capsys) -> None:
    """缺外部工具是系统抛出的 OSError，同样要写失败 crumb，且不把栈回溯喷给使用者。"""
    make_tree(tmp_path)
    text = (tmp_path / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace(
        "        targets: [hello]",
        "        make: not-a-real-make-tool\n        targets: [hello]",
    )
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)

    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "缺少外部组件: not-a-real-make-tool" in err
    assert "Traceback" not in err

    crumb = mix_crumb(tmp_path)
    assert crumb["status"] == "failed"
    assert "not-a-real-make-tool" in crumb["error"]
