# SPDX-License-Identifier: GPL-3.0-or-later
"""宿主依赖清单：按配方与阶段算出开烤需要的可执行文件，开烤前一次核对。

缺件一次列全。版本快照不在这里，由各阶段写进自己的 crumb。
"""

from __future__ import annotations

import os
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

from . import signing as signing_mod
from .errors import GlovesError
from .layout import Layout
from .recipe import Recipe, possible_formats
from .ui import Ui


@dataclass(frozen=True)
class Tool:
    name: str
    purpose: str
    package: str


TOOLS: dict[str, Tool] = {
    "git": Tool("git", "应用补丁并读取 ingredient 提交号", "git"),
    "cp": Tool("cp", "在阶段之间复制源码与产物", "coreutils"),
    "xxh128sum": Tool("xxh128sum", "在沙箱里为宿主读不到的文件算内容摘要", "xxhash"),
    "make": Tool("make", "编译 ingredient", "base-devel"),
    "clang": Tool("clang", "以 LLVM=1 编译内核", "clang 或 AOSP 预编译工具链"),
    "rustc": Tool("rustc", "编译内核的 Rust 部分", "rustup 中的对应 Rust 工具链"),
    "cargo": Tool("cargo", "编译以脚本构建的 Rust 原料", "rustup 中的对应 Rust 工具链"),
    "cargo-ndk": Tool("cargo-ndk", "为 Android 目标选 NDK 工具链", "cargo-ndk"),
    "depmod": Tool("depmod", "生成模块依赖索引", "kmod"),
    "modinfo": Tool("modinfo", "核对模块 vermagic 与签名信息", "kmod"),
    "cpio": Tool("cpio", "把 ramdisk 根打成 cpio 归档", "cpio"),
    "gzip": Tool("gzip", "压缩 ramdisk 与 ITS 部件", "gzip"),
    "lz4": Tool("lz4", "按 legacy 帧压缩 ramdisk", "lz4"),
    "tar": Tool("tar", "打包 loaf 归档", "tar"),
    "zstd": Tool("zstd", "压缩 loaf 归档", "zstd"),
    "unshare": Tool("unshare", "建立无特权沙箱", "util-linux"),
    "newuidmap": Tool("newuidmap", "映射沙箱内的用户 id", "uidmap"),
    "newgidmap": Tool("newgidmap", "映射沙箱内的组 id", "uidmap"),
    "qemu-aarch64-static": Tool(
        "qemu-aarch64-static", "在沙箱里执行 aarch64 程序", "qemu-user-static"
    ),
    "pacman": Tool("pacman", "向 rootfs 装包", "pacman"),
    "pacman-key": Tool("pacman-key", "建立仓库签名的本地信任", "pacman"),
    "systemctl": Tool("systemctl", "启用与屏蔽 systemd 单元", "systemd"),
    "visudo": Tool("visudo", "校验 sudoers 规则", "sudo"),
    "bsdtar": Tool("bsdtar", "解包 keyring 与 Android ramdisk", "libarchive"),
    "mkimage": Tool("mkimage", "渲染 fit payload", "uboot-tools"),
    "mkfs.ext4": Tool("mkfs.ext4", "无标签的 ext4 payload", "e2fsprogs"),
    "mke2fs": Tool("mke2fs", "建带 SELinux 标签的 ext4 镜像", "e2fsprogs"),
    "e2fsdroid": Tool("e2fsdroid", "按 file_contexts 写入标签与属主", "android-tools"),
    "debugfs": Tool("debugfs", "读取镜像内的扩展属性与内容", "e2fsprogs"),
    "e2fsck": Tool("e2fsck", "校验生成的 ext4 镜像", "e2fsprogs"),
    "mkfs.f2fs": Tool("mkfs.f2fs", "生成 f2fs payload", "f2fs-tools"),
    "sload.f2fs": Tool("sload.f2fs", "向 f2fs payload 灌入目录内容", "f2fs-tools"),
    "mkfs.vfat": Tool("mkfs.vfat", "生成 FAT32 payload", "dosfstools"),
    "mcopy": Tool("mcopy", "向 FAT 卷灌入文件", "mtools"),
    "mmd": Tool("mmd", "在 FAT 卷上建目录", "mtools"),
    "mdir": Tool("mdir", "查看 FAT 卷上的内容", "mtools"),
    "mkbootimg": Tool("mkbootimg", "生成 android-boot 与 vendor_boot 的 payload", "android-tools"),
    "mkdtboimg": Tool("mkdtboimg", "把设备树覆盖打成 dtbo 表", "android-tools"),
    "avbtool": Tool("avbtool", "给镜像附上 AVB footer、组装 vbmeta", "android-tools"),
    "openssl": Tool("openssl", "签署 crumb 与导出印章公钥", "openssl"),
    "lpmake": Tool("lpmake", "组装 super 的动态分区", "android-tools"),
    "fastboot": Tool("fastboot", "经 fastboot 通道烧写与启动", "android-tools"),
    "mkenvimage": Tool("mkenvimage", "生成 U-Boot 环境镜像（自启动用的命令行）", "uboot-tools"),
    "adb": Tool("adb", "经 adb 通道执行设备命令", "android-tools"),
    "edl": Tool("edl", "经 EDL 通道读写分区", "edl"),
    "lpdump": Tool("lpdump", "解析 super 的分区布局", "android-tools"),
    "rg": Tool("rg", "在 soong 的 ninja 分片里找模块目标", "ripgrep"),
    "aapt2": Tool("aapt2", "编译 RRO 覆盖包的资源", "android-sdk-build-tools"),
    "zipalign": Tool("zipalign", "签名前对齐覆盖包", "android-sdk-build-tools"),
    "apksigner": Tool("apksigner", "给覆盖包签名并复核", "android-sdk-build-tools"),
    "java": Tool("java", "运行 apksigner", "jre-openjdk"),
    "javac": Tool("javac", "编译应用 APK 的 Java 源码", "jdk-openjdk"),
    "d8": Tool("d8", "把应用 APK 的 class 转成 dex", "android-sdk-cmdline-tools-latest"),
    "zip": Tool("zip", "把 classes.dex 加入 APK 骨架", "zip"),
    "ssh": Tool("ssh", "经 USB 网口执行设备命令", "openssh"),
}

SANDBOX = ("unshare", "newuidmap", "newgidmap", "qemu-aarch64-static", "xxh128sum")
ROOTFS = ("pacman", "pacman-key", "systemctl", "visudo", "bsdtar")
FORMAT_TOOLS = {
    "fit": ("mkimage",),
    "ext4": ("mkfs.ext4",),
    "f2fs": ("mkfs.f2fs", "sload.f2fs"),
    "vfat": ("mkfs.vfat", "mcopy"),
    "image": (),
    "android-boot": ("mkbootimg",),
    "vendor_boot": ("mkbootimg",),
    "dtbo": ("mkdtboimg",),
    "vbmeta": ("avbtool",),
    "super": ("lpmake",),
    "edk2": ("mkbootimg",),
}
BUILD_STAGES = ("prepare", "mix")


def required(recipe: Recipe, stages: tuple[str, ...], pinned: dict | None = None) -> list[Tool]:
    """算出这批阶段实际需要的宿主工具，按依赖顺序去重列出。

    ``pinned`` 给出已确定的交互答案，切片格式据此收窄；没有确定值时按声明的全部候选准备。
    """
    names: list[str] = ["git", "cp"]
    if "mix" in stages and _has_build(recipe):
        names.append("make")
    if "mix" in stages and (_has_modules(recipe) or _has_dkms(recipe) or _has_kbuild(recipe)):
        names.append("depmod")
        if _has_kbuild(recipe):
            names.append("modinfo")
    if "mix" in stages and signing_mod.recipe_declarations(recipe.inputs.get("ingredient") or {}):
        names.append("openssl")
    if "mix" in stages and any(
        isinstance(spec, dict) and isinstance((spec.get("build") or {}).get("soong"), dict)
        for spec in (recipe.inputs.get("ingredient") or {}).values()
    ):
        names.append("rg")
    if "mix" in stages and any(
        isinstance(spec, dict) and isinstance((spec.get("build") or {}).get("apk"), dict)
        for spec in (recipe.inputs.get("ingredient") or {}).values()
    ):
        names += ["aapt2", "zipalign", "apksigner", "java"]
    if "bake" in stages and _has_ramdisk(recipe):
        names += ["cpio", "gzip", "lz4"]
    toolchain_spec = recipe.inputs.get("toolchain") or {}
    if "mix" in stages:
        if toolchain_spec.get("llvm"):
            names.append("clang")
        if toolchain_spec.get("rust"):
            names += ["rustc", "cargo"]
        if toolchain_spec.get("ndk"):
            names.append("cargo-ndk")
    if _rootfs_declared(recipe) and set(stages) & set(BUILD_STAGES):
        names += list(SANDBOX)
        names += list(ROOTFS)

    formats = possible_formats(recipe, pinned)
    if "bake" in stages:
        if formats & {"ext4", "f2fs"}:
            names += list(SANDBOX)
        for fmt in sorted(formats):
            names += list(FORMAT_TOOLS[fmt])
        if _needs_labels(recipe):
            names += ["mke2fs", "e2fsdroid", "debugfs", "e2fsck"]
        if _needs_avbtool(recipe):
            names.append("avbtool")
    if "pack" in stages:
        names += ["tar", "zstd"]
        if recipe.data.get("stamp"):
            names.append("openssl")

    tools = [TOOLS[name] for name in dict.fromkeys(names)]
    cross = cross_compiler(recipe)
    if cross is not None and "mix" in stages:
        tools.append(cross)
    return tools


def cross_compiler(recipe: Recipe) -> Tool | None:
    """配方声明的交叉编译器，名字来自 ``inputs.toolchain.cross``。"""
    cross = str(recipe.inputs.get("toolchain", {}).get("cross", ""))
    if not cross:
        return None
    return Tool(f"{cross}gcc", "交叉编译 ingredient", f"提供 {cross}gcc 的工具链")


def named(names: tuple[str, ...]) -> list[Tool]:
    """按名字找表项，供只关心某几件的调用方（如沙箱）使用。"""
    return [TOOLS[name] for name in names]


def missing(tools: list[Tool], path: str | None = None) -> list[Tool]:
    """筛出 PATH 里找不到的那些；``path`` 给出时按它查找（配方声明的工具链目录）。"""
    return [tool for tool in tools if shutil.which(tool.name, path=path) is None]


def require(tools: list[Tool], scope: str, path: str | None = None) -> None:
    """核对给定的一组工具，缺件一并列出后终止。"""
    lacking = missing(tools, path)
    if lacking:
        lines = [f"  {tool.name:22} {tool.purpose}（{tool.package}）" for tool in lacking]
        raise GlovesError(f"{scope}依赖缺失:\n" + "\n".join(lines))


def audit(
    recipe: Recipe, stages: tuple[str, ...], pinned: dict | None = None, path: str | None = None
) -> list[tuple[Tool, bool]]:
    """依赖与是否就绪成对返回，供 ``--dry-run`` 这类只报告不终止的路径使用。"""
    return [
        (tool, shutil.which(tool.name, path=path) is not None)
        for tool in required(recipe, stages, pinned)
    ]


def preflight(
    recipe: Recipe,
    stages: tuple[str, ...],
    ui: Ui,
    pinned: dict | None = None,
    path: str | None = None,
) -> None:
    """开烤前核对全部依赖，缺件一次列全再终止。"""
    tools = required(recipe, stages, pinned)
    require(tools, "宿主", path)
    ui.debug(f"宿主依赖 {len(tools)} 项齐备: " + "、".join(tool.name for tool in tools))


def _needs_labels(recipe: Recipe) -> bool:
    """是否有 ext4 切片声明了 file_contexts，需要 e2fsdroid 一族工具。"""
    return any(isinstance(spec, dict) and spec.get("file_contexts") for spec in recipe.slices)


def _needs_avbtool(recipe: Recipe) -> bool:
    """是否有切片声明了 AVB footer 或去 footer。

    ``vbmeta`` 的工具需求由 ``FORMAT_TOOLS`` 给出；附加在其他片上的 footer 不在格式表里，
    仅凭 ``format`` 判断不出需要 avbtool。
    """
    for spec in recipe.slices:
        if not isinstance(spec, dict):
            continue
        if spec.get("erase_footer") or spec.get("avb"):
            return True
        for member in spec.get("members") or []:
            if isinstance(member, dict) and member.get("erase_footer"):
                return True
    return False


@dataclass(frozen=True)
class Toolchain:
    """配方声明的编译工具链：装进 PATH 的目录与随之定下的版本。

    内核的 Makefile 把 ``CC`` 固定成 ``clang``（LLVM=1 时），rustc 同样只看 PATH，版本
    选择因此只能靠 PATH 顺序，不能靠环境变量覆盖。
    """

    dirs: list[Path] = field(default_factory=list)
    versions: dict[str, str] = field(default_factory=dict)

    def path(self) -> str:
        entries = [str(directory) for directory in self.dirs]
        entries.append(os.environ.get("PATH", ""))
        return os.pathsep.join(entries)

    def env(self) -> dict[str, str]:
        return {"PATH": self.path()}


def resolve(layout: Layout, recipe: Recipe, ui: Ui | None = None) -> Toolchain:
    """按 ``inputs.toolchain`` 的声明找出工具链目录并读出其版本。

    ``llvm`` 写 AOSP 预编译包的版本，仓库里找不到时退回系统 LLVM 并在终端说明；``rust``
    写 rustup 的 toolchain 名，缺失即终止：rustc 版本不符会在编译中途报 unknown option。
    """
    spec = recipe.inputs.get("toolchain") or {}
    dirs: list[Path] = []
    versions: dict[str, str] = {}

    llvm = str(spec.get("llvm") or "")
    if llvm:
        directory = _llvm_dir(layout, llvm)
        if directory is None:
            if ui is not None:
                ui.info(f"toolchains 下没有 {llvm}，改用系统 LLVM")
        else:
            dirs.append(directory)
    rust = str(spec.get("rust") or "")
    if rust:
        dirs.append(_rust_dir(rust))

    chain = Toolchain(dirs=dirs)
    for name in ("clang", "rustc"):
        binary = shutil.which(name, path=chain.path())
        if binary:
            versions[name] = _version([binary, "--version"], chain.path())
    return Toolchain(dirs=dirs, versions=versions)


def _llvm_dir(layout: Layout, version: str) -> Path | None:
    """AOSP 预编译 clang 的落点：``toolchains/clang/<包名>`` 或平铺的同名目录。"""
    for candidate in (layout.toolchains / "clang" / version, layout.toolchains / version):
        if (candidate / "bin" / "clang").is_file():
            return candidate
    return None


def _rust_dir(version: str) -> Path:
    """rustup 里对应 toolchain 的 bin 目录；在此定位 rustc 本体，避免向 PATH 注入一套包装脚本。"""
    result = subprocess.run(
        ["rustup", "which", "--toolchain", version, "rustc"],
        capture_output=True,
        text=True,
        check=False,
    )
    binary = result.stdout.strip()
    if result.returncode != 0 or not binary:
        detail = (result.stderr or result.stdout).strip()
        raise GlovesError(
            f"rustup 里没有 toolchain {version}，先执行 rustup toolchain install {version}"
            + (f"\n{detail}" if detail else "")
        )
    return Path(binary).parent


def _version(argv: list[str], path: str) -> str:
    result = subprocess.run(
        argv, capture_output=True, text=True, check=False, env={**os.environ, "PATH": path}
    )
    if result.returncode != 0:
        return "未知"
    return (result.stdout or result.stderr).strip().splitlines()[0]


def _has_ramdisk(recipe: Recipe) -> bool:
    """是否声明了 ramdisk 段，需要 cpio 与压缩器。"""
    return isinstance(recipe.data.get("ramdisk"), dict)


def _has_modules(recipe: Recipe) -> bool:
    """是否有 ingredient 声明了 build.modules，需要 depmod 生成索引。"""
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        build = spec.get("build") if isinstance(spec, dict) else None
        if isinstance(build, dict) and build.get("modules"):
            return True
    return False


def _has_build(recipe: Recipe) -> bool:
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        if isinstance(spec, dict) and isinstance(spec.get("build"), dict):
            return True
    return False


def _has_dkms(recipe: Recipe) -> bool:
    """是否有 ingredient 声明了 build.dkms：树外模块同样要 depmod 建索引。"""
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        build = spec.get("build") if isinstance(spec, dict) else None
        if isinstance(build, dict) and isinstance(build.get("dkms"), dict):
            return True
    return False


def _has_kbuild(recipe: Recipe) -> bool:
    """是否有 ingredient 声明了 build.kbuild：汇总的 vendor_dlkm 模块树要 depmod 建索引。"""
    for spec in (recipe.inputs.get("ingredient") or {}).values():
        build = spec.get("build") if isinstance(spec, dict) else None
        if isinstance(build, dict) and isinstance(build.get("kbuild"), dict):
            return True
    return False


def _rootfs_declared(recipe: Recipe) -> bool:
    return isinstance(recipe.data.get("rootfs"), dict)
