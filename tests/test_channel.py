# SPDX-License-Identifier: GPL-3.0-or-later
"""设备通道：多台设备时的目标选择与 -s 的传递。

用例把 fastboot 与 adb 换成记录参数的脚本，核对每条命令都指名同一台设备。
"""

from __future__ import annotations

import os
from pathlib import Path

import pytest
from support import make_loaf, make_recipe

from gloves import channel
from gloves.cli import main
from gloves.errors import GlovesError
from gloves.ui import Ui

# 脚本按 $1 分辨设备枚举，其余命令只记录参数；getvar 与 shell 各有固定的回包
STUB = """#!/bin/sh
name=$(basename "$0")
printf '%s %s\\n' "$name" "$*" >> "$STUB_LOG"
case "$name $1" in
  "fastboot devices")
    {fastboot_devices}
    exit 0
    ;;
  "adb devices")
    echo "List of devices attached"
    {adb_devices}
    exit 0
    ;;
esac
case "$*" in
  *getvar*) {getvar} ;;
  *shell*) echo 1 ;;
esac
exit 0
"""


def getvar_stub(version: str | None) -> str:
    """getvar 的回包。``version`` 为 None 时模拟 ABL：只回 product，version 报不支持。"""
    if version is not None:
        return f'echo "version: {version}" >&2'
    fail = "getvar:version FAILED (remote: 'GetVar Variable Not found')"
    return "\n    ".join(
        [
            'case "$*" in',
            f'  *version*) echo "{fail}" >&2 ;;',
            "  *product*) echo 'product: kona' >&2 ;;",
            "esac",
        ]
    )


def stub_command(devices: list[str], version: str | None = "0.4") -> str:
    fastboot = "\n    ".join(f"printf '{serial}\\tfastboot\\n'" for serial in devices)
    adb = "\n    ".join(f"printf '{serial}\\tdevice\\n'" for serial in devices)
    return (
        STUB.replace("{fastboot_devices}", fastboot)
        .replace("{adb_devices}", adb)
        .replace("{getvar}", getvar_stub(version))
    )


def install(tmp_path: Path, monkeypatch, devices: list[str], version: str | None = "0.4") -> Path:
    """把两个脚本放进临时 PATH 的首位，返回它们的调用记录。"""
    binaries = tmp_path / "bin"
    binaries.mkdir()
    body = stub_command(devices, version)
    for name in ("fastboot", "adb"):
        path = binaries / name
        path.write_text(body, encoding="utf-8")
        path.chmod(0o755)
    log = tmp_path / "calls.log"
    log.write_text("", encoding="utf-8")
    monkeypatch.setenv("PATH", f"{binaries}{os.pathsep}{os.environ['PATH']}")
    monkeypatch.setenv("STUB_LOG", str(log))
    monkeypatch.delenv("ANDROID_SERIAL", raising=False)
    return log


def calls(log: Path, name: str) -> list[str]:
    lines = log.read_text(encoding="utf-8").splitlines()
    return [line.removeprefix(f"{name} ") for line in lines if line.startswith(f"{name} ")]


def ui() -> Ui:
    return Ui(color="never", quiet=True)


def test_多台设备未指名时终止(tmp_path: Path, monkeypatch) -> None:
    install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    with pytest.raises(GlovesError) as caught:
        channel.Fastboot(ui()).require()
    message = str(caught.value)
    assert "AAA111" in message and "BBB222" in message and "--serial" in message

    with pytest.raises(GlovesError):
        channel.Adb(ui()).require()


def test_指名的设备不在列表里时终止(tmp_path: Path, monkeypatch) -> None:
    install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    with pytest.raises(GlovesError) as caught:
        channel.Adb(ui(), serial="CCC333").require()
    assert "CCC333" in str(caught.value) and "AAA111" in str(caught.value)


def test_指定序列号后每条命令都带_s(tmp_path: Path, monkeypatch) -> None:
    log = install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    fastboot = channel.Fastboot(ui(), serial="BBB222")
    assert fastboot.require() == "BBB222"
    fastboot.erase("misc")
    fastboot.set_active("a")
    fastboot.reboot("system")

    issued = calls(log, "fastboot")
    # 枚举命令不带 -s，其余命令都指名，-s 排在子命令之前
    assert issued[0] == "devices"
    assert issued[1:] == [
        "-s BBB222 getvar version",
        "-s BBB222 erase misc",
        "-s BBB222 set_active a",
        "-s BBB222 reboot",
    ]


def test_adb_指定序列号后每条命令都带_s(tmp_path: Path, monkeypatch) -> None:
    log = install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    adb = channel.Adb(ui(), serial="AAA111")
    assert adb.require() == "AAA111"
    assert adb.run("getprop sys.boot_completed").strip() == "1"
    adb.reboot("bootloader")
    assert calls(log, "adb")[1:] == [
        "-s AAA111 shell getprop sys.boot_completed",
        "-s AAA111 reboot bootloader",
    ]


def test_无序列号的设备省略_s(tmp_path: Path, monkeypatch) -> None:
    """U-Boot 的 fastboot 后端不报 serialno，host 把它打印成十二个问号。"""
    log = install(tmp_path, monkeypatch, [channel.FASTBOOT_NO_SERIAL])
    fastboot = channel.Fastboot(ui())
    assert fastboot.require() is None
    fastboot.erase("misc")
    # 唯一的设备没有序列号时省略 -s，带上会匹配失败
    assert calls(log, "fastboot") == ["devices", "getvar version", "erase misc"]


def test_不实现_getvar_version_的_bootloader_仍可识别(tmp_path: Path, monkeypatch) -> None:
    """ABL 只回 product；判定回包存在就够了，只认 version 会把真机当成失步。"""
    log = install(tmp_path, monkeypatch, ["AAA111"], version=None)
    fastboot = channel.Fastboot(ui())
    assert fastboot.require() == "AAA111"
    fastboot.erase("misc")
    assert calls(log, "fastboot") == [
        "devices",
        "-s AAA111 getvar version",
        "-s AAA111 getvar product",
        "-s AAA111 erase misc",
    ]


def test_无序列号与其他设备并存时终止(tmp_path: Path, monkeypatch) -> None:
    install(tmp_path, monkeypatch, [channel.FASTBOOT_NO_SERIAL, "AAA111"])
    with pytest.raises(GlovesError) as caught:
        channel.Fastboot(ui()).require()
    message = str(caught.value)
    assert "AAA111" in message and "序列号未知" in message


def test_单台设备时缺省采用它(tmp_path: Path, monkeypatch) -> None:
    log = install(tmp_path, monkeypatch, ["AAA111"])
    adb = channel.Adb(ui())
    assert adb.require() == "AAA111"
    adb.run("true")
    assert calls(log, "adb")[1] == "-s AAA111 shell true"


def test_环境变量_ANDROID_SERIAL_选定设备(tmp_path: Path, monkeypatch) -> None:
    log = install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    monkeypatch.setenv("ANDROID_SERIAL", "BBB222")
    fastboot = channel.Fastboot(ui())
    assert fastboot.require() == "BBB222"
    fastboot.erase("misc")
    assert calls(log, "fastboot")[2] == "-s BBB222 erase misc"


def test_未选定设备时动作类命令拒绝执行(tmp_path: Path, monkeypatch) -> None:
    install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    with pytest.raises(GlovesError) as caught:
        channel.Adb(ui()).run("true")
    assert "require" in str(caught.value)


TWO_DEVICES = """
taste:
  transport: adb
  checks:
    - {name: boot-complete, run: getprop sys.boot_completed, expect_contains: "1"}
    - {name: vendor, run: "mount | grep ' /vendor '", expect_contains: "1"}
"""


def test_命令行_serial_传到每项检查(tmp_path: Path, monkeypatch, capsys) -> None:
    log = install(tmp_path, monkeypatch, ["AAA111", "BBB222"])
    make_recipe(tmp_path, "dby-w09/aosp16", TWO_DEVICES)
    make_loaf(tmp_path, "dby-w09/aosp16", {"fit": b"fit-data"})
    base = ["-r", str(tmp_path), "--color", "never", "taste", "dby-w09-aosp16"]

    # 未指名序列号时当场终止，第一台设备不会被默认选中
    assert main(base) == 1
    err = capsys.readouterr().err
    assert "AAA111" in err and "BBB222" in err
    assert calls(log, "adb") == ["devices"]

    log.write_text("", encoding="utf-8")
    assert main([*base, "--serial", "BBB222"]) == 0
    assert calls(log, "adb")[1:] == [
        "-s BBB222 shell getprop sys.boot_completed",
        "-s BBB222 shell mount | grep ' /vendor '",
    ]
