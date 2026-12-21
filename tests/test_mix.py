# SPDX-License-Identifier: GPL-3.0-or-later
"""mix 阶段：真实编译、产物收集、复用与失败留痕。"""

from __future__ import annotations

import gzip
import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest
from support import require

from gloves import place
from gloves.cli import main
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.ui import Ui
from oven import mix

MAKEFILE = "hello: hello.c\n\t$(CC) -o hello hello.c\n"
TWO_STEP_MAKEFILE = (
    "hello: hello.o\n\t$(CC) -o hello hello.o\nhello.o: hello.c\n\t$(CC) -c -o hello.o hello.c\n"
)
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


STAMP_MAKEFILE = (
    "stamp.txt:\n"
    "\t@printf '%s %s %s@%s\\n' \"$(KBUILD_BUILD_TIMESTAMP)\" "
    '"$(KBUILD_BUILD_VERSION)" "$(KBUILD_BUILD_USER)" "$(KBUILD_BUILD_HOST)" > $@\n'
)

STAMP_RECIPE = """schema: 1
device: testdev
system: mainline
hardware:
  kernel_flavor: gki
  libc: glibc
inputs:
  ingredient:
    tool:
      version: "1.0"
      source: git
      ref: v1
      build:
        targets: [stamp.txt]
        outputs:
          - from: stamp.txt
            to: stamp.txt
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


def make_tree(root: Path, source: str = HELLO_C, makefile: str = MAKEFILE) -> Path:
    write(root, "ingredient/tool/1.0/Makefile", makefile)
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
    units = json.loads(
        (tmp_path / "out/oven/testdev/mainline/mix/units.json").read_text(encoding="utf-8")
    )
    assert units["tool"]["elapsed_s"] >= 0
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


def test_引用的文件内容变化时重做(tmp_path: Path, capsys) -> None:
    """build.files 指向的文件改了内容后，单元要重新编译。

    片段、设备树与模块清单在配方里写成路径。只把路径字符串放进指纹时，内容改了单元
    依旧被判为未变，内核与产物继续用上一轮的那份，改一条 Kconfig 片段等于没改。
    """
    make_tree(tmp_path)
    assert bake(tmp_path) == 0
    artifacts = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool"
    assert (artifacts / "marker.txt").read_text(encoding="utf-8") == "from pantry\n"
    capsys.readouterr()

    write(tmp_path, "pantry/testdev/marker.txt", "changed\n")
    assert bake(tmp_path, "--resume") == 0
    assert "复用 ingredient/tool" not in capsys.readouterr().out
    assert (artifacts / "marker.txt").read_text(encoding="utf-8") == "changed\n"


def test_片段注释变化后单元继续复用(tmp_path: Path, capsys) -> None:
    """Kconfig 片段的注释与空行从内容指纹排除，有效内容改动仍触发单元重编。"""
    make_tree(tmp_path)
    recipe = tmp_path / "recipe/testdev/mainline/recipe.yaml"
    recipe.write_text(
        RECIPE.replace(
            "          - from: marker.txt\n            to: marker.txt\n",
            "          - from: marker.txt\n            to: marker.txt\n"
            "          - from: board.fragment\n            to: board.fragment\n",
        ),
        encoding="utf-8",
    )
    fragment = write(tmp_path, "recipe/testdev/mainline/board.fragment", "# 说明\nCONFIG_DEMO=y\n")
    assert bake(tmp_path) == 0
    first = mix_crumb(tmp_path)
    capsys.readouterr()

    fragment.write_text("\nCONFIG_DEMO=y\n# 换成另一段说明\n", encoding="utf-8")
    assert bake(tmp_path, "--resume") == 0
    out = capsys.readouterr().out
    assert "未变化，复用" in out
    assert mix_crumb(tmp_path)["inputs_digest"] == first["inputs_digest"]

    fragment.write_text("# 内容改动\nCONFIG_DEMO=n\n", encoding="utf-8")
    assert bake(tmp_path, "--resume") == 0
    assert "复用 ingredient/tool" not in capsys.readouterr().out
    assert mix_crumb(tmp_path)["inputs_digest"] != first["inputs_digest"]


def test_编译失败时终止并留痕(tmp_path: Path, capsys) -> None:
    make_tree(tmp_path, source="int main(void) { return missing_symbol; }\n")
    assert bake(tmp_path) == 1
    err = capsys.readouterr().err
    assert "编译失败" in err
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


def add_unit(root: Path, name: str, makefile: str) -> None:
    """在配方里加一个单元：产物名与目标名跟单元同名，用例之间互不影响。"""
    write(root, f"ingredient/{name}/1.0/Makefile", makefile)
    write(root, f"ingredient/{name}/1.0/{name}.c", HELLO_C)
    text = (root / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    block = (
        f"    {name}:\n"
        '      version: "1.0"\n'
        "      source: git\n"
        "      ref: v1\n"
        "      build:\n"
        f"        targets: [{name}]\n"
        "        outputs:\n"
        f"          - from: {name}\n"
        f"            to: {name}\n"
    )
    write(
        root,
        "recipe/testdev/mainline/recipe.yaml",
        text.replace("  pantry: []", block + "  pantry: []"),
    )


def test_单元失败后_resume_跳过已完成的单元(tmp_path: Path, capsys) -> None:
    """一个单元失败时，前面做完的单元保持原样（内核一次完整编译要十几分钟）。"""
    make_tree(tmp_path)
    add_unit(
        tmp_path,
        "extra",
        "extra: extra.c\n"
        "\t@if [ ! -f done.flag ]; then touch done.flag; echo boom >&2; exit 1; fi\n"
        "\t$(CC) -o extra extra.c\n",
    )

    assert bake(tmp_path) == 1
    hello = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/hello"
    assert hello.is_file()
    before = hello.stat().st_mtime_ns
    capsys.readouterr()

    assert bake(tmp_path, "--resume") == 0
    out = capsys.readouterr().out
    assert "mix: 复用 ingredient/tool（单元输入未变化）" in out
    assert "mix: 编译 ingredient/extra" in out
    assert hello.stat().st_mtime_ns == before
    assert (tmp_path / "out/oven/testdev/mainline/mix/artifacts/extra/extra").is_file()


def test_单个单元源码变化只重编该单元(tmp_path: Path, capsys) -> None:
    """prepare 的指纹按原料分开：改一个单元的源码不该把别的单元一起重编。"""
    make_tree(tmp_path)
    add_unit(tmp_path, "extra", "extra: extra.c\n\t$(CC) -o extra extra.c\n")
    assert bake(tmp_path) == 0
    hello = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/hello"
    before = hello.stat().st_mtime_ns
    capsys.readouterr()

    write(
        tmp_path,
        "ingredient/extra/1.0/extra.c",
        HELLO_C.replace("hello from mix", "hello again"),
    )
    assert bake(tmp_path, "--resume") == 0
    out = capsys.readouterr().out
    assert "mix: 复用 ingredient/tool（单元输入未变化）" in out
    assert "mix: 编译 ingredient/extra" in out
    assert hello.stat().st_mtime_ns == before
    extra = tmp_path / "out/oven/testdev/mainline/mix/artifacts/extra/extra"
    result = subprocess.run([str(extra)], capture_output=True, text=True, check=True)
    assert result.stdout == "hello again\n"


def test_编译缓存按单元共用一份(tmp_path: Path) -> None:
    """ccache 以伪装目录运行：链接名就是编译器名，各单元与配方共用一份缓存。"""
    tool_bin = tmp_path / "bin"
    tool_bin.mkdir()
    ccache = tool_bin / "ccache"
    ccache.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
    ccache.chmod(0o755)
    layout = Layout(tmp_path)
    env = {"PATH": str(tool_bin), "CCACHE_MAXSIZE": "1G"}

    got = mix._ccache_env(layout, "aarch64-linux-gnu-", env, Ui("never"))
    bin_dir = layout.cache / "ccache-bin"
    assert got["PATH"].split(os.pathsep)[0] == str(bin_dir)
    assert got["CCACHE_DIR"] == str(layout.cache / "ccache")
    conf = (layout.cache / "ccache/ccache.conf").read_text(encoding="utf-8")
    assert "max_size = 20G" in conf
    assert "compression = true" in conf
    assert got.get("CCACHE_MAXSIZE") == "1G"
    assert "CCACHE_COMPRESS" not in got
    for name in ("cc", "clang", "aarch64-linux-gnu-gcc"):
        link = bin_dir / name
        assert link.is_symlink()
        assert link.resolve() == ccache.resolve()

    (layout.cache / "ccache/ccache.conf").write_text("max_size = 1G\n", encoding="utf-8")
    again = mix._ccache_env(layout, "aarch64-linux-gnu-", env, Ui("never"))
    assert again["PATH"] == got["PATH"]
    assert (layout.cache / "ccache/ccache.conf").read_text(encoding="utf-8") == "max_size = 1G\n"


def test_声明编译缓存但宿主没有_ccache_时终止(tmp_path: Path) -> None:
    """build.cache 是声明出来的：宿主装不上 ccache 时判定为配置错误并终止。"""
    empty = tmp_path / "empty"
    empty.mkdir()
    with pytest.raises(GlovesError, match="ccache"):
        mix._ccache_env(Layout(tmp_path), "", {"PATH": str(empty)}, Ui("never"))


def test_配方声明后才用编译缓存(tmp_path: Path, capsys) -> None:
    """build.cache 缺省关闭；开启时 crumb 里写入开关、目录与命中数。"""
    require("cp", "make", "cc", "ccache")
    make_tree(tmp_path, makefile=TWO_STEP_MAKEFILE)
    assert bake(tmp_path) == 0
    assert not (tmp_path / "cache/ccache").exists()
    assert "cache" not in mix_crumb(tmp_path)
    capsys.readouterr()

    text = (tmp_path / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace("        targets: [hello]", "        cache: true\n        targets: [hello]")
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)
    write(
        tmp_path,
        "ingredient/tool/1.0/hello.c",
        HELLO_C.replace("hello from mix", "hello with cache"),
    )
    assert bake(tmp_path, "--resume") == 0
    assert (tmp_path / "cache/ccache-bin/clang").is_symlink()
    crumb = mix_crumb(tmp_path)
    assert crumb["cache"]["units"] == ["tool"]
    assert crumb["cache"]["dir"] == "cache/ccache"
    assert crumb["cache"]["misses"] >= 1
    assert "编译缓存 命中" in capsys.readouterr().out

    shutil.rmtree(tmp_path / "out/oven/testdev/mainline/mix/build/tool")
    assert bake(tmp_path) == 0
    assert mix_crumb(tmp_path)["cache"]["hits"] >= 1

    assert bake(tmp_path, "--no-cache") == 0
    assert mix_crumb(tmp_path)["cache"]["skipped"] == "--no-cache"


def test_模块清单缺失时终止(tmp_path: Path, capsys) -> None:
    """模块清单按配方目录解析，缺失时在编译开始前终止。"""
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
    """缺外部工具是系统抛出的 OSError，同样要写失败 crumb，栈回溯不输出给使用者。"""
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


def test_内核构建环境固定_uts_版本串(tmp_path: Path, monkeypatch) -> None:
    """UTS_VERSION 取自 KBUILD_BUILD_*，这些变量由 mix 固定，否则每次重编都换一份字节。"""
    monkeypatch.delenv("SOURCE_DATE_EPOCH", raising=False)
    monkeypatch.delenv("KBUILD_BUILD_TIMESTAMP", raising=False)
    write(tmp_path, "ingredient/tool/1.0/Makefile", STAMP_MAKEFILE)
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", STAMP_RECIPE)
    assert bake(tmp_path) == 0

    stamp = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/stamp.txt"
    assert stamp.read_text(encoding="utf-8").strip() == (
        "1970-01-01 00:00:00 UTC 1 strayloaf@testdev"
    )


def test_复用构建树时覆盖只读文件(tmp_path: Path) -> None:
    """复用的构建树里 git 的 pack 是 0444，cp 不带 -f 时第二次铺设会 EACCES。"""
    source = tmp_path / "src"
    (source / "objects").mkdir(parents=True)
    pack = source / "objects/pack.pack"
    pack.write_bytes(b"pack")
    pack.chmod(0o444)
    target = tmp_path / "dst"
    place.place_tree(source, target)
    place.place_tree(source, target)
    assert (target / "objects/pack.pack").read_bytes() == b"pack"


SCRIPT = """#!/bin/bash
set -euo pipefail
out=$1
{
	printf 'args=%s\\n' "$*"
	printf 'epoch=%s\\n' "${SOURCE_DATE_EPOCH:-unset}"
	printf 'probe=%s\\n' "${STRAYLOAF_SCRIPT_PROBE:-unset}"
} > "$out"
"""

SCRIPT_RECIPE = """schema: 1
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
        script: tools/host/test-build.sh
        args: [result.txt, marker]
        outputs:
          - from: result.txt
            to: result.txt
  pantry: []
slices:
  - name: fit
    format: fit
    its: fit.its
"""


def make_script_tree(root: Path, script: str = SCRIPT) -> Path:
    write(root, "ingredient/tool/1.0/README.md", "source\n")
    write(root, "tools/host/test-build.sh", script)
    write(root, "recipe/testdev/mainline/recipe.yaml", SCRIPT_RECIPE)
    return root


def test_脚本后端执行并收集产物(tmp_path: Path) -> None:
    """build.script 在铺好的源码树里执行，参数原样转给脚本，产物走同一个收集流程。"""
    require("bash", "cp")
    make_script_tree(tmp_path)
    assert bake(tmp_path) == 0

    artifact = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/result.txt"
    text = artifact.read_text(encoding="utf-8")
    assert "args=result.txt marker" in text
    assert "epoch=0" in text

    log = tmp_path / "out/oven/testdev/mainline/mix/log/tool.log"
    assert log.read_text(encoding="utf-8").startswith("$ bash ")
    assert "test-build.sh result.txt marker" in log.read_text(encoding="utf-8")

    crumb = mix_crumb(tmp_path)
    assert [item["path"] for item in crumb["artifacts"]] == ["artifacts/tool/result.txt"]


def test_脚本看得见调用方的环境(tmp_path: Path, monkeypatch) -> None:
    """构建脚本是普通的 shell 程序：调用方定下的变量在它里面继续可见。"""
    require("bash", "cp")
    make_script_tree(tmp_path)
    monkeypatch.setenv("STRAYLOAF_SCRIPT_PROBE", "seen")
    assert bake(tmp_path) == 0

    text = (tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/result.txt").read_text(
        encoding="utf-8"
    )
    assert "probe=seen" in text
    assert "epoch=0" in text


def test_脚本内容变化时单元失效(tmp_path: Path, capsys) -> None:
    """改脚本内容要让单元与阶段指纹都变，否则旧产物会跟着新脚本一起复用。"""
    require("bash", "cp")
    make_script_tree(tmp_path)
    assert bake(tmp_path) == 0
    first = mix_crumb(tmp_path)
    artifact = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/result.txt"
    assert "args=result.txt marker" in artifact.read_text(encoding="utf-8")
    capsys.readouterr()

    write(tmp_path, "tools/host/test-build.sh", SCRIPT.replace("args=%s", "changed=%s"))
    assert bake(tmp_path, "--resume") == 0

    assert "复用 ingredient/tool" not in capsys.readouterr().out
    assert "changed=result.txt marker" in artifact.read_text(encoding="utf-8")
    assert mix_crumb(tmp_path)["inputs_digest"] != first["inputs_digest"]


def test_脚本按配方目录优先解析(tmp_path: Path) -> None:
    """配方自带脚本时就近使用，仓库根的同名脚本只在配方目录没有时才生效。"""
    require("bash", "cp")
    make_script_tree(tmp_path)
    write(
        tmp_path,
        "recipe/testdev/mainline/tools/host/test-build.sh",
        SCRIPT.replace("args=%s", "local=%s"),
    )
    assert bake(tmp_path) == 0

    artifact = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/result.txt"
    assert "local=result.txt marker" in artifact.read_text(encoding="utf-8")


def test_脚本失败时终止并留痕(tmp_path: Path, capsys) -> None:
    """脚本非零退出时带日志尾部终止，失败信息进 crumb。"""
    require("bash", "cp")
    make_script_tree(tmp_path, "#!/bin/bash\necho boom-script >&2\nexit 3\n")
    assert bake(tmp_path) == 1

    err = capsys.readouterr().err
    assert "构建脚本失败" in err
    assert "boom-script" in err
    crumb = mix_crumb(tmp_path)
    assert crumb["status"] == "failed"
    assert "构建脚本失败" in crumb["error"]


def test_dkms_单元排在提供模块头的内核之后() -> None:
    """树外包对着内核单元的构建树编译，顺序反过来模块头版本对不上。"""
    units = {
        "dkms-panel": {"dkms": {"kernel": "kernel"}},
        "userspace": {},
        "kernel": {"env": {"ARCH": "arm64"}},
    }
    assert list(mix._ordered(units)) == ["kernel", "dkms-panel", "userspace"]


def test_构建单元互相引用时终止() -> None:
    units = {
        "first": {"dkms": {"kernel": "second"}},
        "second": {"dkms": {"kernel": "first"}},
    }
    with pytest.raises(RecipeError, match="互相引用"):
        mix._ordered(units)


def test_profile_环境覆盖构建身份(tmp_path: Path) -> None:
    """profile 的 env 覆盖 crumb.kernel_env 的默认构建者与主机。"""
    require("cp", "make", "cc")
    write(tmp_path, "ingredient/tool/1.0/Makefile", STAMP_MAKEFILE)
    text = STAMP_RECIPE + (
        "profiles:\n"
        "  dev: {env: {KBUILD_BUILD_USER: CoWave-Fall, KBUILD_BUILD_HOST: StrayLoaf}}\n"
        "  release: {env: {KBUILD_BUILD_USER: DBY-W09, KBUILD_BUILD_HOST: StrayLoaf}}\n"
    )
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)
    assert bake(tmp_path, "--profile", "release") == 0
    stamp = tmp_path / "out/oven/testdev/mainline/mix/artifacts/tool/stamp.txt"
    assert stamp.read_text(encoding="utf-8").strip().endswith("DBY-W09@StrayLoaf")


def test_profile_环境与构建记录写入_crumb(tmp_path: Path) -> None:
    make_tree(tmp_path)
    os.chmod(tmp_path / "pantry/testdev", 0o700)
    keys = tmp_path / "pantry/testdev/keys/cowave-fall"
    keys.mkdir(parents=True)
    os.chmod(keys, 0o700)
    key = keys / "kernel-signing.pem"
    key.write_text("key body\n", encoding="utf-8")
    os.chmod(key, 0o600)
    (keys / "kernel-signing.x509").write_text("cert body\n", encoding="utf-8")
    text = (tmp_path / "recipe/testdev/mainline/recipe.yaml").read_text(encoding="utf-8")
    text = text.replace(
        "        targets: [hello]\n",
        "        signing_key: pantry:keys/cowave-fall/kernel-signing.pem\n"
        "        targets: [hello]\n",
    )
    text += (
        "profiles:\n"
        "  dev: {env: {KBUILD_BUILD_USER: CoWave-Fall, KBUILD_BUILD_HOST: StrayLoaf}}\n"
        "  release: {env: {KBUILD_BUILD_USER: DBY-W09, KBUILD_BUILD_HOST: StrayLoaf}}\n"
    )
    write(tmp_path, "recipe/testdev/mainline/recipe.yaml", text)
    assert bake(tmp_path, "--profile", "release") == 0
    crumb = mix_crumb(tmp_path)
    assert crumb["build"]["profile"] == "release"
    assert crumb["build"]["identity"] == "DBY-W09@StrayLoaf"
    assert crumb["build"]["signing_key"]["certificate_sha256"]

    before = crumb["inputs_digest"]
    (keys / "kernel-signing.x509").write_text("changed cert\n", encoding="utf-8")
    assert bake(tmp_path, "--profile", "release", "--resume") == 0
    assert mix_crumb(tmp_path)["inputs_digest"] != before
