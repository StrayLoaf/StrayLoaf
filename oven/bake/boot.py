# SPDX-License-Identifier: GPL-3.0-or-later
"""引导类 payload：FIT、android-boot、vendor_boot、dtbo 与 edk2。

部件由配方声明，来源统一交给 ``bake.source`` 解析。
"""

from __future__ import annotations

import gzip
import shutil
from pathlib import Path

from gloves import command, place
from gloves.errors import GlovesError, RecipeError
from gloves.layout import Layout
from gloves.recipe import EDK2_HEADER_VERSION, Recipe
from gloves.ui import Ui
from oven import crumb as crumb_mod

from . import source as source_mod
from . import tools

# android-boot 的各个部件：字段名与 mkbootimg 的选项一一对应
BOOT_FILES = (
    ("kernel", "--kernel"),
    ("ramdisk", "--ramdisk"),
    ("second", "--second"),
    ("dtb", "--dtb"),
)
BOOT_TEXT = (
    ("cmdline", "--cmdline"),
    ("os_version", "--os_version"),
    ("os_patch_level", "--os_patch_level"),
    ("pagesize", "--pagesize"),
)
# android-boot 的地址字段：与 mkbootimg 的同名选项一一对应。原厂 recovery 链的头部把 base
# 写成 0、其余地址写成绝对偏移，ABL 按这一组值装载，因此允许配方显式给出
BOOT_ADDRESSES = (
    ("base", "--base"),
    ("kernel_offset", "--kernel_offset"),
    ("ramdisk_offset", "--ramdisk_offset"),
    ("second_offset", "--second_offset"),
    ("tags_offset", "--tags_offset"),
    ("dtb_offset", "--dtb_offset"),
)
# vendor_boot 自己的文本字段。kernel、ramdisk 与 dtb 单独处理：dtb 是列表，需要拼接
VENDOR_BOOT_TEXT = (
    ("vendor_cmdline", "--vendor_cmdline"),
    ("os_version", "--os_version"),
    ("os_patch_level", "--os_patch_level"),
    ("pagesize", "--pagesize"),
)
# edk2 切片的头部：地址取 mkbootimg 的缺省基址，三个偏移全 0，与 edk2-msm 自带的打包脚本
# （Silicon/platform.sh.inc）逐项相同。设备树追加在 gzip 流之后，不放进 dtb 段。
EDK2_ADDRESSES = (
    ("--base", "0x10000000"),
    ("--kernel_offset", "0"),
    ("--ramdisk_offset", "0"),
    ("--tags_offset", "0"),
)
# 头版本 1 的缺省页大小，与 edk2-msm 产出的镜像一致；头部里记着它，ABL 按它切分各段
EDK2_PAGESIZE = 2048
# UFS 的逻辑扇区：EDL 的 ws 与 fastboot 的 flash 都按它成扇区写入
EDL_SECTOR = 4096


def fit(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    name: str,
    artifacts: dict[str, Path],
    stage_dir: Path,
    payload: Path,
    ui: Ui,
    built: dict[str, Path],
) -> None:
    its_declared = spec.get("its")
    if not its_declared:
        raise RecipeError(f"slice {spec.get('name')} 缺少 its 模板")
    template = source_mod.resolve(recipe, str(its_declared), "its 模板")
    # incbin 的相对路径由 mkimage 按 ITS 所在目录解析，部件因此与模板同放一个目录
    work = stage_dir / "its" / f"{name}.d"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    for item in spec.get("data", []) or []:
        _fit_data(layout, recipe, name, item, work, built, ui)
    rendered = work / f"{name}.its"
    rendered.write_text(
        source_mod.expand(layout, recipe, template.read_text(encoding="utf-8")), "utf-8"
    )

    for key, path in artifacts.items():
        ui.debug(f"可用产物 {key}: {path}")
    result = command.execute(
        ["mkimage", "-f", str(rendered.name), str(payload)],
        cwd=work,
        # mkimage 默认把当前时刻写进 FIT 的 timestamp，固定住才能跟构建比对
        env=crumb_mod.repro_env(),
        label=f"mkimage {name}",
    )
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"mkimage 失败: {name}: {detail}")


def _fit_data(
    layout: Layout,
    recipe: Recipe,
    name: str,
    item: dict,
    work: Path,
    built: dict[str, Path],
    ui: Ui,
) -> None:
    """把 ITS 的 incbin 部件摆到模板旁，可选按固定时间戳 gzip。"""
    target_name = str(item.get("name", ""))
    if not target_name:
        raise RecipeError(f"slice {name} 的 data 条目缺少 name")
    source = source_mod.source_path(
        layout, recipe, {"name": name, "source": item.get("from")}, built=built
    )
    target = work / target_name
    if item.get("gzip"):
        # 级别 1 换速度，正式发布需要体积时声明 level: 9
        level = int(item.get("level", 1))
        target.write_bytes(gzip.compress(source.read_bytes(), compresslevel=level, mtime=0))
    else:
        place.place_file(source, target)
    ui.debug(f"ITS 部件 {target_name} ← {source}")


def image(
    layout: Layout, recipe: Recipe, spec: dict, payload: Path, built: dict[str, Path], ui: Ui
) -> None:
    """来源镜像原样写入；声明 erase_footer 时先去掉尾部的 AVB footer。"""
    source = source_mod.source_path(layout, recipe, spec, built=built)
    if payload.exists():
        payload.unlink()
    place.place_file(source, payload)
    if not spec.get("erase_footer"):
        return
    # avbtool 的 erase_footer 就地改写镜像，不给 --output
    result = command.execute(
        ["avbtool", "erase_footer", "--image", str(payload)],
        label=f"avbtool erase_footer {spec.get('name')}",
    )
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"avbtool erase_footer 失败: {spec.get('name')}: {detail}")
    ui.debug(f"slice {spec.get('name')} 已去掉 AVB footer")


def android_boot(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    payload: Path,
    built: dict[str, Path],
    stage_dir: Path,
    ui: Ui,
) -> None:
    """按字段拼出 mkbootimg 命令行；header_version 与地址字段由配方声明。"""
    argv = [
        "mkbootimg",
        "--header_version",
        str(spec.get("header_version")),
        "-o",
        str(payload),
    ]
    for key, flag in BOOT_FILES:
        # ramdisk 要归档：目录来源写进 ramdisk 段再引用，交由 _boot_part 统一报出
        if spec.get(key):
            argv += [flag, str(_boot_part(layout, recipe, spec, key, built, stage_dir, ui))]
    for key, flag in BOOT_ADDRESSES:
        if spec.get(key) is not None:
            argv += [flag, str(spec[key])]
    for key, flag in BOOT_TEXT:
        if key == "cmdline" and spec.get("cmdline_files"):
            # cmdline_files 优先：多个文件按声明顺序拼成一条内核命令行
            argv += [flag, _cmdline(recipe, spec, ui)]
            continue
        if spec.get(key) is not None:
            argv += [flag, str(spec[key])]
    if payload.exists():
        payload.unlink()
    result = command.execute(argv, env=crumb_mod.repro_env(), label=f"mkbootimg {spec.get('name')}")
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"mkbootimg 失败: {spec.get('name')}: {detail}")
    ui.debug(f"slice {spec.get('name')} 的 cmdline 与 header 已写入")


def vendor_boot(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    payload: Path,
    built: dict[str, Path],
    stage_dir: Path,
    ui: Ui,
) -> None:
    """vendor_boot：vendor ramdisk、dtb 串与 bootconfig 各占头部一段。

    v4 的 bootconfig 只能写在这里，``boot`` 镜像没有这一段。dtb 按声明顺序拼成一整块。
    """
    name = str(spec.get("name"))
    argv = [
        "mkbootimg",
        "--header_version",
        str(spec.get("header_version")),
        "--vendor_boot",
        str(payload),
    ]
    if spec.get("ramdisk"):
        argv += [
            "--vendor_ramdisk",
            str(_boot_ramdisk(layout, recipe, spec, built)),
        ]
    dtbs = source_mod.source_paths(layout, recipe, spec, "dtb", built=built)
    argv += ["--dtb", str(_concat_dtbs(dtbs, stage_dir / "dtb" / f"{name}.img"))]
    config = _bootconfig(recipe, spec)
    if config is not None:
        rendered = stage_dir / "bootconfig" / f"{name}.txt"
        rendered.parent.mkdir(parents=True, exist_ok=True)
        rendered.write_text(config, encoding="utf-8")
        argv += ["--vendor_bootconfig", str(rendered)]
    for key, flag in VENDOR_BOOT_TEXT:
        if spec.get(key) is not None:
            argv += [flag, str(spec[key])]
    if payload.exists():
        payload.unlink()
    result = command.execute(
        argv, env=crumb_mod.repro_env(), label=f"mkbootimg --vendor_boot {name}"
    )
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(f"mkbootimg --vendor_boot 失败: {name}: {detail}")
    ui.debug(f"slice {name} 已写入 {len(dtbs)} 份 dtb 与 bootconfig")


def dtbo(
    layout: Layout, recipe: Recipe, spec: dict, payload: Path, built: dict[str, Path], ui: Ui
) -> None:
    """dtbo：``mkdtboimg create`` 把声明顺序写成覆盖表。

    page_size 须与引导链读 dtbo 时的数值一致，缺省 4096，与 boot 头部同一页大小。
    """
    name = str(spec.get("name"))
    dtbs = source_mod.source_paths(layout, recipe, spec, "dtb", built=built)
    page_size = int(str(spec.get("page_size", 4096)))
    if payload.exists():
        payload.unlink()
    # 参数用 --名字=值 形式：mkdtboimg 把空格分隔的数值当成位置参数
    tools.run(
        [
            "mkdtboimg",
            "create",
            str(payload),
            f"--page_size={page_size}",
            *[str(path) for path in dtbs],
        ],
        crumb_mod.repro_env(),
        label=f"mkdtboimg {name}",
    )
    ui.debug(f"slice {name} 的 dtbo 表含 {len(dtbs)} 项，页大小 {page_size}")


def edk2(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    payload: Path,
    built: dict[str, Path],
    stage_dir: Path,
    ui: Ui,
) -> None:
    """EDK2 固件：BootShim 接 FD、gzip，再按头版本摆设备树，交给 mkbootimg 拼镜像。

    ABL 认 edk2-msm 自带的写法：kernel 段是 gzip 的 BootShim + FD，头部地址取 mkbootimg 的
    缺省基址、三个偏移全 0。设备树怎么摆跟头版本走：版本 1 把字节接在 gzip 流之后，版本 2
    写进独立的 dtb 段（mkbootimg 的 ``--dtb``，头部记 dtb_size 与 dtb_addr）。
    头版本缺省为 1，当前 DBY-W09 的 edk2、woa、skyward 配方均显式声明 2；`boot` 分区只认
    头版本 2，写错版本时 ABL 报识别失败并落入 fastboot，`recovery` 分区的接受范围待实机复核。

    BootShim 负责从镜像入口跳进 FD，只有一百多字节，拼在前面；ramdisk 段必须是空行文件，
    少了它 mkbootimg 会拒绝拼装。
    """
    name = str(spec.get("name"))
    shim = source_mod.source_path(layout, recipe, spec, "bootshim", built=built)
    firmware = source_mod.source_path(layout, recipe, spec, "fd", built=built)
    dtb = source_mod.source_path(layout, recipe, spec, "dtb", built=built)
    header = int(str(spec.get("header_version", EDK2_HEADER_VERSION)))
    work = stage_dir / "edk2" / name
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    # gzip 头部记着时间戳，缺省取当前时刻会让同一输入的 payload 哈希每次都变
    kernel = work / "kernel"
    packed = gzip.compress(shim.read_bytes() + firmware.read_bytes(), compresslevel=9, mtime=0)
    kernel.write_bytes(packed if header >= 2 else packed + dtb.read_bytes())
    # build.sh 拼镜像时同样写一个换行当作空 ramdisk
    ramdisk = work / "ramdisk"
    ramdisk.write_bytes(b"\n")

    argv = [
        "mkbootimg",
        "--kernel",
        str(kernel),
        "--ramdisk",
        str(ramdisk),
    ]
    for flag, value in EDK2_ADDRESSES:
        argv += [flag, value]
    argv += [
        "--pagesize",
        str(spec.get("pagesize", EDK2_PAGESIZE)),
        "--header_version",
        str(header),
    ]
    if header >= 2:
        # 头版本 2 把设备树放进独立段，ABL 在 boot 分区上只认这个形态
        argv += ["--dtb", str(dtb)]
    for key, flag in (
        ("cmdline", "--cmdline"),
        ("os_version", "--os_version"),
        ("os_patch_level", "--os_patch_level"),
    ):
        if spec.get(key) is not None:
            argv += [flag, str(spec[key])]
    argv += ["-o", str(payload)]
    if payload.exists():
        payload.unlink()
    tools.run(argv, crumb_mod.repro_env(), label=f"mkbootimg {name}")
    # UFS 的扇区是 4096 字节，EDL 与 fastboot 都按它成扇区写入；头版本 2 的页大小 2048 会让
    # payload 落在半扇区上。尾部的零字节不参与解析（各段长度写在头部），补齐后两个通道都能写
    spare = payload.stat().st_size % EDL_SECTOR
    if spare:
        with payload.open("ab") as handle:
            handle.write(b"\x00" * (EDL_SECTOR - spare))
    placement = "写进 dtb 段" if header >= 2 else "追加在内核段之后"
    ui.debug(
        f"slice {name} 的内核段 {kernel.stat().st_size} 字节，"
        f"设备树 {dtb.stat().st_size} 字节{placement}"
    )


def _boot_part(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    key: str,
    built: dict[str, Path] | None,
    stage_dir: Path,
    ui: Ui,
) -> Path:
    """引导镜像的一段：路径字符串，或 ``{from, gzip, level}`` 映射。

    gzip 用于内核：ABL 解压内核段，原厂 recovery 链里的那一份就是 gzip 流。压缩在阶段
    目录里做，时间戳归零，级别可写（缺省 9，内核只编一次，体积优先）。
    """
    name = str(spec.get("name"))
    declared = spec.get(key)
    origin = declared.get("from") if isinstance(declared, dict) else declared
    source = source_mod.source_path(layout, recipe, {"name": name, key: origin}, key, built=built)
    if key == "ramdisk" and source.is_dir():
        raise RecipeError(
            f"slice {name} 的 ramdisk 需要归档，目录来源请写进 ramdisk 段，"
            "再以 @ramdisk:<形态> 引用"
        )
    if not isinstance(declared, dict) or not declared.get("gzip"):
        return source
    target = stage_dir / "boot" / f"{name}.{key}.gz"
    target.parent.mkdir(parents=True, exist_ok=True)
    level = int(declared.get("level", 9))
    target.write_bytes(gzip.compress(source.read_bytes(), compresslevel=level, mtime=0))
    ui.debug(f"boot: {key} 已按级别 {level} 压缩为 {target.name}")
    return target


def _boot_ramdisk(
    layout: Layout,
    recipe: Recipe,
    spec: dict,
    built: dict[str, Path] | None,
) -> Path:
    """引导镜像的 ramdisk 需为归档：目录来源先写进 ramdisk 段再引用。"""
    path = source_mod.source_path(layout, recipe, spec, "ramdisk", built=built)
    if path.is_dir():
        raise RecipeError(
            f"slice {spec.get('name')} 的 ramdisk 需要归档，目录来源请写进 ramdisk 段，"
            "再以 @ramdisk:<形态> 引用"
        )
    return path


def _concat_dtbs(dtbs: list[Path], target: Path) -> Path:
    """按声明顺序拼接 dtb：vendor_boot 的 dtb 段是一整块，多份设备树依次排开。"""
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("wb") as handle:
        for path in dtbs:
            handle.write(path.read_bytes())
    return target


def _bootconfig(recipe: Recipe, spec: dict) -> str | None:
    """bootconfig 文本：一个文件或一串文件按顺序拼接，注释与空行原样保留。"""
    declared = spec.get("vendor_bootconfig")
    if not declared:
        return None
    items = declared if isinstance(declared, list) else [declared]
    parts = []
    for item in items:
        text = source_mod.resolve(recipe, str(item), "vendor_bootconfig 文件").read_text(
            encoding="utf-8"
        )
        parts.append(text if text.endswith("\n") else f"{text}\n")
    return "".join(parts)


def _cmdline(recipe: Recipe, spec: dict, ui: Ui) -> str:
    """把多个命令行文件拼成一条：每行去注释，空行忽略。"""
    parts: list[str] = []
    for item in spec.get("cmdline_files", []) or []:
        path = source_mod.resolve(recipe, str(item), "cmdline 文件")
        for line in path.read_text(encoding="utf-8").splitlines():
            text = line.split("#", 1)[0].strip()
            if text:
                parts.append(text)
    ui.debug(f"cmdline 由 {len(parts)} 行拼成")
    return " ".join(parts)
