# SPDX-License-Identifier: GPL-3.0-or-later
"""xbl-fv.py 的提取用例：驱动清单、依赖表达式、配置档与 uefiplat.cfg。

用例读取本机从设备读出的 ``dump/loaf/xbl.img``，缺失时跳过并说明理由。厂商二进制的
解析结果按 FDF 清单核对，产物布局与 edk2-msm 的驱动目录一致。
"""

from __future__ import annotations

import hashlib
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "tools/host/qcom/xbl-fv.py"
XBL = ROOT / "dump/loaf/xbl.img"

# EFI GUID 的字节序：前三段小端，后两段按书写顺序
SMEM = bytes.fromhex("d0c7e5f439d2cb47aacd7f66ef763238")
SPMI = bytes.fromhex("6b305ffa7df4c44aa47d882f8204ec30")
UFS_DEPEX = b"\x02" + SMEM + b"\x02" + SPMI + b"\x03\x08"

# SdccDxe 的依赖表达式：Clock 与 Timer 两个架构协议都要在位，SimpleInit 靠这个驱动读 SD 卡
CLOCK = bytes.fromhex("e6fa1a245f886c4fa7eac28eab79c3e5")
TIMER = bytes.fromhex("b3ccba26426fd411bce70080c73c8881")
SDCC_DEPEX = b"\x02" + CLOCK + b"\x02" + TIMER + b"\x03\x08"

# 六个驱动的 FFS GUID，取自 edk2-msm 的 dxe.fdf.inc 与 dby-w09.fdf.inc
KNOWN_GUIDS = {
    "ButtonsDxe": "5BD181DB-0487-4F1A-AE73-820E165611B3",
    "ChargerExDxe": "2E3042F3-2BB9-463F-8866-56D75B7C4AB0",
    "SdccDxe": "F10F76DB-42C1-533F-34A8-69BE24653110",
    "UFSDxe": "0D35CD8E-97EA-4F9A-96AF-0F0D89F76567",
    "UsbInitDxe": "0A134F0E-075E-40B3-9C63-3B3906804663",
    "XhciPciEmulation": "BEB12BEE-F6E1-11E1-9FB8-6C626DE4AEB1",
}

# UsbInitDxe 的依赖表达式只有 USB_CONFIG：它要在 UsbConfigDxe 装好协议之后
# 才能把核心配置成设备模式
USB_CONFIG = bytes.fromhex("3fb022e750b2ce428ebd5bd51812d037")
USB_INIT_DEPEX = b"\x02" + USB_CONFIG + b"\x08"

# ChargerExDxe 的依赖表达式是 TRUE，任何时刻都可以派发；它提供 UsbConfigDxe
# 在入口处查询的 gChargerExProtocolGuid
CHARGER_EX_DEPEX = b"\x06\x08"

# 运行时按 UI 名查找的配置档：名字与字节数，取自厂商 DXE 固件卷
CONFIGS = {
    "SecParti.cfg": 4308,
    "uefipil.cfg": 5545,
    "QcomChargerCfg.cfg": 10987,
    "BATTERY.PROVISION": 65247,
}


def run(out: Path, config: Path, meta: Path, manifest: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            sys.executable,
            str(TOOL),
            str(XBL),
            "--out-dir",
            str(out),
            "--config-dir",
            str(config),
            "--meta-dir",
            str(meta),
            "--manifest",
            str(manifest),
        ],
        capture_output=True,
        text=True,
    )


def extract(
    tmp_path: Path,
) -> tuple[Path, Path, Path, Path, subprocess.CompletedProcess[str]]:
    if not XBL.is_file():
        pytest.skip(f"缺少 {XBL}，无法核对厂商固件")
    out = tmp_path / "drivers"
    config = tmp_path / "configs"
    meta = tmp_path / "meta"
    manifest = tmp_path / "manifest.tsv"
    result = run(out, config, meta, manifest)
    return out, config, meta, manifest, result


def test_提取的驱动与_FDF_清单一致(tmp_path: Path) -> None:
    out, config, _meta, manifest, result = extract(tmp_path)
    assert result.returncode == 0, result.stderr
    assert "驱动 87 个，清单内 32 个" in result.stdout

    folders = sorted(path.name for path in out.iterdir() if path.is_dir())
    assert len(folders) == 32
    for name in folders:
        assert (out / name / f"{name}.efi").is_file(), name

    # XhciDxe 没有依赖表达式，其余 31 个都有，与两份 FDF 的 SECTION 写法一致
    depex = sorted(path.stem for path in out.glob("*/*.depex"))
    assert len(depex) == 31
    assert "XhciDxe" not in depex
    assert (out / "UFSDxe/UFSDxe.depex").read_bytes() == UFS_DEPEX
    assert (out / "UsbInitDxe/UsbInitDxe.depex").read_bytes() == USB_INIT_DEPEX
    assert (out / "ChargerExDxe/ChargerExDxe.depex").read_bytes() == CHARGER_EX_DEPEX
    assert (out / "SdccDxe/SdccDxe.depex").read_bytes() == SDCC_DEPEX

    rows = [line.split("\t") for line in manifest.read_text(encoding="utf-8").splitlines()[1:]]
    assert len(rows) == 32
    by_ui = {row[1]: row for row in rows}
    for ui, guid in KNOWN_GUIDS.items():
        assert by_ui[ui][0] == guid
    efi = (out / "UFSDxe/UFSDxe.efi").read_bytes()
    assert by_ui["UFSDxe"][2] == str(len(efi))
    assert by_ui["UFSDxe"][3] == hashlib.sha256(efi).hexdigest()

    uefiplat = (_meta / "uefiplat.cfg").read_bytes()
    assert len(uefiplat) == 8153
    assert uefiplat.startswith(b"[Config]\nVersion = 3\n")

    # 配置档按 UI 名与厂商 GUID 核对，落盘文件名就是 UI 名
    assert sorted(path.name for path in config.iterdir()) == sorted(CONFIGS)
    for name, size in CONFIGS.items():
        assert (config / name).stat().st_size == size, name
    assert (config / "SecParti.cfg").read_bytes().startswith(b"##\n##  RPMB/GPT Partition")
    assert f"配置档 {len(CONFIGS)} 个，写入 {len(CONFIGS)} 个" in result.stdout


def test_重复执行不重写文件(tmp_path: Path) -> None:
    out, config, meta, manifest, result = extract(tmp_path)
    assert result.returncode == 0, result.stderr
    stamps = {
        path: path.stat().st_mtime_ns
        for path in [*out.rglob("*"), *config.rglob("*"), meta / "uefiplat.cfg", manifest]
    }

    again = run(out, config, meta, manifest)
    assert again.returncode == 0, again.stderr
    assert "写入 0 个文件" in again.stdout
    assert "写入 0 个，跳过 4 个" in again.stdout
    assert {path: path.stat().st_mtime_ns for path in stamps} == stamps


def test_输入不是_ELF_时终止(tmp_path: Path) -> None:
    image = tmp_path / "xbl.img"
    image.write_bytes(b"not an elf")
    result = subprocess.run(
        [sys.executable, str(TOOL), str(image), "--out-dir", str(tmp_path / "out")],
        capture_output=True,
        text=True,
    )
    assert result.returncode == 1
    assert "ELF64" in result.stderr
