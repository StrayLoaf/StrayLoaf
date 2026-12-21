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


def test_stages_只接受四阶段的非空前缀(tmp_path: Path, capsys) -> None:
    head = HEAD.replace("hardware:", "stages: [prepare, mix, pack]\nhardware:")
    recipe(tmp_path, "", head=head)
    assert bake(tmp_path, "--dry-run") == 1
    assert "stages 须为" in capsys.readouterr().err


def test_stages_与_slices_声明须一致(tmp_path: Path, capsys) -> None:
    head = HEAD.replace("hardware:", "stages: [prepare, mix]\nhardware:")
    recipe(tmp_path, "slices:\n  - {name: blob, format: image, source: s}\n", head=head)
    assert bake(tmp_path, "--dry-run") == 1
    assert "stages 须包含 bake 与 pack" in capsys.readouterr().err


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
    sizes = {name: partitions[name] for name in RECOVERY_CHAIN}
    assert sizes == {
        "recovery": "128M",
        "recovery_ramdisk": "36M",
        "recovery_vendor": "24M",
        "recovery_vbmeta": "1M",
    }

    slices = {slice["name"]: slice for slice in loaded.data["slices"]}
    assert set(slices) == {"recovery", "recovery_ramdisk", "recovery_vendor", "recovery_vbmeta"}
    recovery = slices["recovery"]
    assert recovery["format"] == "android-boot"
    assert recovery["kernel"] == {
        "from": "@artifacts:dby-w09/ACK-6.18-Loaf@/kernel/Image",
        "gzip": True,
    }
    assert recovery["dtb"] == "@artifacts:dby-w09/ACK-6.18-Loaf@/kernel/dby-w09.dtb"
    assert recovery["ramdisk"] == "@ramdisk@"
    assert "erase_footer" not in recovery
    assert recovery["avb"]["algorithm"] == "NONE"
    assert "dby-w09/ACK-6.18-Loaf" in loaded.depends
    ramdisk = loaded.data["ramdisk"]
    assert ramdisk["base"] == "ramdisk/skyward/recovery-ramdisk"
    assert ramdisk["modules"] == {
        "from": "@artifacts:dby-w09/ACK-6.18-Loaf@/kernel/modules",
        "list": "modules.list",
    }
    assert slices["recovery_vendor"]["source"] == "@artifacts@/skyward/recovery_vendor.img"
    assert "avb" not in slices["recovery_vendor"]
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


def test_仓库里的_ack618_两份配方与_aosp16_拆分() -> None:
    """ACK 6.18 拆分为预编译 GKI 与自编 Loaf 两份配方，Android 配方依赖自编路线。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    loaf = load_recipe(layout, "dby-w09/ACK-6.18-Loaf")
    assert loaf.depends == ("dby-w09/StaryLoaf-KernelModule",)
    assert loaf.stages == ("prepare", "mix")
    assert "kernel" in loaf.inputs["ingredient"]
    assert all(module.kind == "kernel" for module in loaf.modules)
    assert all(module.origin == "dby-w09/StaryLoaf-KernelModule" for module in loaf.modules)
    assert {
        "strayloaf-graphics",
        "strayloaf-remoteproc",
        "strayloaf-qce",
        "strayloaf-bwmon",
        "strayloaf-camera",
        "strayloaf-pointer",
        "strayloaf-codec",
        "strayloaf-npu",
        "strayloaf-power",
        "strayloaf-display",
        "strayloaf-gnss",
        "strayloaf-tee",
        "strayloaf-usb-phy",
        "strayloaf-leds",
        "strayloaf-socinfo",
        "strayloaf-audio",
    } <= {module.name for module in loaf.modules}
    kernel = loaf.ingredient("kernel")
    assert kernel["source"] == "git"
    assert kernel["ref"] == "android17-6.18-2026-12_r4"
    assert kernel["build"]["script"] == "tools/host/qcom/cowave-kbuild.sh"
    assert kernel["build"]["signing_key"] == "pantry:keys/cowave-fall/kernel-signing.pem"
    assert "ack" not in loaf.inputs["ingredient"]
    assert loaf.profile("dev")["env"] == {
        "KBUILD_BUILD_USER": "CoWave-Fall",
        "KBUILD_BUILD_HOST": "StrayLoaf",
    }
    assert loaf.profile("release")["env"] == {
        "KBUILD_BUILD_USER": "DBY-W09",
        "KBUILD_BUILD_HOST": "StrayLoaf",
    }
    assert "aosp16" not in loaf.path.read_text(encoding="utf-8")

    gki = load_recipe(layout, "dby-w09/ACK-6.18-GKI")
    assert gki.stages == ("prepare", "mix")
    assert gki.ingredient("kernel")["source"] == "prebuilt"
    assert gki.ingredient("kernel")["release"] == "android17-6.18-2026-12_r4"
    assert gki.ingredient("ack")["ref"] == "android17-6.18-2026-12_r4"

    android = load_recipe(layout, "dby-w09/aosp16")
    assert "kernel" not in android.inputs["ingredient"]
    assert android.depends == ("dby-w09/edk2", "dby-w09/ACK-6.18-Loaf", "dby-w09/StaryLoaf-HAL")
    origins = {module.name: module.origin for module in android.modules}
    assert origins["lights@36"] == "dby-w09/StaryLoaf-HAL"
    assert origins["dlkm"] is None
    slices = {slice["name"]: slice for slice in android.slices}
    assert slices["super"]["members"][0]["source"] == "file:gsi/aosp16/system.img"
    dlkm = slices["vendor_dlkm"]
    assert dlkm["source"] == "@artifacts:dby-w09/ACK-6.18-Loaf@/dlkm/modules"
    assert dlkm["mount"] == "/vendor_dlkm"
    assert dlkm["file_contexts"] == "selinux/vendor_dlkm_file_contexts"


def test_仓库里的_ack73_与_aosp18_配方() -> None:
    """ACK 7.3 自编内核基座与 Android 18 配方独立建立，引用关系与产物路径完整。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    loaf = load_recipe(layout, "dby-w09/ACK-7.3-Loaf")
    assert loaf.depends == ("dby-w09/StaryLoaf-KernelModule",)
    assert loaf.stages == ("prepare", "mix")
    kernel = loaf.ingredient("kernel")
    assert kernel["version"] == "android18-7.3"
    assert kernel["ref"] == "android18-7.3"
    assert kernel["build"]["script"] == "tools/host/qcom/cowave-kbuild.sh"
    assert kernel["build"]["signing_key"] == "pantry:keys/cowave-fall/kernel-signing.pem"
    assert kernel["build"]["env"]["KERNEL_RELEASE"] == "7.3.2-r1"
    assert "sukisu" not in loaf.inputs["ingredient"]
    assert "aosp16" not in loaf.path.read_text(encoding="utf-8")
    assert all(module.kind == "kernel" for module in loaf.modules)
    assert "strayloaf-graphics" in {module.name for module in loaf.modules}

    android = load_recipe(layout, "dby-w09/aosp18")
    assert "kernel" not in android.inputs["ingredient"]
    assert android.depends == (
        "dby-w09/edk2",
        "dby-w09/ACK-7.3-Loaf",
        "dby-w09/StaryLoaf-HAL",
    )
    origins = {module.name: module.origin for module in android.modules}
    assert {"lights@37", "audio@37", "media@37", "camera@37", "sensors@37", "tee@37"} <= {
        name for name, origin in origins.items() if origin == "dby-w09/StaryLoaf-HAL"
    }
    assert all(
        origin is None
        for name, origin in origins.items()
        if name in {"accessory", "device-overlay", "display-overlay", "dlkm", "timezone"}
    )
    slices = {slice["name"]: slice for slice in android.slices}
    assert slices["android_boot"]["kernel"] == "@artifacts:dby-w09/ACK-7.3-Loaf@/kernel/Image"
    assert slices["vendor_dlkm"]["source"] == "@artifacts:dby-w09/ACK-7.3-Loaf@/dlkm/modules"
    assert slices["super"]["members"][0]["source"] == "file:gsi/aosp18/system.img"
    recipe_text = android.path.read_text(encoding="utf-8")
    assert "aosp16" not in recipe_text
    assert "ACK-6.18-Loaf" not in recipe_text


def test_仓库里的_aosp17_配方与_aosp16_对称() -> None:
    """Android 17 配方从 aosp16 复制独立维护，与 ACK 6.18 内核基座和 EDK2 引导链对接。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    android = load_recipe(layout, "dby-w09/aosp17")
    assert "kernel" not in android.inputs["ingredient"]
    assert android.depends == ("dby-w09/edk2", "dby-w09/ACK-6.18-Loaf", "dby-w09/StaryLoaf-HAL")
    origins = {module.name: module.origin for module in android.modules}
    assert {"lights@37", "audio@37", "media@37", "camera@37", "sensors@37", "tee@37"} <= {
        name for name, origin in origins.items() if origin == "dby-w09/StaryLoaf-HAL"
    }
    assert {"power", "settings-overlay", "theme-tide", "theme-ember"} <= {
        name for name, origin in origins.items() if origin is None
    }
    assert origins["dlkm"] is None
    slices = {slice["name"]: slice for slice in android.slices}
    assert slices["android_boot"]["kernel"] == "@artifacts:dby-w09/ACK-6.18-Loaf@/kernel/Image"
    assert slices["android_boot"]["os_version"] == "17.0.0"
    assert slices["vendor_dlkm"]["source"] == "@artifacts:dby-w09/ACK-6.18-Loaf@/dlkm/modules"
    assert slices["super"]["members"][0]["source"] == "file:gsi/aosp17/system.img"
    system_entry = next(
        item for item in android.inputs["pantry"] if item.get("id") == "aosp17-gsi-system"
    )
    assert any(
        step.get("op") == "command"
        and step.get("run") == ["python3", "tools/host/android-system-prop.py"]
        and "ro.build.characteristics=tablet" in step.get("args", [])
        for step in system_entry["steps"]
    )
    recipe_text = android.path.read_text(encoding="utf-8")
    assert "aosp16" not in recipe_text
    assert "ACK-7.3-Loaf" not in recipe_text
    assert "202504" not in recipe_text


def test_仓库里的_gsi_pixel17_配方() -> None:
    """Pixel Tablet Android 17 的 MysticGSI 产物沿用 aosp17 硬件基座并接入 ESP 启动项。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    pixel = load_recipe(layout, "dby-w09/gsi-pixel17")
    assert pixel.depends == (
        "dby-w09/edk2",
        "dby-w09/ACK-6.18-Loaf",
        "dby-w09/StaryLoaf-HAL",
        "dby-w09/aosp17",
    )
    origins = {module.name: module.origin for module in pixel.modules}
    assert {"audio@37", "camera@37", "health@37", "wifi@37"} <= {
        name for name, origin in origins.items() if origin == "dby-w09/StaryLoaf-HAL"
    }
    assert origins["power"] == "dby-w09/aosp17"
    vendor_files = {entry["to"] for entry in pixel.data["vendor"]["files"]}
    assert "etc/media_profiles_V1_0.xml" in vendor_files
    slices = {slice["name"]: slice for slice in pixel.slices}
    assert slices["super"]["members"][0]["source"] == "file:gsi/gsi-pixel17/system.img"
    assert slices["android_boot"]["os_version"] == "17.0.0"
    assert slices["android_boot"]["os_patch_level"] == "2026-12"
    assert slices["vendor_dlkm"]["file_contexts"] == "../aosp17/selinux/vendor_dlkm_file_contexts"
    system_entry = next(
        item for item in pixel.inputs["pantry"] if item.get("id") == "gsi-pixel17-gsi-system"
    )
    assert system_entry["from"] == "file:gsi/gsi-pixel17/system.img"
    assert system_entry["hash"] == (
        "sha256:509838e41ca7e6e38291f8b78d72f81f10749d2280c14d2f5818b7d9b0ee0463"
    )
    assert any(
        step.get("op") == "command"
        and step.get("run") == ["python3", "recipe/dby-w09/gsi-pixel17/tools/remove-system-file.py"]
        and "/system/product/etc/vintf/compatibility_matrix.xml" in step.get("args", [])
        for step in system_entry["steps"]
    )
    assert {entry["to"] for entry in pixel.data["esp"]["entries"]} == {
        "/pixel17/boot.img",
        "/pixel17/dby-w09.dtb",
    }


def test_仓库里的_hal_基座只含通用硬件单元() -> None:
    """硬件接口基座独立成配方，各系统配方经 modules 导入，不携带系统名称。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    hal = load_recipe(layout, "dby-w09/StaryLoaf-HAL")
    assert hal.depends == ()
    assert hal.stages == ("prepare", "mix")
    assert all(module.origin is None and module.kind == "hal" for module in hal.modules)
    assert {module.name for module in hal.modules} == {
        f"{name}@{generation}"
        for name in {
            "audio",
            "camera",
            "gnss",
            "health",
            "lights",
            "media",
            "sensors",
            "tee",
            "usb",
            "vibrator",
            "wifi",
        }
        for generation in ("36", "37")
    } | {"thermal@37"}
    forbidden = (
        "aosp16",
        "aosp17",
        "aosp18",
        "Android 16",
        "Android 17",
        "Android 18",
        "HyperOS",
        "OneUI",
        "Lineage",
        "crdroid",
    )
    for path in hal.path.rglob("*"):
        if not path.is_file() or "libcamera" in path.parts or "third_party" in path.parts:
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for marker in forbidden:
            assert marker not in text, (path, marker)


def test_仓库里的共享内核模块基座与根选择() -> None:
    """共享内核模块基座按 ACK/ 与 Linux/ 分独立模块根，各代 ACK 配方选择 ACK 根导入。"""
    root = Path(__file__).resolve().parent.parent
    layout = Layout.discover(str(root))
    base = load_recipe(layout, "dby-w09/StaryLoaf-KernelModule")
    assert base.depends == ()
    assert base.stages == ("prepare", "mix")
    assert all(module.kind == "kernel" for module in base.modules)
    assert {module.name for module in base.modules} == {
        "strayloaf-audio",
        "strayloaf-bwmon",
        "strayloaf-camera",
        "strayloaf-codec",
        "strayloaf-display",
        "strayloaf-gnss",
        "strayloaf-graphics",
        "strayloaf-leds",
        "strayloaf-npu",
        "strayloaf-pointer",
        "strayloaf-power",
        "strayloaf-qce",
        "strayloaf-remoteproc",
        "strayloaf-socinfo",
        "strayloaf-tee",
        "strayloaf-usb-phy",
    }
    assert all(
        module.path.parent.name == "ACK" and module.origin is None for module in base.modules
    )
    assert (base.path.parent / "Linux").is_dir()
    tee = (base.path.parent / "ACK/strayloaf-tee/src/qseecom_scm.c").read_text(encoding="utf-8")
    assert "#ifdef QCOM_SCM_QSEECOM_CALL_RAW" in tee
    assert "qcom_scm_qseecom_call_raw" in tee
    assert "arm_smccc_smc_quirk" in tee
    for name in ("ACK-6.18-Loaf", "ACK-7.3-Loaf"):
        patch = (
            root / "recipe/dby-w09" / name / "patches/96_qcom-scm-export-qseecom-raw-call.patch"
        ).read_text(encoding="utf-8")
        assert "#define QCOM_SCM_QSEECOM_CALL_RAW 1" in patch
    for name in ("dby-w09/ACK-6.18-Loaf", "dby-w09/ACK-7.3-Loaf", "dby-w09/ACK-6.18-GKI"):
        recipe = load_recipe(layout, name)
        assert recipe.depends == ("dby-w09/StaryLoaf-KernelModule",)
        assert {module.name for module in recipe.modules} == {
            module.name for module in base.modules
        }
        assert all(module.origin == "dby-w09/StaryLoaf-KernelModule" for module in recipe.modules)
        assert "strayloaf-tee" in recipe.inputs["ingredient"]


def test_prebuilt_下载缺少摘要时终止(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    kernel:\n      version: "1.0"\n      source: prebuilt\n'
        "      url: https://example.invalid/raw\n      artifacts:\n        Image: bad\n",
    )
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "缺少 64 位 SHA256" in capsys.readouterr().err


def test_build_requires_只指向已声明原料(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    kernel:\n      version: "1.0"\n      source: local\n'
        "      path: kernel\n      build:\n        requires: [missing]\n",
    )
    (tmp_path / "kernel").mkdir()
    recipe(tmp_path, "", head=head)
    assert fetch(tmp_path) == 1
    assert "build.requires 指向未声明的原料" in capsys.readouterr().err


def test_profiles_缺缺省_dev_时终止(tmp_path: Path, capsys) -> None:
    head = HEAD + "profiles:\n  release: {env: {KBUILD_BUILD_USER: Demo}}\n"
    recipe(tmp_path, "", head=head)
    assert bake(tmp_path, "--dry-run") == 1
    assert "须声明缺省 dev" in capsys.readouterr().err


def test_未知_profile_在开烤前终止(tmp_path: Path, capsys) -> None:
    head = HEAD + "profiles:\n  dev: {env: {KBUILD_BUILD_USER: Dev}}\n"
    recipe(tmp_path, "", head=head)
    assert bake(tmp_path, "--profile", "release", "--dry-run") == 1
    assert "未知 profile" in capsys.readouterr().err
    assert not (tmp_path / "out/oven/demo/mainline").exists()


def test_signing_key_须指向设备_pantry(tmp_path: Path, capsys) -> None:
    head = HEAD.replace(
        "  ingredient: {}",
        '  ingredient:\n    kernel:\n      version: "1.0"\n      source: local\n'
        "      path: kernel\n      build:\n        signing_key: keys/kernel-signing.pem\n",
    )
    (tmp_path / "kernel").mkdir()
    recipe(tmp_path, "", head=head)
    assert bake(tmp_path, "--dry-run") == 1
    assert "pantry:" in capsys.readouterr().err


def test_profile_含未知字段时终止(tmp_path: Path, capsys) -> None:
    head = HEAD + "profiles:\n  dev: {env: {}, extra: 1}\n"
    recipe(tmp_path, "", head=head)
    assert bake(tmp_path, "--dry-run") == 1
    assert "未知字段" in capsys.readouterr().err
