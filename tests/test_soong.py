# SPDX-License-Identifier: GPL-3.0-or-later
"""soong 构建单元：字段校验与真机外的一次真实编译。"""

from __future__ import annotations

import os
import shutil
from pathlib import Path

import pytest
from support import missing

from gloves.cli import main
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import load_recipe
from gloves.ui import Ui
from oven import prebuilt, soong

AOSP = Path(os.environ.get("STRAYLOAF_AOSP_TREE", "/mnt/aosp"))
SOURCE = Path(__file__).parents[1] / "recipe/dby-w09/aosp16/shared/hals/lights"

HEAD = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  ingredient:
    lights:
      version: "1"
      source: prebuilt
      prebuilt: "pantry:lights-hal"
      build:
        soong:
@BLOCK@
slices: []
"""


def write_recipe(root: Path, block: str) -> Path:
    path = root / "recipe/demo/gki/recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(HEAD.replace("@BLOCK@", block), encoding="utf-8")
    return path


def soong_of(root: Path) -> dict:
    return soong.declared(load_recipe(Layout.discover(str(root)), "demo/gki"))["lights"]


def test_整树分析跳过树里的包装脚本(tmp_path: Path) -> None:
    """有包装脚本时读真实二进制。"""
    binary_dir = tmp_path / soong.HOST_BIN
    binary_dir.mkdir(parents=True)
    wrapper = binary_dir / "soong_build"
    script = "#!/bin/sh\nexec env GOMEMLIMIT=12GiB soong_build.real\n"
    wrapper.write_text(script, encoding="utf-8")
    assert soong._soong_build(tmp_path) == wrapper
    real = binary_dir / "soong_build.real"
    real.write_bytes(b"\x7fELF")
    assert soong._soong_build(tmp_path) == real


def test_缺少_soong_build_时终止(tmp_path: Path) -> None:
    with pytest.raises(GlovesError, match="soong_build"):
        soong._soong_build(tmp_path)


def test_变量文件里的落点决定_out_形式(tmp_path: Path) -> None:
    """--out 与落点一相对一绝对时 soong 在 filepath.Rel 上 panic，路径形式跟随变量文件。"""
    path = tmp_path / soong.SOONG_VARIABLES
    path.parent.mkdir(parents=True)
    path.write_text(
        '{"CompatibilityTestcases": {"csuite": {"OutDir": "/mnt/aosp/out/csuite"}}}',
        encoding="utf-8",
    )
    assert soong._out_is_absolute(tmp_path)
    path.write_text(
        '{"CompatibilityTestcases": {"csuite": {"OutDir": "out/csuite"}}}',
        encoding="utf-8",
    )
    assert not soong._out_is_absolute(tmp_path)
    # 没有落点就没有 Rel 可算，按绝对形式
    path.write_text("{}", encoding="utf-8")
    assert soong._out_is_absolute(tmp_path)


def test_缺少变量文件时终止(tmp_path: Path) -> None:
    with pytest.raises(GlovesError, match="变量文件"):
        soong._out_is_absolute(tmp_path)


STAGE = "device/strayloaf/dby-w09/hals/lights"
MODULE = "android.hardware.lights-service.dby"


def fake_tree(root: Path, entries: list[tuple[str, str]], suffix: str = "") -> None:
    """一棵只含 ninja 分片与暂存目录的假树，用来测目标查找的范围。"""
    shard = root / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True, exist_ok=True)
    lines = []
    for stage, name in entries:
        variant = "android_vendor_arm64_armv8-a"
        target = f"out/soong/.intermediates/{stage}/{name}/{variant}/{name}{suffix}"
        lines.append(f"build {target}: CXX {stage}")
        blueprint = root / stage / "Android.bp"
        blueprint.parent.mkdir(parents=True, exist_ok=True)
        if not blueprint.is_file():
            blueprint.write_text(f'cc_library {{\n    name: "{name}",\n}}\n', encoding="utf-8")
    shard.write_text("\n".join(lines) + "\n", encoding="utf-8")


def test_阶段目录的模块只认本目录目标(tmp_path: Path) -> None:
    """同一份源码曾铺在另一个暂存路径时，不限范围会挑到旧目标。"""
    fake_tree(tmp_path, [("device/other/hals/lights", MODULE)])
    blueprint = tmp_path / STAGE / "Android.bp"
    blueprint.parent.mkdir(parents=True)
    blueprint.write_text(f'cc_binary {{\n    name: "{MODULE}",\n}}\n', encoding="utf-8")
    local = soong._stage_modules(tmp_path, STAGE)
    assert local == {MODULE}
    found, missing = soong._find_targets(tmp_path, {MODULE: "bin/hw/x"}, STAGE, local)
    assert not found and missing == {MODULE}

    # 分片里出现阶段目录自己的目标之后能选出来
    fake_tree(tmp_path, [(STAGE, MODULE)])
    found, missing = soong._find_targets(tmp_path, {MODULE: "bin/hw/x"}, STAGE, local)
    assert set(found) == {MODULE} and not missing
    assert f"/{STAGE}/" in found[MODULE]


def test_树内公共模块在整棵树里找(tmp_path: Path) -> None:
    """AIDL 一类模块不在暂存目录里，限定范围会让它永远找不到。"""
    name = "android.hardware.light-V2-ndk"
    fake_tree(tmp_path, [("hardware/interfaces/light/aidl", name)], suffix=".so")
    found, missing = soong._find_targets(tmp_path, {name: "lib64/x.so"}, STAGE, set())
    assert set(found) == {name} and not missing


def fake_shard(root: Path, targets: list[str]) -> None:
    """写一个只含构建目标的分片，目标路径相对树根。"""
    shard = root / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True, exist_ok=True)
    shard.write_text("".join(f"build {t}: CXX x\n" for t in targets), encoding="utf-8")


def variant_target(module: str, variant: str, suffix: str = ".so") -> str:
    """按 soong 的目录布局拼出一个模块变体的构建目标。"""
    path = f"frameworks/av/media/module/{module}"
    return f"out/soong/.intermediates/{path}/{module}/{variant}/{module}{suffix}"


def test_落点位数决定挑哪个变体(tmp_path: Path) -> None:
    """lib64 里放 32 位库时，动态链接器会以「32-bit instead of 64-bit」拒绝加载。"""
    module = "libstagefright_foundation"
    fake_shard(
        tmp_path,
        [
            variant_target(module, "android_arm_armv8-a_shared_cfi"),
            variant_target(module, "android_arm64_armv8-a_shared_cfi"),
            variant_target(module, "android_vendor_arm_armv8-a_shared_cfi"),
            variant_target(module, "android_vendor_arm64_armv8-a_shared_cfi"),
            variant_target(module, "android_vendor_arm64_armv8-a_shared_fuzzer"),
            variant_target(module, "android_vendor_arm64_armv8-a_shared_cfi_apex10000"),
        ],
    )
    found, missing = soong._find_targets(tmp_path, {module: "lib64/x.so"}, None, set())
    assert not missing
    assert found[module].endswith(f"/android_vendor_arm64_armv8-a_shared_cfi/{module}.so")

    found, missing = soong._find_targets(tmp_path, {module: "lib/x.so"}, None, set())
    assert not missing
    assert found[module].endswith(f"/android_vendor_arm_armv8-a_shared_cfi/{module}.so")


def test_目标排在截断之后仍能挑到(tmp_path: Path) -> None:
    """分片里同名变体一多，按行截断会让正确的目标根本进不了候选。"""
    module = "libstagefright_foundation"
    decoys = [variant_target(module, f"android_arm_armv8-a_shared_cfi{i}") for i in range(24)]
    correct = variant_target(module, "android_vendor_arm64_armv8-a_shared_cfi")
    fake_shard(tmp_path, [*decoys, correct])
    found, missing = soong._find_targets(tmp_path, {module: "lib64/x.so"}, None, set())
    assert not missing
    assert found[module].endswith(f"/android_vendor_arm64_armv8-a_shared_cfi/{module}.so")


def write_variables(root: Path, out_dir: str) -> None:
    """写一份只含落点的 soong 变量文件，决定整树分析用哪种路径形式。"""
    path = root / soong.SOONG_VARIABLES
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        '{"CompatibilityTestcases": {"csuite": {"OutDir": "' + out_dir + '"}}}',
        encoding="utf-8",
    )


def test_绝对图里的目标带树根前缀(tmp_path: Path) -> None:
    """绝对 --out 时图里的目标是绝对路径，相对目标会被 ninja 报 unknown target。"""
    name = "android.hardware.audio.service.dby"
    write_variables(tmp_path, "/mnt/aosp/out/host/linux-x86/csuite/android-csuite/testcases")
    relative = f"out/soong/.intermediates/{STAGE}/{name}/android_vendor_arm64_armv8-a/{name}"
    fake_shard(tmp_path, [relative])
    found, missing = soong._find_targets(tmp_path, {name: "bin/hw/x"}, None, set())
    assert not missing
    assert found[name] == f"{tmp_path}/{relative}"


def test_相对图里的目标去掉树根前缀(tmp_path: Path) -> None:
    """相对 --out 时图里写相对路径，带树根前缀的目标同样要归一到相对形式。"""
    name = "android.hardware.audio.service.dby"
    write_variables(tmp_path, "out/host/linux-x86/csuite/android-csuite/testcases")
    relative = f"out/soong/.intermediates/{STAGE}/{name}/android_vendor_arm64_armv8-a/{name}"
    fake_shard(tmp_path, [f"{tmp_path}/{relative}"])
    found, missing = soong._find_targets(tmp_path, {name: "bin/hw/x"}, None, set())
    assert not missing
    assert found[name] == relative


def test_报错里的缺件一次全取出() -> None:
    """ninja 一次能报出多条缺件，逐条补会让整批依赖重编好几遍。"""
    output = (
        "ninja: error: '/mnt/aosp/out/host/linux-x86/bin/aconfig', needed by 'a', "
        "missing and no known rule to make it\n"
        "ninja: error: '/mnt/aosp/out/host/linux-x86/bin/rustc_wrapper', needed by 'b', "
        "missing and no known rule to make it\n"
        "ninja: error: '/mnt/aosp/out/host/linux-x86/bin/aconfig', needed by 'c', "
        "missing and no known rule to make it\n"
    )
    assert soong._missing_tools(output) == [
        "/mnt/aosp/out/host/linux-x86/bin/aconfig",
        "/mnt/aosp/out/host/linux-x86/bin/rustc_wrapper",
    ]
    assert soong._missing_tools("ninja: error: unknown target 'x'") == []


def test_装_host_工具时补可执行位(tmp_path: Path) -> None:
    """copyfile 不保留权限位，缺了它 ninja 会报「权限不够」。"""
    origin = tmp_path / "out/soong/.intermediates/x/tool"
    origin.parent.mkdir(parents=True)
    origin.write_text("#!/bin/sh\n", encoding="utf-8")
    soong._install_tool(tmp_path, "out/soong/.intermediates/x/tool", "out/host/linux-x86/bin/tool")
    destination = tmp_path / "out/host/linux-x86/bin/tool"
    assert destination.read_text(encoding="utf-8") == "#!/bin/sh\n"
    assert destination.stat().st_mode & 0o111
    # phony 目标没有中间产物，源与落点是同一个文件，不能拷自身
    soong._install_tool(tmp_path, "out/host/linux-x86/bin/tool", "out/host/linux-x86/bin/tool")


def test_折行的_build_语句也能找到_host_工具(tmp_path: Path) -> None:
    """soong 把带输出的规则写成 ``build $`` 加一行目标，按行首搜就漏掉了。"""
    shard = tmp_path / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True)
    target = (
        f"{tmp_path}/out/soong/.intermediates/build/soong/scripts/rustc_wrapper"
        "/linux_glibc_x86_64/rustc_wrapper"
    )
    shard.write_text(
        "build $\n"
        f"        {target}: $\n"
        "        g.android.CpExecutable build/soong/scripts/rustc_wrapper.sh\n",
        encoding="utf-8",
    )
    assert soong._tool_spec(tmp_path, "rustc_wrapper") == ("fragment", target)


def test_bootstrap_里的_host_工具能找到(tmp_path: Path) -> None:
    """bootstrap 的规则写成 ``build <树根>/bin/<工具>:``，子串比较不能转义空格。"""
    tree = tmp_path / "aosp"
    tree.mkdir()
    boot = tree / soong.BOOT_NINJA
    boot.parent.mkdir(parents=True)
    # 主图存在时搜索只扫主图与分片，bootstrap 的规则要单独识别
    (boot.parent / "build.aosp_arm64.ninja").write_text("# 空的主图\n", encoding="utf-8")
    boot.write_text(
        f"build {tree}/out/host/linux-x86/bin/dep_fixer: g.bootstrap.cp "
        f"{tree}/out/host/linux-x86/bin/go/dep_fixer/pkg/dep_fixer\n",
        encoding="utf-8",
    )
    assert soong._tool_spec(tree, "dep_fixer") == (
        "bootstrap",
        f"{tree}/out/host/linux-x86/bin/dep_fixer",
    )


JAR = "out/soong/.intermediates/system/tools/xsdc/xsdc/linux_glibc_common/combined/xsdc.jar"


def test_java_工具按_jar_装进_bin_与_framework(tmp_path: Path) -> None:
    """java_binary_host 在跳过 kati 时没有安装规则，启动脚本与 jar 要按 soong 的落点自行放置。"""
    jar = tmp_path / JAR
    jar.parent.mkdir(parents=True)
    jar.write_bytes(b"jar")
    wrapper = tmp_path / "build/soong/scripts/jar-wrapper.sh"
    wrapper.parent.mkdir(parents=True)
    wrapper.write_text("#!/bin/bash\nexec java -jar $0.jar\n", encoding="utf-8")

    soong._install_jar_tool(tmp_path, JAR, "xsdc")
    binary = tmp_path / soong.HOST_BIN / "xsdc"
    assert binary.stat().st_mode & 0o111
    assert binary.read_text(encoding="utf-8").startswith("#!/bin/bash")
    framework = tmp_path / "out/host/linux-x86/framework/xsdc.jar"
    assert framework.read_bytes() == b"jar"


def test_java_工具的规则按_jarbin_返回(tmp_path: Path) -> None:
    """java_binary_host 只产出 combined 下的 jar，没有 bin/ 安装规则。"""
    tree = tmp_path / "aosp"
    shard = tree / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True)
    (shard.parent / "build.aosp_arm64.ninja").write_text("# 空的主图\n", encoding="utf-8")
    jar = f"{tree}/{JAR}"
    shard.write_text(
        f"build $\n        {jar}: $\n        g.java.combineJar\n",
        encoding="utf-8",
    )
    assert soong._tool_spec(tree, "xsdc") == ("jarbin", jar)


def test_host_库按缺失清单找规则(tmp_path: Path) -> None:
    """跳过 kati 时工具的 RUNPATH 目录里没有依赖库，靠 ldd 与分片规则补齐。"""
    shard = tmp_path / "out/soong/build.aosp_arm64.0.ninja"
    shard.parent.mkdir(parents=True)
    (shard.parent / "build.aosp_arm64.ninja").write_text("# 空的主图\n", encoding="utf-8")
    lib = "libprotobuf-cpp-full.so"
    target = (
        f"{tmp_path}/out/soong/.intermediates/external/protobuf/"
        f"libprotobuf-cpp-full/linux_glibc_x86_64_shared/{lib}"
    )
    shard.write_text(f"build {target}: CXX x\n", encoding="utf-8")
    assert soong._lib_spec(tmp_path, lib) == target
    assert soong._lib_spec(tmp_path, "libnothere.so") is None


def test_脚本文本不算动态依赖(tmp_path: Path) -> None:
    """rustc_wrapper 一类是 shell 脚本，ldd 不适用。"""
    script = tmp_path / "wrapper.sh"
    script.write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
    script.chmod(0o755)
    assert soong._missing_libs(script) == []


def test_模块清单补齐并剔除失效条目(tmp_path: Path) -> None:
    listing = tmp_path / "out/.module_paths/Android.bp.list"
    listing.parent.mkdir(parents=True)
    keep = tmp_path / "device/other/Android.bp"
    keep.parent.mkdir(parents=True)
    keep.write_text("cc_library {}", encoding="utf-8")
    # 末行不带换行符时补一个，条目之间不粘连；第二条指向已移走的文件
    listing.write_text("device/other/Android.bp\ndevice/gone/Android.bp", encoding="utf-8")
    nested = tmp_path / STAGE / "hal/Android.bp"
    nested.parent.mkdir(parents=True)
    nested.write_text("cc_library {}", encoding="utf-8")
    top = tmp_path / STAGE / "Android.bp"
    top.write_text("cc_binary {}", encoding="utf-8")
    soong._sync_bp_list(tmp_path, STAGE, Ui(color="never", quiet=True))
    lines = listing.read_text(encoding="utf-8").splitlines()
    assert lines == ["device/other/Android.bp", f"{STAGE}/Android.bp", f"{STAGE}/hal/Android.bp"]


def test_模块表必填(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          stage: device/loaf/x")
    with pytest.raises(RecipeError, match="modules"):
        soong_of(tmp_path)


def test_落点不得越出树外(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          modules: [{name: a, to: ../escape}]",
    )
    with pytest.raises(RecipeError, match="AOSP 树内"):
        soong_of(tmp_path)


def test_源码映射需要_stage(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          sources: [{from: ., to: .}]\n          modules: [{name: a, to: bin/hw/a}]",
    )
    with pytest.raises(RecipeError, match="stage"):
        soong_of(tmp_path)


def test_准备步骤须为_argv_列表(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          prepare: [make proto]\n          modules: [{name: a, to: bin/hw/a}]",
    )
    with pytest.raises(RecipeError, match="prepare"):
        soong_of(tmp_path)


def test_模块重复时终止(tmp_path: Path) -> None:
    write_recipe(
        tmp_path,
        "          modules:\n"
        "            - {name: a, to: bin/hw/a}\n"
        "            - {name: a, to: bin/hw/b}",
    )
    with pytest.raises(RecipeError, match="重复"):
        soong_of(tmp_path)


def test_未声明预制产物时终止(tmp_path: Path) -> None:
    """两条途径共存：只有 build.soong、没给 prebuilt 时 --hal prebuilt 无物可用。"""
    path = write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    path.write_text(
        path.read_text(encoding="utf-8").replace('      prebuilt: "pantry:lights-hal"\n', ""),
        encoding="utf-8",
    )
    with pytest.raises(RecipeError, match="prebuilt"):
        soong_of(tmp_path)


def test_预制目录按_pantry_解析(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")
    with pytest.raises(RecipeError, match="prebuilt 目录缺失"):
        prebuilt.dir(layout, recipe, "lights")

    root = tmp_path / "pantry/demo/lights-hal/bin/hw"
    root.mkdir(parents=True)
    (root / "a").write_bytes(b"ELF")
    assert prebuilt.dir(layout, recipe, "lights") == tmp_path / "pantry/demo/lights-hal"


def test_选_prebuilt_时输入指纹来自预制目录(tmp_path: Path) -> None:
    """选预制途径时指纹只来自预制目录：树不存在也能算出指纹，内容变化能察觉。"""
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    hal = tmp_path / "pantry/demo/lights-hal/bin/hw"
    hal.mkdir(parents=True)
    (hal / "a").write_bytes(b"ELF")

    recipe = load_recipe(layout, "demo/gki", hal="prebuilt")
    entries = soong.inputs(layout, recipe)
    labels = {entry["path"] for entry in entries}
    assert "soong/lights/prebuilt" in labels

    (hal / "a").write_bytes(b"ELF2")
    changed = soong.inputs(layout, recipe)
    assert changed != entries


def test_指定树缺失时非终端终止(tmp_path: Path) -> None:
    write_recipe(tmp_path, "          modules: [{name: a, to: bin/hw/a}]")
    layout = Layout.discover(str(tmp_path))
    recipe = load_recipe(layout, "demo/gki")
    spec = soong.declared(recipe)["lights"]
    with pytest.raises(RecipeError, match="AOSP 树不完整"):
        soong.tree_path(recipe, {**spec, "tree": str(tmp_path / "no-tree")})


def test_lights_在真实_AOSP_树里编出并落盘(tmp_path: Path, capsys) -> None:
    """一次真实的 soong 编译：同步源码、定位 ninja 目标、编译产物并安装进 artifacts。"""
    if missing("rg"):
        pytest.skip("缺少 rg")
    if not (AOSP / "out/soong/soong.aosp_arm64.variables").is_file():
        pytest.skip(f"AOSP 树没有 lunch 过: {AOSP}")
    graph = AOSP / soong.SOONG_NINJA
    if graph.is_file():
        with graph.open("rb") as handle:
            handle.seek(max(0, graph.stat().st_size - 4096))
            tail = handle.read()
        if not tail.endswith(b"\n") or tail.rstrip().endswith(b"$"):
            pytest.skip(f"AOSP 树的 ninja 图截断: {graph}")
    if not (SOURCE / "Android.bp").is_file():
        pytest.skip(f"缺少 HAL 源码: {SOURCE}")

    recipe = """schema: 1
device: demo
system: gki
hardware: {kernel_flavor: gki, libc: bionic}
inputs:
  toolchain:
    aosp_tree: @AOSP@
  ingredient:
    lights:
      version: "1"
      source: local
      path: @SOURCE@
      prebuilt: "pantry:lights-hal"
      build:
        soong:
          stage: device/strayloaf/dby-w09/hals/lights
          modules:
            - {name: android.hardware.lights-service.dby,
               to: bin/hw/android.hardware.lights-service.dby}
            - {name: android.hardware.light-V2-ndk,
               to: lib64/android.hardware.light-V2-ndk.so}
slices: []
""".replace("@AOSP@", str(AOSP)).replace("@SOURCE@", str(SOURCE))
    (tmp_path / "recipe/demo/gki").mkdir(parents=True)
    (tmp_path / "recipe/demo/gki/recipe.yaml").write_text(recipe, encoding="utf-8")

    assert main(["-r", str(tmp_path), "--color", "never", "fetch", "demo/gki"]) == 0
    baked = main(["-r", str(tmp_path), "--color", "never", "bake", "demo/gki", "--stage", "mix"])
    assert baked == 0

    artifacts = tmp_path / "out/oven/demo/gki/mix/artifacts/lights"
    binary = artifacts / "bin/hw/android.hardware.lights-service.dby"
    library = artifacts / "lib64/android.hardware.light-V2-ndk.so"
    assert binary.stat().st_size > 0
    assert binary.stat().st_mode & 0o111
    assert library.stat().st_size > 0
    assert not library.stat().st_mode & 0o111
    shutil.rmtree(tmp_path / "out")
