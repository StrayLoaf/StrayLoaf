#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""从 Windows ADK 的 WinPE 附加包生成 arm64 引导树。

ADK 的 Windows PE 附加包是 Burn 引导器：安装包本身只有组件清单，各组件按需从微软
CDN 下载。本脚本读清单，只取 Boot Files、wims 与 Scripts 三组，用 msiextract 解出
``<arch>/Media`` 模板与 ``winpe.wim``，再补一份 BCD，产物目录直接作为 pantry 的 ``dir:``
来源。

BCD 的 ramdisk 绑定原本由 ``bcdedit`` 在 ``copype`` 之后写入，ADK 的 ``BCDTemplate``
里只有这份模板本身。这里按 Windows 11 24H2 ARM64 安装介质的 ``efi/microsoft/boot/bcd``
补齐：建一个 0x30000000 类型的选项对象（31000003 为启动设备、32000004 为
``\\boot\\boot.sdi``），再把条目的设备与系统设备写成指向该对象的 ramdisk 设备块。
设备块的布局逐字节对照过参照 BCD，字段含义取自 bcdeditmod 收录的 ``bcd.h``。

示例：

    python3 tools/host/windows/winpe-bootstrap.py \\
        --cache .tmp/winpe-bootstrap --output pantry/dby-w09/winpe-arm64

产物目录的指纹写进配方的 ``tree:`` 字段：

    uv run python -c 'import sys; from pathlib import Path; \\
        from gloves.digest import tree_digest; \\
        print(tree_digest(Path(sys.argv[1]), content=True))' <产物目录>
"""

import argparse
import re
import shutil
import struct
import subprocess
import sys
import urllib.parse
from pathlib import Path

# Windows PE 附加包的固定入口：ADK 10.1.26100.9457（2026 年 9 月）
DEFAULT_LINK = "2289981"
# 只取这三组：引导文件（含 Media 模板）、wim 本体、copype 一类脚本
PACKAGES = (
    "package_WindowsPEBootFilesOnecoreUAP_x86_en_us",
    "package_WindowsPEwimsDesktopEditions_x86_en_us",
    "package_WindowsPEScripts_x86_en_us",
)
# 每次解包与裁切都要用到的宿主工具与对应的包
TOOLS = (
    ("curl", "curl"),
    ("7z", "p7zip"),
    ("msiextract", "msitools"),
    ("hivexregedit", "hivex"),
)
# BCD 里 WinPE 条目的对象 GUID 与 ramdisk 选项对象 GUID，与 bcdedit 的取值一致
PE_ENTRY = "{7619dcc9-fafe-11d9-b411-000476eba25f}"
BOOTMGR_ENTRY = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}"
RAMDISK_OPTIONS = "{7619dcc8-fafe-11d9-b411-000476eba25f}"
BOOTLOADER_SETTINGS = "{6efb52bf-1766-41db-a6b3-0ee5eff72bd7}"
ZERO_GUID = "{00000000-0000-0000-0000-000000000000}"
# 设备块的枚举值，取自 bcdeditmod 收录的 bcd.h：启动设备与 ramdisk 分属两层
BOOT = 5
BLOCK_IO = 0
RAM_DISK = 3
NEEDS_CREATION = 1
# 启动环境设备体的联合体最大成员是 PARTITION_IDENTIFIER_EX，固定 56 字节
BODY_SIZE = 56
# BootMenuPolicy（250000c2）：参照 BCD 存成 8 字节的 1，即标准菜单；整数元素按 1 字节写
# 时 bootmgr 判定的长度与它自己读的 ULONG64 不一致
BOOT_MENU_POLICY = b"\x01" + b"\x00" * 7


def run(argv: list[str], **kwargs) -> subprocess.CompletedProcess:
    """执行外部命令，非零退出即终止，错误信息附最后一行输出。"""
    result = subprocess.run(argv, capture_output=True, text=True, check=False, **kwargs)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise SystemExit(f"命令失败 ({' '.join(argv)}): {detail[-1] if detail else '无输出'}")
    return result


def fetch(url: str, target: Path) -> Path:
    """按 URL 下载到 target，已存在且非空时跳过下载。"""
    if target.is_file() and target.stat().st_size > 0:
        return target
    target.parent.mkdir(parents=True, exist_ok=True)
    print(f"下载 {url}")
    result = subprocess.run(
        ["curl", "-sSL", "--fail", "--max-time", "3600", "-o", str(target), url],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0 or not target.is_file():
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise SystemExit(f"下载失败 {url}: {detail[-1] if detail else '无输出'}")
    return target


def resolve_link(link_id: str) -> str:
    """把 fwlink 换成实际文件地址，CDN 前缀由它得出。"""
    result = run(
        ["curl", "-sSIL", "--max-time", "60", f"https://go.microsoft.com/fwlink/?linkid={link_id}"]
    )
    for line in result.stdout.splitlines():
        if line.lower().startswith("location:"):
            url = line.split(":", 1)[1].strip()
            if url.endswith(".exe"):
                return url
    raise SystemExit(f"fwlink {link_id} 没有指向安装包")


def burn_manifest(setup: Path, cache: Path) -> list[tuple[str, str, int]]:
    """解出 Burn 引导器的组件清单，返回 (包名, 文件路径, 字节数)。"""
    unpacked = cache / "setup"
    if not unpacked.is_dir():
        run(["7z", "x", "-y", str(setup), f"-o{unpacked}"])
    # 清单是 UTF-16 的 XML，文件名由 Burn 决定，按内容识别
    for candidate in sorted(unpacked.iterdir()):
        if not candidate.is_file():
            continue
        raw = candidate.read_bytes()
        # 前面还有 WixBundleProperties 一类节点，只检查开头一段会漏掉清单本身
        text = raw.decode("utf-16-le", errors="replace")
        if "WixPayloadProperties" not in text:
            continue
        rows = re.findall(r"<WixPayloadProperties ([^>]*)", text)
        if not rows:
            continue
        entries = []
        for row in rows:
            attrs = dict(re.findall(r'([A-Za-z]+)="([^"]*)"', row))
            package = attrs.get("Package", "")
            name = attrs.get("Name", "")
            if package in PACKAGES and name:
                entries.append((package, name, int(attrs.get("Size", "0"))))
        if entries:
            return entries
    raise SystemExit("组件清单里没有 Windows PE 的文件项")


def download_payloads(base: str, entries: list[tuple[str, str, int]], cache: Path) -> Path:
    """下载清单里的文件，返回 msi 与 cab 所在的目录。"""
    target = cache / "installers"
    target.mkdir(parents=True, exist_ok=True)
    for _package, name, _size in entries:
        relative = name.replace("\\", "/")
        local = target / relative.rsplit("/", 1)[-1]
        fetch(f"{base}/{urllib.parse.quote(relative)}", local)
    return target


def extract_msi(msi: Path, workdir: Path) -> Path:
    """用 msiextract 还原安装包里的目录结构，返回解包根目录。"""
    if workdir.is_dir():
        shutil.rmtree(workdir)
    workdir.mkdir(parents=True)
    run(["msiextract", "-C", str(workdir), str(msi)])
    return workdir


def guid_bytes(guid: str) -> bytes:
    raw = bytes.fromhex(guid.replace("{", "").replace("}", "").replace("-", ""))
    return raw[0:4][::-1] + raw[4:6][::-1] + raw[6:8][::-1] + raw[8:16]


def device_header(device_type: int, flags: int, size: int, pad: int = 0) -> bytes:
    """启动环境设备的前 16 字节：类型、标志、本块长度与保留字段，全小端。"""
    return struct.pack("<IIII", device_type, flags, size, pad)


def fixed_device(device_type: int, body: bytes = b"") -> bytes:
    """定长设备：体按联合体的最大成员补齐，长度写进头部。"""
    return device_header(device_type, 0, 16 + BODY_SIZE) + body.ljust(BODY_SIZE, b"\x00")


def boot_device() -> bytes:
    """启动设备，也就是 bootmgfw.efi 装入时所在的设备。"""
    return guid_bytes(ZERO_GUID) + fixed_device(BOOT)


def ramdisk_device(path: str) -> bytes:
    """ramdisk 设备：附加选项指向 ramdisk 选项对象，文件从启动设备上按路径读取。

    布局照 Windows 11 24H2 ARM64 安装介质的 BCD 逐字节核对：附加选项 GUID、
    BLOCK_IO 头部、RAM_DISK 的三个数、FILE_PATH，最后是内嵌的启动设备与路径。
    FILE_PATH 的 Length 从 Version 字段算到设备块末尾，bootmgr 凭它定位内嵌设备。
    """
    wide = path.encode("utf-16-le") + b"\x00\x00"
    parent = fixed_device(BOOT)
    # FILE_PATH 三字段是版本、本段长度与内嵌设备的类型，长度从 Version 算到块末尾
    file_path = struct.pack("<III", 1, 12 + len(parent) + len(wide), BOOT) + parent + wide
    body = struct.pack("<I", RAM_DISK) + struct.pack("<QQI", 0, 0, 0) + file_path
    return (
        guid_bytes(RAMDISK_OPTIONS) + device_header(BLOCK_IO, NEEDS_CREATION, 16 + len(body)) + body
    )


def hex_binary(data: bytes) -> str:
    return "hex(3):" + ",".join(f"{b:02x}" for b in data)


def reg_string(value: str) -> str:
    """按 .reg 的数据段写法输出 REG_SZ，反斜杠需要转义。"""
    return '"' + value.replace("\\", "\\\\") + '"'


def multi_sz(values: list[str]) -> str:
    """REG_MULTI_SZ：每项以 NUL 结尾，整串再补一个 NUL。"""
    text = "".join(value + "\x00" for value in values) + "\x00"
    return "hex(7):" + ",".join(f"{b:02x}" for b in text.encode("utf-16-le"))


def bcd_reg(image: str, sdi: str) -> str:
    """产出要合并进模板的 .reg 正文。

    模板里那个 osloader 对象带有 42 段的旧式路径（指向 winload.exe），无法用
    hivexregedit 删值，因此 WinPE 条目另建对象，GUID 取安装介质里的同一对：
    ``{7619dcc8}`` 存 ramdisk 选项，``{7619dcc9}`` 存条目本体。菜单项、默认项
    与等待时长写在 ``{bootmgr}`` 上，指向新建的条目。
    """
    ramdisk = hex_binary(ramdisk_device(image))
    objects = {
        RAMDISK_OPTIONS: (
            0x30000000,
            {
                "31000003": hex_binary(boot_device()),
                "32000004": reg_string(sdi),
            },
        ),
        PE_ENTRY: (
            0x10200003,
            {
                "11000001": ramdisk,
                "21000001": ramdisk,
                "12000002": reg_string(r"\windows\system32\boot\winload.efi"),
                "12000004": reg_string("Windows PE (ARM64)"),
                "12000005": reg_string("en-US"),
                "14000006": multi_sz([BOOTLOADER_SETTINGS]),
                "22000002": reg_string(r"\windows"),
                "250000c2": hex_binary(BOOT_MENU_POLICY),
                "26000010": hex_binary(b"\x01"),
                "26000022": hex_binary(b"\x01"),
                "260000b0": hex_binary(b"\x00"),
            },
        ),
    }

    lines = ["Windows Registry Editor Version 5.00", ""]
    for guid, (kind, elements) in objects.items():
        # hivexregedit 不会创建中间父键，新对象的每一层键都要单独占一段
        lines.extend([f"[\\Objects\\{guid}]", ""])
        lines.extend([f"[\\Objects\\{guid}\\Description]", f'"Type"=dword:{kind:08x}', ""])
        lines.extend([f"[\\Objects\\{guid}\\Elements]", ""])
        for element, value in elements.items():
            lines.extend([f"[\\Objects\\{guid}\\Elements\\{element}]", f'"Element"={value}', ""])

    # 菜单顺序只接受 application 对象；默认项、旧式顺序与等待时长一并写好
    for element, value in (
        ("24000001", multi_sz([PE_ENTRY])),
        ("23000003", reg_string(PE_ENTRY)),
        ("25000004", hex_binary(b"\x1e")),
    ):
        lines.extend(
            [f"[\\Objects\\{BOOTMGR_ENTRY}\\Elements\\{element}]", f'"Element"={value}', ""]
        )
    return "\n".join(lines)


def write_bcd(template: Path, target: Path, image: str, sdi: str) -> None:
    """由 BCDTemplate 派生一份 BCD，内容照 Windows 安装介质的 BCD 重写。"""
    target.write_bytes(template.read_bytes())
    reg = target.with_suffix(".reg")
    reg.write_text(bcd_reg(image, sdi), encoding="utf-8")
    run(["hivexregedit", "--merge", str(target), str(reg)])
    reg.unlink()


def assemble(media: Path, wim: Path, output: Path) -> None:
    """把 Media 模板、winpe.wim 与 BCD 拼成一棵可作 ESP 的树。"""
    if not media.is_dir():
        raise SystemExit(f"安装包里没有 Media 模板: {media}")
    if not wim.is_file():
        raise SystemExit(f"缺少 winpe.wim: {wim}")

    if output.exists():
        shutil.rmtree(output)
    output.mkdir(parents=True)
    shutil.copytree(media, output, dirs_exist_ok=True)
    (output / "sources").mkdir(exist_ok=True)
    shutil.copyfile(wim, output / "sources" / "boot.wim")

    boot = output / "EFI" / "Microsoft" / "Boot"
    # 同目录的 bootmgr.efi 与 EFI/Boot/bootaa64.efi 是同一个程序的两个名字，引导时按后者
    shutil.copyfile(output / "bootmgr.efi", boot / "bootmgfw.efi")
    write_bcd(boot / "BCDTemplate", boot / "BCD", r"\sources\boot.wim", r"\boot\boot.sdi")
    (boot / "BCDTemplate").unlink()


def main() -> None:
    parser = argparse.ArgumentParser(description="从 Windows ADK 的 WinPE 附加包生成 arm64 引导树")
    parser.add_argument("--output", required=True, help="产物目录，直接作 pantry 的 dir: 来源")
    parser.add_argument("--cache", default=".tmp/winpe-bootstrap", help="下载与解包缓存目录")
    parser.add_argument("--link-id", default=DEFAULT_LINK, help="ADK WinPE 附加包的 fwlink 编号")
    parser.add_argument("--arch", default="arm64", help="目标架构，须是安装包里带的一份")
    parser.add_argument("--boot-wim", help="换用外部的 boot.wim，如 Windows 安装介质里的 Setup PE")
    args = parser.parse_args()
    media: Path | None = None
    wim: Path | None = None

    for tool, package in TOOLS:
        if shutil.which(tool) is None:
            raise SystemExit(f"缺少 {tool}（{package}）")

    cache = Path(args.cache)
    cache.mkdir(parents=True, exist_ok=True)
    setup_url = resolve_link(args.link_id)
    setup = fetch(setup_url, cache / "adkwinpesetup.exe")
    base = setup_url.rsplit("/", 1)[0]
    entries = burn_manifest(setup, cache)
    installers = download_payloads(base, entries, cache)

    for msi in sorted(installers.glob("*.msi")):
        # Media 模板在 Boot Files 包，wim 在 wims 包，两棵解包树需要分别遍历
        workdir = cache / f"msi-{msi.stem}"
        root = extract_msi(msi, workdir)
        for candidate in root.rglob(args.arch):
            if media is None and (candidate / "Media").is_dir():
                media = candidate / "Media"
            if wim is None and (candidate / "en-us" / "winpe.wim").is_file():
                wim = candidate / "en-us" / "winpe.wim"
        if media is not None and wim is not None:
            break
    if media is None or wim is None:
        raise SystemExit(f"安装包里没有 {args.arch} 的 Media 模板或 winpe.wim")

    output = Path(args.output)
    assemble(media, Path(args.boot_wim) if args.boot_wim else wim, output)
    print(f"已生成 {output}")
    print("按名字核对产物（写进配方的 tree: 字段）：")
    print(
        f"  uv run python -c 'import sys; from pathlib import Path; "
        f"from gloves.digest import tree_digest; "
        f"print(tree_digest(Path(sys.argv[1]), content=True))' {output}"
    )


if __name__ == "__main__":
    sys.exit(main())
