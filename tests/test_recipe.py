# SPDX-License-Identifier: GPL-3.0-or-later
"""配方静态校验：切片声明里的拼写与缺字段在开烤前挡住。"""

from __future__ import annotations

from pathlib import Path

from gloves.cli import main
from gloves.layout import Layout
from gloves.recipe import Recipe, expand_vars, load_recipe

HEAD = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient: {}
  pantry: []
"""

# ABL 在 recovery 流程里读的三份分区加上校验开关
RECOVERY_CHAIN = ("recovery", "recovery_ramdisk", "recovery_vendor", "recovery_vbmeta")

ROOTFS = """rootfs:
  base: base
  packages: []
  options:
    - {key: filesystem, type: choice, choices: [ext4, f2fs], default: ext4}
"""


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def recipe(root: Path, slices: str, *, head: str = HEAD) -> None:
    write(root, "recipe/demo/mainline/recipe.yaml", f"{head}{slices}")


def bake(root: Path, *extra: str) -> int:
    argv = ["-r", str(root), "--color", "never", "bake", "demo/mainline"]
    return main([*argv, *extra])


def fetch(root: Path) -> int:
    return main(["-r", str(root), "--color", "never", "fetch", "demo/mainline"])


def test_未知格式在开烤前终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: fit, format: ext5}\n")
    assert bake(tmp_path, "--dry-run") == 1
    assert "format 未知" in capsys.readouterr().err
    # 校验先于阶段执行，不创建阶段目录
    assert not (tmp_path / "out/oven/demo/mainline").exists()


def test_fit_缺_its_时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: fit, format: fit}\n")
    assert bake(tmp_path) == 1
    assert "需要 its 模板" in capsys.readouterr().err


def test_文件系统格式缺_source_时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: rootfs, format: ext4, size: 8M}\n")
    assert bake(tmp_path) == 1
    assert "需要 source 目录" in capsys.readouterr().err


def test_尺寸写法错误时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: rootfs, format: ext4, source: tree, size: 8GB}\n")
    assert bake(tmp_path) == 1
    assert "无法解析尺寸" in capsys.readouterr().err


def test_引用未声明的交互项时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, 'slices:\n  - {name: rootfs, format: "@filesystem", source: tree}\n')
    assert bake(tmp_path) == 1
    assert "引用未声明的交互项" in capsys.readouterr().err


def test_交互项含未接入格式时终止(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    base: {version: "1.0", source: prebuilt}',
    )
    head += ROOTFS.replace("[ext4, f2fs]", "[ext4, erofs]")
    recipe(
        tmp_path,
        'slices:\n  - {name: rootfs, format: "@filesystem", source: tree}\n',
        head=head,
    )
    assert bake(tmp_path) == 1
    assert "含未接入的格式" in capsys.readouterr().err


def test_vbmeta_的_chain_只收切片引用(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: vbmeta, format: vbmeta, chain: [boot.img]}\n")
    assert bake(tmp_path) == 1
    assert "每项须为 @slice" in capsys.readouterr().err


def test_avb_只适用于可烧写镜像的切片(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n  - {name: super, format: super, avb: {size: 1M},"
        " members: [{partition: system, source: s}]}\n",
    )
    assert bake(tmp_path) == 1
    assert "avb 只适用于" in capsys.readouterr().err


def test_super_成员的_readonly_只收布尔值(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n  - {name: super, format: super,"
        ' members: [{partition: system, source: s, readonly: "no"}]}\n',
    )
    assert bake(tmp_path) == 1
    assert "readonly 须为布尔值" in capsys.readouterr().err


def test_avb_的_尺寸写法错误时终止(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n"
        "  - {name: boot, format: android-boot, kernel: k, header_version: 4,"
        " avb: {size: 96MB}}\n",
    )
    assert bake(tmp_path) == 1
    assert "无法解析尺寸" in capsys.readouterr().err


def test_dtbo_缺_dtb_列表时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: dtbo, format: dtbo, dtb: overlay.dtb}\n")
    assert bake(tmp_path) == 1
    assert "需要 dtb 列表" in capsys.readouterr().err


def test_vendor_boot_缺_dtb_列表时终止(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n  - {name: vendor_boot, format: vendor_boot, header_version: 4}\n",
    )
    assert bake(tmp_path) == 1
    assert "需要 dtb 列表" in capsys.readouterr().err


def test_vendor_boot_缺_header_version_时终止(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n  - {name: vendor_boot, format: vendor_boot, dtb: [board.dtb]}\n",
    )
    assert bake(tmp_path) == 1
    assert "需要 header_version" in capsys.readouterr().err


def test_android_boot_缺_kernel_时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: boot, format: android-boot, header_version: 4}\n")
    assert bake(tmp_path) == 1
    assert "需要 kernel" in capsys.readouterr().err


def test_android_boot_缺_header_version_时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: boot, format: android-boot, kernel: k}\n")
    assert bake(tmp_path) == 1
    assert "需要 header_version" in capsys.readouterr().err


def test_image_缺_source_时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: system, format: image}\n")
    assert bake(tmp_path) == 1
    assert "image 格式需要 source" in capsys.readouterr().err


def test_slots_写法错误时终止(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n"
        "  - {name: boot, format: android-boot, kernel: k, header_version: 4, slots: abc}\n",
    )
    assert bake(tmp_path) == 1
    assert "slots 只支持 ab" in capsys.readouterr().err


def test_size_与_margin_不能同时声明(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        "slices:\n  - {name: system, format: image, source: s, size: 12G, margin: 10%}\n",
    )
    assert bake(tmp_path) == 1
    assert "size 与 margin 不能同时声明" in capsys.readouterr().err


def test_margin_写法错误时终止(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: system, format: image, source: s, margin: 10x}\n")
    assert bake(tmp_path) == 1
    assert "无法解析尺寸" in capsys.readouterr().err


def test_fetch_同样做静态校验(tmp_path: Path, capsys) -> None:
    recipe(tmp_path, "slices:\n  - {name: rootfs, format: ext4}\n")
    assert fetch(tmp_path) == 1
    assert "需要 source 目录" in capsys.readouterr().err


def test_未声明切片时留给_bake_阶段报告(tmp_path: Path) -> None:
    """草稿阶段的配方可以没有切片，校验只在声明了切片时介入。"""
    recipe(tmp_path, "")
    assert fetch(tmp_path) == 0


def test_build_段字段拼写错误时终止(tmp_path: Path, capsys) -> None:
    """片段、模块清单与 KMI 符号表都要等编译完才用得着，格式错误提前终止。"""
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    kernel: {version: "1.0", build: {modules: vendor.list}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.modules 须为映射且含 list" in capsys.readouterr().err


def test_build_片段列表类型错误时终止(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    kernel: {version: "1.0", build: {fragments: board.fragment}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.fragments 须为路径列表" in capsys.readouterr().err


def test_占位符展开只留一份实现() -> None:
    """编译 env 与 rootfs 的 modules_install 共用同一份展开。"""
    loaded = Recipe(
        device="demo",
        system="mainline",
        path=Path("recipe/demo/mainline/recipe.yaml"),
        data={"inputs": {"toolchain": {"cross": "aarch64-linux-gnu-"}}},
    )
    assert expand_vars(loaded, "{cross}gcc -j{jobs}", 8) == "aarch64-linux-gnu-gcc -j8"
    assert expand_vars(loaded, "ARCH=arm64", 8) == "ARCH=arm64"

    bare = Recipe(
        device="demo",
        system="mainline",
        path=Path("recipe/demo/mainline/recipe.yaml"),
        data={"inputs": {}},
    )
    assert expand_vars(bare, "{cross}cc", 2) == "cc"


def test_构建途径只换声明不改配方(tmp_path: Path) -> None:
    """prebuilt 只跳过自编单元，其余原料（内核、GSI 一类）照常消费。"""
    head = HEAD.replace(
        "  ingredient: {}",
        "  ingredient:\n"
        '    kernel: {version: "1.0", source: prebuilt}\n'
        "    lights:\n"
        '      version: "dby-w09"\n'
        "      source: local\n"
        "      path: hals/lights\n"
        '      prebuilt: "pantry:hal/lights-hal"\n'
        "      build:\n"
        "        soong:\n"
        "          modules: [{name: a, to: bin/hw/a}]\n",
    )
    recipe(tmp_path, "", head=head)
    from gloves.layout import Layout
    from gloves.recipe import load_recipe

    layout = Layout.discover(str(tmp_path))
    source = load_recipe(layout, "demo/mainline")
    assert set(source.active_ingredients()) == {"kernel", "lights"}
    assert source.prebuilt_units() == {"lights": "pantry:hal/lights-hal"}

    prebuilt = source.with_hal("prebuilt")
    assert set(prebuilt.active_ingredients()) == {"kernel"}
    assert prebuilt.path == source.path


def test_build_script_与_make_字段不能共存(tmp_path: Path, capsys) -> None:
    """脚本自己完成配置与编译，再叠 targets 时就不知哪套结果是产物。"""
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    tool: {version: "1.0", build: {script: b.sh, targets: [all]}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.script 与 targets 不能同时声明" in capsys.readouterr().err


def test_build_script_与_soong_互斥(tmp_path: Path, capsys) -> None:
    """构建后端只能选一种：同时声明 script 与 soong 时无法判定该执行哪一套。"""
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    tool: {version: "1.0", build: {script: tools/build.sh, soong: {}}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build 只能选一种后端，收到 soong、script" in capsys.readouterr().err


def test_build_args_须为字符串列表(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    tool: {version: "1.0", build: {script: tools/build.sh, args: "--all"}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.args 须为字符串列表" in capsys.readouterr().err


def test_build_args_只用于_script(tmp_path: Path, capsys) -> None:
    """args 是脚本后端的字段，make 单元里出现同名字段时提醒。"""
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    tool: {version: "1.0", build: {targets: [all], args: [--all]}}',
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.args 只用于 build.script" in capsys.readouterr().err


def test_edk2_缺_fd_时终止(tmp_path: Path, capsys) -> None:
    """edk2 切片的三件输入都要声明，拼不出镜像时在开烤前报出。"""
    recipe(tmp_path, "slices:\n  - {name: edk2, format: edk2, bootshim: s, dtb: d}\n")
    assert bake(tmp_path, "--dry-run") == 1
    assert "edk2 格式需要 fd" in capsys.readouterr().err


def test_edk2_头版本只收_1_与_2(tmp_path: Path, capsys) -> None:
    """ABL 对两个分区的判定不同：`recovery` 收头版本 1，`boot` 只认 2，别的值在开烤前终止。"""
    recipe(
        tmp_path,
        "slices:\n  - {name: edk2, format: edk2, fd: f, bootshim: s, dtb: d, header_version: 3}\n",
    )
    assert bake(tmp_path, "--dry-run") == 1
    assert "edk2 格式头版本只支持 1、2" in capsys.readouterr().err


def test_edk2_不接受_avb(tmp_path: Path, capsys) -> None:
    """固件切片没有 AVB footer 的位置，声明 avb 段直接报错。"""
    recipe(
        tmp_path,
        "slices:\n  - {name: edk2, format: edk2, fd: f, bootshim: s, dtb: d, avb: {size: 1M}}\n",
    )
    assert bake(tmp_path, "--dry-run") == 1
    assert "avb 只适用于" in capsys.readouterr().err


def test_仓库里的_skyward_配方可解析并声明四片载荷() -> None:
    """dby-w09/skyward 的切片与下发段在这儿立一份：改名、漏写或分区容量写错都当场报出。"""
    root = Path(__file__).resolve().parent.parent
    loaded = load_recipe(Layout.discover(str(root)), "dby-w09/skyward")

    partitions = loaded.hardware["partitions"]
    # ABL 在 recovery 流程里读的三份加上校验开关，容量取自 dump/gpt-esp/printgpt.txt
    sizes = {name: partitions[name] for name in RECOVERY_CHAIN}
    assert sizes == {
        "recovery": "128M",
        "recovery_ramdisk": "36M",
        "recovery_vendor": "24M",
        "recovery_vbmeta": "1M",
    }

    slices = {slice["name"]: slice for slice in loaded.data["slices"]}
    assert set(slices) == {"recovery", "recovery_ramdisk", "recovery_vendor", "recovery_vbmeta"}
    # 内核与设备树取自 aosp16 的产物，内核按 gzip 写进内核段：ABL 解压内核段
    recovery = slices["recovery"]
    assert recovery["format"] == "android-boot"
    assert recovery["kernel"] == {
        "from": "@artifacts:dby-w09/aosp16@/kernel/Image",
        "gzip": True,
    }
    assert recovery["dtb"] == "@artifacts:dby-w09/aosp16@/kernel/dby-w09.dtb"
    assert recovery["ramdisk"] == "@ramdisk@"
    # 分区从 96 MiB 扩到 128 MiB 之后 footer 落在分区末尾，载荷自己带一份关闭校验的 footer
    assert "erase_footer" not in recovery
    assert recovery["avb"]["algorithm"] == "NONE"
    # 跨配方引用要写进 depends，归属只在一处声明
    assert "dby-w09/aosp16" in loaded.depends
    # ramdisk 段以厂商首段归档作底座，叠上本配方名单里的模块与固件
    ramdisk = loaded.data["ramdisk"]
    assert ramdisk["base"] == "recovery-ramdisk"
    assert ramdisk["modules"] == {
        "from": "@artifacts:dby-w09/aosp16@/kernel/modules",
        "list": "modules.list",
    }
    # 叠加层由打包器按分区尺寸收尾，切片只照搬字节
    assert slices["recovery_vendor"]["source"] == "@artifacts@/skyward/recovery_vendor.img"
    assert "avb" not in slices["recovery_vendor"]
    # 关闭校验的那一份：Flags=2，不带描述符
    assert slices["recovery_vbmeta"] == {
        "name": "recovery_vbmeta",
        "format": "vbmeta",
        "flags": 2,
        "algorithm": "NONE",
    }

    edl = loaded.data["serve"]["edl"]
    assert [step.get("flash") for step in edl if "flash" in step] == [
        "recovery_vbmeta",
        "recovery",
        "recovery_ramdisk",
        "recovery_vendor",
    ]
    assert edl[-1] == {"reboot": "system"}
