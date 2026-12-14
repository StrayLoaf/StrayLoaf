#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""从厂商 xbl.img 提取 EDK2 平台要用的 DXE 驱动、依赖表达式与 uefiplat.cfg。

xbl.img 是 AArch64 ELF64，一个 PT_LOAD 段里放着固件卷；FV 中
``9E21FD93-9C72-4C15-8C4B-E77F1DB2D792`` 文件用 GUID_DEFINED 节装 gzip 压缩的 DXE 固件卷，
``DDE58710-41CD-4306-DBFB-3FA90BB1D2DD`` 文件带 ``uefiplat.cfg``。后者是 XBL 的内存映射与
配置参数，导出到 ``--meta-dir`` 备查，不参与 FV 打包。

产物布局与 edk2-msm 的两份 FDF 片段写法一致：

    <out-dir>/<UI>/<UI>.efi
    <out-dir>/<UI>/<UI>.depex       # 厂商镜像带 DXE_DEPEX 节时写出
    <config-dir>/<文件名>            # FREEFORM + UI + RAW 的配置档

配置档是厂商栈在运行时按 **UI 名**查找的 FREEFORM 文件：loader 枚举全部固件卷句柄，
读每个文件的 UI 节（类型 0x15）与请求的名字比对，命中后再读取 RAW 节（类型 0x19）。
厂商固件卷里有四项，本仓库的 FDF 此前一项都没有打进；缺少 ``SecParti.cfg`` 时 UFSDxe 的
``ConfigStorPartitions`` 会在 ``OpenParser failed`` 处失败，其余三项留给后续打包的厂商模块。
名字与 GUID 一并校验，打进 FDF 的 ``FILE FREEFORM`` 沿用厂商 GUID。

期望清单来自 edk2-msm ``e1952621f419`` 的 ``Platform/Qualcomm/sm8250/dxe.fdf.inc`` 28 项，
加上 ``Platform/Huawei/sm8250/dby-w09.fdf.inc`` 里的 ``ButtonsDxe``、``UsbInitDxe``、
``ChargerExDxe`` 与 ``SdccDxe``。``UsbInitDxe`` 负责把 USB 核心配置成设备模式，
``ChargerExDxe`` 提供 ``UsbConfigDxe`` 在入口处查询的 ``gChargerExProtocolGuid``；
``SdccDxe`` 是 SD 卡控制器驱动，SimpleInit 靠它读到卡上 rootfs 里的内核与 initramfs。
几项在 edk2-msm 的 sm8250 清单里都没有，本机 XBL 的固件卷里有。清单写在下面，导出时逐条
比对，缺项或 GUID 不符时终止并列出差异；配置档按同一原则核对名字与 GUID。

内容未变时不重写目标文件，同一份 xbl.img 反复提取的产物 mtime 与字节都不变，构建结果因此
与执行次数无关。配方以 ``python3`` 直接调用本脚本，依赖只有标准库。

用法：

    python3 tools/host/qcom/xbl-fv.py dump/loaf/xbl.img \\
        --out-dir Platform/EFI_Binaries/Drivers/sm8250 \\
        --config-dir Platform/EFI_Binaries/Configs/sm8250 --meta-dir .meta
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Never

# 固件卷与 FFS 的头部字段位置，定义见 PI 规范卷 3
FV_SIGNATURE = b"_FVH"
FV_SIGNATURE_OFFSET = 0x28
FV_LENGTH_OFFSET = 0x20
FV_HEADER_LENGTH_OFFSET = 0x30
FV_MIN_LENGTH = 0x48
FFS_HEADER_LENGTH = 24
FFS_EXTENDED_HEADER_LENGTH = 32
FFS_EXTENDED_SIZE = 0xFFFFFF
SECTION_HEADER_LENGTH = 4
SECTION_EXTENDED_HEADER_LENGTH = 12
SECTION_EXTENDED_SIZE = 0xFFFFFF

FILE_TYPE_DRIVER = 0x07
FILE_TYPE_PAD = 0xF0
SECTION_GUID_DEFINED = 0x02
SECTION_PE32 = 0x10
SECTION_DXE_DEPEX = 0x13
SECTION_UI = 0x15
SECTION_RAW = 0x19

GZIP_MAGIC = b"\x1f\x8b"
ELF_MAGIC = b"\x7fELF"
ELF_CLASS64 = 2
PT_LOAD = 1

DXE_VOLUME_FILE = "9E21FD93-9C72-4C15-8C4B-E77F1DB2D792"
UEFIPLAT_FILE = "DDE58710-41CD-4306-DBFB-3FA90BB1D2DD"
UEFIPLAT_SIZE = 8153
# 本机 XBL 用这枚 GUID 标记 gzip 压缩节，解出的是完整固件卷
GZIP_SECTION_GUID = "1D301FE9-BE79-4353-91C2-D23BC959AE0C"

SMEM_GUID = "F4E5C7D0-D239-47CB-AACD-7F66EF763238"
SPMI_GUID = "FA5F306B-F47D-4AC4-A47D-882F8204EC30"

# 运行时按 UI 名查找的配置档，GUID 取自厂商 DXE 固件卷
CONFIGS: tuple[tuple[str, str], ...] = (
    ("SecParti.cfg", "A1E235DE-E825-4591-9623-C43175811826"),
    ("uefipil.cfg", "21E9BDD9-6C3F-4F10-84A5-BBEC322741F1"),
    ("QcomChargerCfg.cfg", "45FE4B7C-150C-45DA-A021-4BEB2048EC6F"),
    ("BATTERY.PROVISION", "F780C779-DD7C-47CD-BD1A-5EB414C51704"),
)

DRIVERS: tuple[tuple[str, str], ...] = (
    ("ButtonsDxe", "5BD181DB-0487-4F1A-AE73-820E165611B3"),
    ("ChargerExDxe", "2E3042F3-2BB9-463F-8866-56D75B7C4AB0"),
    ("ChipInfo", "10E193DF-9966-44E7-B17C-59DD831E20FC"),
    ("ClockDxe", "4DB5DEA6-5302-4D1A-8A82-677A683B0D29"),
    ("CmdDbDxe", "ABA01FF8-2CCB-4E12-8B2E-CD3F4A742993"),
    ("DALSys", "8E9BD160-B184-11DF-94E2-0800200C9A66"),
    ("DALTLMM", "8681CC5A-0DF6-441E-B4B8-E915C538F067"),
    ("DDRInfoDxe", "7DB0793A-4402-4BE1-906E-D0FABAD2707E"),
    ("HALIOMMU", "9A00771F-36D4-4DD5-8916-C48ED9B16B86"),
    ("HWIODxeDriver", "AF9763A2-033B-4109-8E17-56A98D380C92"),
    ("I2C", "04DE8591-D2B3-4077-BBBE-B12070094EB6"),
    ("NpaDxe", "CB29F4D1-7F37-4692-A416-93E82E219711"),
    ("PlatformInfoDxeDriver", "B105211B-BBBD-4ADD-A3B0-D1CF4A52154C"),
    ("PmicDxe", "5776232E-082D-4B75-9A0E-FE1D13F7A5D9"),
    ("PwrUtilsDxe", "0401B830-BFF9-44A2-A5F6-95734A33C017"),
    ("ResetRuntimeDxe", "3AE17DB7-3CC5-4B89-9304-9549211057EF"),
    ("RpmhDxe", "CB29F4D1-7F37-4692-A416-93E82E219766"),
    ("ScmDxe", "2D7A83E3-E343-4FFB-9109-631F2EE11694"),
    ("SdccDxe", "F10F76DB-42C1-533F-34A8-69BE24653110"),
    ("ShmBridgeDxe", "9C1EB71F-DD6C-4ED5-9F6A-5CC0CA789F16"),
    ("SmemDxe", "F541D663-4A48-40AA-AABF-FF158CCAE34C"),
    ("SPMI", "2A7B4BEF-80CD-49E1-B473-374BA4D673FC"),
    ("TzDxe", "6925FAD3-E243-4B69-AD61-3F978C8ABC60"),
    ("UFSDxe", "0D35CD8E-97EA-4F9A-96AF-0F0D89F76567"),
    ("ULogDxe", "E43128A8-8692-42B6-8AFA-676158578D18"),
    ("UsbConfigDxe", "CD823A4D-7DEC-4531-AE5D-4134FA4127B8"),
    ("UsbfnDwc3Dxe", "94F8A6A7-DC34-4101-88C1-99179CCEAE83"),
    ("UsbInitDxe", "0A134F0E-075E-40B3-9C63-3B3906804663"),
    ("UsbPwrCtrlDxe", "11FAED4C-B21F-4D88-8E48-C4C28A1E50DF"),
    ("VcsDxe", "8BD3B475-401A-4B0B-9315-EDEE61A1EAE5"),
    ("XhciDxe", "B7F50E91-A759-412C-ADE4-DCD03E7F7C28"),
    ("XhciPciEmulation", "BEB12BEE-F6E1-11E1-9FB8-6C626DE4AEB1"),
)


def fail(message: str) -> Never:
    raise SystemExit(f"xbl-fv: {message}")


def u24(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset : offset + 3], "little")


def guid_text(data: bytes, offset: int) -> str:
    data1, data2, data3 = struct.unpack_from("<IHH", data, offset)
    tail = data[offset + 8 : offset + 16].hex().upper()
    return f"{data1:08X}-{data2:04X}-{data3:04X}-{tail[:4]}-{tail[4:]}"


def guid_bytes(text: str) -> bytes:
    """EFI GUID 的字节序：前三段小端，后两段按书写顺序。"""
    data1, data2, data3, data4, data5 = text.split("-")
    header = struct.pack("<IHH", int(data1, 16), int(data2, 16), int(data3, 16))
    return header + bytes.fromhex(data4 + data5)


@dataclass(frozen=True)
class Section:
    kind: int
    start: int
    size: int
    header: int

    def payload(self, image: bytes) -> bytes:
        return image[self.start + self.header : self.start + self.size]


@dataclass(frozen=True)
class File:
    guid: str
    kind: int
    sections: tuple[Section, ...]


@dataclass(frozen=True)
class Driver:
    ui: str
    guid: str
    efi: bytes
    depex: bytes | None


@dataclass(frozen=True)
class Config:
    guid: str
    data: bytes


def load_segments(data: bytes) -> list[tuple[int, int]]:
    """返回 PT_LOAD 段的文件偏移与长度。

    xbl.img 只可能是 AArch64 ELF64。宿主侧脚本由配方以 ``python3`` 调用，因此这里按标准库
    读定长字段，不引入 pyelftools。
    """
    if data[:4] != ELF_MAGIC or data[4] != ELF_CLASS64:
        fail("输入不是 ELF64 镜像")
    (program_offset,) = struct.unpack_from("<Q", data, 0x20)
    entry_size, count = struct.unpack_from("<HH", data, 0x36)
    segments: list[tuple[int, int]] = []
    for index in range(count):
        offset = program_offset + index * entry_size
        (kind,) = struct.unpack_from("<I", data, offset)
        if kind != PT_LOAD:
            continue
        p_offset, _, _, p_filesz = struct.unpack_from("<QQQQ", data, offset + 8)
        segments.append((p_offset, p_filesz))
    return segments


def find_fv(data: bytes, begin: int, end: int) -> tuple[int, int] | None:
    """在区间内定位固件卷，返回起点与长度；没有合规签名时返回 None。"""
    position = data.find(FV_SIGNATURE, begin, end)
    while position >= 0:
        offset = position - FV_SIGNATURE_OFFSET
        if offset >= begin:
            (length,) = struct.unpack_from("<Q", data, offset + FV_LENGTH_OFFSET)
            if FV_MIN_LENGTH <= length <= end - offset:
                return offset, length
        position = data.find(FV_SIGNATURE, position + 4, end)
    return None


def require_fv(data: bytes, begin: int, end: int, label: str) -> tuple[int, int]:
    found = find_fv(data, begin, end)
    if found is None:
        fail(f"{label}里找不到固件卷")
    return found


def find_image_fv(data: bytes) -> tuple[int, int]:
    """固件卷在 ELF 的某个 PT_LOAD 段内，从段表定位而不是扫描整个文件。"""
    for begin, size in load_segments(data):
        end = begin + size
        if size == 0 or end > len(data):
            continue
        found = find_fv(data, begin, end)
        if found is not None:
            return found
    fail("程序头段中找不到固件卷")


def fv_body(data: bytes, start: int, length: int) -> tuple[int, int]:
    (header_length,) = struct.unpack_from("<H", data, start + FV_HEADER_LENGTH_OFFSET)
    return start + header_length, start + length


def read_sections(data: bytes, start: int, end: int) -> tuple[Section, ...]:
    sections: list[Section] = []
    offset = start
    while offset + SECTION_HEADER_LENGTH <= end:
        size = u24(data, offset)
        kind = data[offset + 3]
        header = SECTION_HEADER_LENGTH
        if size == SECTION_EXTENDED_SIZE:
            (size,) = struct.unpack_from("<Q", data, offset + 4)
            header = SECTION_EXTENDED_HEADER_LENGTH
        if size < header or offset + size > end:
            fail(f"节长度 {size} 越出 FFS 文件 ({offset:#x})")
        sections.append(Section(kind, offset, size, header))
        offset = (offset + size + 3) & ~3
    return tuple(sections)


def read_files(data: bytes, start: int, end: int) -> tuple[File, ...]:
    files: list[File] = []
    offset = start
    while offset + FFS_HEADER_LENGTH <= end:
        # 固件卷剩余空间是全 0xFF，整段 FFS 头为 0xFF 即到末尾；
        # PAD 文件（类型 0xF0，名字为全 F）带真实长度，按普通文件跳过
        if data[offset : offset + FFS_HEADER_LENGTH] == b"\xff" * FFS_HEADER_LENGTH:
            break
        guid = guid_text(data, offset)
        kind = data[offset + 18]
        size = u24(data, offset + 20)
        header = FFS_HEADER_LENGTH
        if size == FFS_EXTENDED_SIZE:
            (size,) = struct.unpack_from("<Q", data, offset + 24)
            header = FFS_EXTENDED_HEADER_LENGTH
        if size < header or offset + size > end:
            fail(f"FFS 文件 {guid} 的长度 {size} 越出固件卷")
        # PAD 文件只占位，体内没有节结构，内容是 0xFF
        sections = (
            () if kind == FILE_TYPE_PAD else read_sections(data, offset + header, offset + size)
        )
        files.append(File(guid, kind, sections))
        offset = (offset + size + 7) & ~7
    return tuple(files)


def gunzip(payload: bytes, label: str) -> bytes:
    if payload[:2] != GZIP_MAGIC:
        fail(f"{label} 不是 gzip 流")
    # 压缩节尾部带填充，用 decompressobj 读到流结束即可
    stream = zlib.decompressobj(16 + zlib.MAX_WBITS)
    try:
        return stream.decompress(payload) + stream.flush()
    except zlib.error as exc:
        fail(f"{label} 解压失败: {exc}")


def dxe_volume(data: bytes, files: tuple[File, ...]) -> tuple[bytes, int, int]:
    """解出 DXE 固件卷，返回卷数据、起点与长度。"""
    for file in files:
        if file.guid != DXE_VOLUME_FILE:
            continue
        for section in file.sections:
            if section.kind != SECTION_GUID_DEFINED:
                continue
            if guid_text(data, section.start + section.header) != GZIP_SECTION_GUID:
                continue
            (data_offset,) = struct.unpack_from("<H", data, section.start + section.header + 16)
            payload = data[section.start + data_offset : section.start + section.size]
            raw = gunzip(payload, DXE_VOLUME_FILE)
            start, length = require_fv(raw, 0, len(raw), "解压后的 DXE 固件卷")
            return raw, start, length
    fail(f"找不到 {DXE_VOLUME_FILE} 的压缩节")


def ui_name(data: bytes, section: Section) -> str:
    text = section.payload(data)
    return text[: len(text) - len(text) % 2].decode("utf-16le").rstrip("\x00")


def collect_drivers(data: bytes, files: tuple[File, ...]) -> dict[str, Driver]:
    drivers: dict[str, Driver] = {}
    for file in files:
        pe32: Section | None = None
        depex: Section | None = None
        ui: str | None = None
        for section in file.sections:
            if section.kind == SECTION_PE32:
                pe32 = section
            elif section.kind == SECTION_DXE_DEPEX:
                depex = section
            elif section.kind == SECTION_UI:
                ui = ui_name(data, section)
        if pe32 is None or ui is None:
            continue
        drivers[ui] = Driver(
            ui=ui,
            guid=file.guid,
            efi=pe32.payload(data),
            depex=None if depex is None else depex.payload(data),
        )
    return drivers


def collect_configs(data: bytes, files: tuple[File, ...]) -> dict[str, Config]:
    """按 UI 名收集带 RAW 节的配置档，与 loader 的查找方式一致。"""
    configs: dict[str, Config] = {}
    for file in files:
        ui: str | None = None
        raw: bytes | None = None
        for section in file.sections:
            if section.kind == SECTION_UI:
                ui = ui_name(data, section)
            elif section.kind == SECTION_RAW and raw is None:
                raw = section.payload(data)
        if ui is None or raw is None:
            continue
        configs[ui] = Config(guid=file.guid, data=raw)
    return configs


def check_configs(configs: dict[str, Config]) -> None:
    problems: list[str] = []
    for name, guid in CONFIGS:
        config = configs.get(name)
        if config is None:
            problems.append(f"{name}: 固件卷里没有带 UI 与 RAW 节的文件")
        elif config.guid != guid:
            problems.append(f"{name}: 期望 GUID {guid}，镜像里为 {config.guid}")
    if problems:
        detail = "\n  ".join(problems)
        fail(f"配置档与 FDF 清单不一致（{len(problems)} 处）:\n  {detail}")


def check_drivers(drivers: dict[str, Driver]) -> None:
    problems: list[str] = []
    for ui, guid in DRIVERS:
        driver = drivers.get(ui)
        if driver is None:
            problems.append(f"{ui}: 固件卷里没有带 PE32 与 UI 的文件")
        elif driver.guid != guid:
            problems.append(f"{ui}: 期望 GUID {guid}，镜像里为 {driver.guid}")
    if problems:
        detail = "\n  ".join(problems)
        fail(f"提取结果与 FDF 清单不一致（{len(problems)} 处）:\n  {detail}")
    depex = drivers["UFSDxe"].depex
    expected = b"\x02" + guid_bytes(SMEM_GUID) + b"\x02" + guid_bytes(SPMI_GUID) + b"\x03\x08"
    if depex != expected:
        actual = "缺失" if depex is None else f"{len(depex)} 字节"
        fail(f"UFSDxe 的依赖表达式应为 SMEM AND SPMI（{len(expected)} 字节），实际 {actual}")


def write_if_changed(path: Path, payload: bytes) -> bool:
    if path.is_file() and path.read_bytes() == payload:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)
    return True


def find_uefiplat(data: bytes, files: tuple[File, ...]) -> bytes:
    for file in files:
        if file.guid != UEFIPLAT_FILE:
            continue
        for section in file.sections:
            if section.kind == SECTION_RAW:
                payload = section.payload(data)
                if len(payload) != UEFIPLAT_SIZE:
                    fail(f"uefiplat.cfg 应为 {UEFIPLAT_SIZE} 字节，实际 {len(payload)} 字节")
                return payload
    fail(f"找不到 {UEFIPLAT_FILE} 的 RAW 节")


def manifest_rows(drivers: dict[str, Driver]) -> str:
    lines = ["guid\tui\tefi_bytes\tefi_sha256\tdepex_bytes\tdepex_sha256"]
    for ui, guid in DRIVERS:
        driver = drivers[ui]
        efi_sha = hashlib.sha256(driver.efi).hexdigest()
        if driver.depex is None:
            lines.append(f"{guid}\t{ui}\t{len(driver.efi)}\t{efi_sha}\t-\t-")
        else:
            depex_sha = hashlib.sha256(driver.depex).hexdigest()
            lines.append(
                f"{guid}\t{ui}\t{len(driver.efi)}\t{efi_sha}\t{len(driver.depex)}\t{depex_sha}"
            )
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(
        description="从 xbl.img 提取 EDK2 平台需要的 DXE 驱动与 uefiplat.cfg",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="示例：\n"
        "  xbl-fv.py dump/loaf/xbl.img --out-dir Platform/EFI_Binaries/Drivers/sm8250\n",
    )
    parser.add_argument("image", type=Path, help="xbl.img 路径")
    parser.add_argument(
        "--out-dir",
        type=Path,
        default=Path("Platform/EFI_Binaries/Drivers/sm8250"),
        help="驱动的输出目录，缺省为 edk2-msm 的 sm8250 驱动目录",
    )
    parser.add_argument(
        "--config-dir",
        type=Path,
        default=Path("Platform/EFI_Binaries/Configs/sm8250"),
        help="配置档的输出目录，缺省为 edk2-msm 的 sm8250 配置目录",
    )
    parser.add_argument(
        "--meta-dir",
        type=Path,
        default=Path(".meta"),
        help="uefiplat.cfg 的输出目录，缺省 .meta",
    )
    parser.add_argument("--manifest", type=Path, help="清单 TSV 的输出路径")
    args = parser.parse_args()

    if not args.image.is_file():
        fail(f"找不到 {args.image}")
    data = args.image.read_bytes()

    start, length = find_image_fv(data)
    outer = read_files(data, *fv_body(data, start, length))
    inner, inner_start, inner_length = dxe_volume(data, outer)
    inner_files = read_files(inner, *fv_body(inner, inner_start, inner_length))
    drivers = collect_drivers(inner, inner_files)
    check_drivers(drivers)
    configs = collect_configs(inner, inner_files)
    check_configs(configs)

    written = skipped = 0
    for ui, _ in DRIVERS:
        driver = drivers[ui]
        targets = [(f"{ui}.efi", driver.efi)]
        if driver.depex is not None:
            targets.append((f"{ui}.depex", driver.depex))
        for name, payload in targets:
            if write_if_changed(args.out_dir / ui / name, payload):
                written += 1
            else:
                skipped += 1

    config_written = config_skipped = 0
    for name, _ in CONFIGS:
        if write_if_changed(args.config_dir / name, configs[name].data):
            config_written += 1
        else:
            config_skipped += 1

    uefiplat = find_uefiplat(data, outer)
    uefiplat_path = args.meta_dir / "uefiplat.cfg"
    uefiplat_changed = write_if_changed(uefiplat_path, uefiplat)

    if args.manifest is not None:
        text = manifest_rows(drivers)
        changed = write_if_changed(args.manifest, text.encode("utf-8"))
        print(f"{args.manifest}: {'已写入' if changed else '内容未变'}")

    drivers_with_pe32 = sum(
        1
        for file in inner_files
        if file.kind == FILE_TYPE_DRIVER
        and any(section.kind == SECTION_PE32 for section in file.sections)
    )
    print(
        f"外层固件卷 {length:,} 字节，DXE 固件卷 {inner_length:,} 字节，"
        f"驱动 {drivers_with_pe32} 个，清单内 {len(DRIVERS)} 个"
    )
    print(f"{args.out_dir}: 写入 {written} 个文件，跳过 {skipped} 个内容相同的文件")
    print(
        f"{args.config_dir}: 配置档 {len(CONFIGS)} 个，写入 {config_written} 个，"
        f"跳过 {config_skipped} 个内容相同的文件"
    )
    print(
        f"{uefiplat_path}: {len(uefiplat):,} 字节，{'已写入' if uefiplat_changed else '内容未变'}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
