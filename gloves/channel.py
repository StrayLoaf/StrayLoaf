# SPDX-License-Identifier: GPL-3.0-or-later
"""宿主侧设备通道：fastboot、EDL、adb 与 USB 网口上的 ssh。

serve 与 taste 共用这一层；每个通道先核对工具与设备，失败抛出 ``GlovesError`` 并带上
输出尾部。
"""

from __future__ import annotations

import os
import shutil
import subprocess
from collections.abc import Sequence
from pathlib import Path

from .errors import GlovesError
from .ui import Ui

# 单个命令的缺省上限；烧写整片 super 一类的大动作由调用方放宽
DEFAULT_TIMEOUT = 60
# edl 的扇区单位：`rs`/`ws` 的 LBA 以 4096 字节为单位（UFS 的逻辑块），与 512 字节扇区不同
EDL_SECTOR_SIZE = 4096
# gadget 应答判据的限时：正常回包在毫秒级，10 秒已是宽限
PROBE_TIMEOUT = 10
# 内核接管之后 USB 会话必然断开，发完 bootm 不等待回包
BOOT_TIMEOUT = 30
# ssh 的连接上限：设备侧没有 sshd 时缩短等待
CONNECT_TIMEOUT = 5
# 失败提示里保留的输出行数
TAIL_LINES = 8
# 大镜像的传输下限速度：16 GiB 的 super 按它估出更长的超时上限
TRANSFER_FLOOR = 20 << 20
FASTBOOT_NO_SERIAL = "?" * 12


def transfer_timeout(size: int, *, base: float = DEFAULT_TIMEOUT) -> float:
    """按镜像体积估一个超时，高于缺省上限时用估算值。"""
    return max(base, size / TRANSFER_FLOOR + 120)


def require_tool(name: str, purpose: str) -> str:
    """核对可执行文件在 PATH 里，缺件时就地终止并说明用途。"""
    if shutil.which(name) is None:
        raise GlovesError(f"缺少外部组件 {name}（{purpose}）")
    return name


def _tail(*streams: str) -> str:
    """把若干段输出压成最后的几行，外部工具的报错原样保留。"""
    lines: list[str] = []
    for stream in streams:
        lines.extend(line for line in stream.splitlines() if line.strip())
    return "\n".join(lines[-TAIL_LINES:])


def run(
    argv: list[str],
    *,
    purpose: str,
    ui: Ui,
    timeout: float | None = DEFAULT_TIMEOUT,
) -> subprocess.CompletedProcess:
    """执行一条外部命令，失败与超时都转成一行提示。"""
    ui.debug("$ " + " ".join(argv))
    try:
        result = subprocess.run(argv, capture_output=True, text=True, timeout=timeout, check=False)
    except FileNotFoundError as exc:
        raise GlovesError(f"缺少外部组件 {argv[0]}（{purpose}）") from exc
    except subprocess.TimeoutExpired as exc:
        raise GlovesError(f"{purpose} 超时（{timeout} 秒）: {' '.join(argv)}") from exc
    if result.returncode != 0:
        detail = _tail(result.stdout, result.stderr) or f"退出码 {result.returncode}"
        raise GlovesError(f"{purpose} 失败: {detail}")
    return result


def combine(result: subprocess.CompletedProcess) -> str:
    """外部工具有时把结果打在 stderr 上（fastboot、edl 都这样），两流合并再解析。"""
    return "\n".join(part for part in (result.stdout, result.stderr) if part)


def env_serial() -> str | None:
    return os.environ.get("ANDROID_SERIAL", "").strip() or None


def select_serial(kind: str, serials: Sequence[str | None], declared: str | None) -> str | None:
    named = [serial for serial in serials if serial]
    if declared:
        if declared not in named:
            raise GlovesError(
                f"{kind} 设备 {declared} 不在列表里：现有 {'、'.join(_labels(serials))}；"
                "核对序列号，或确认设备已连接"
            )
        return declared
    if len(serials) > 1:
        raise GlovesError(
            f"有 {len(serials)} 台 {kind} 设备：{'、'.join(_labels(serials))}；"
            "用 --serial 指定目标，或设置 ANDROID_SERIAL"
        )
    return serials[0]


def _labels(serials: Sequence[str | None]) -> list[str]:
    return [serial or "序列号未知的设备" for serial in serials]


class Fastboot:
    """fastboot 通道：烧写、擦除、槽位与复位。

    ``oem`` 经 U-Boot 的 ``oem run:`` 命令通道，主机侧只负责把命令原样发过去；
    命令里的 ``${cs}`` 一类变量由 U-Boot 展开，因此 argv 里保持字面量。
    """

    def __init__(self, ui: Ui, timeout: float = DEFAULT_TIMEOUT, serial: str | None = None) -> None:
        self.ui = ui
        self.timeout = timeout
        self.serial = serial or env_serial()
        self.selected = False

    def _target(self, *tail: str) -> list[str]:
        if not self.selected:
            raise GlovesError("尚未确定 fastboot 目标设备：先调用 require() 选定序列号")
        target = ["-s", self.serial] if self.serial else []
        return ["fastboot", *target, *tail]

    def require(self) -> str | None:
        require_tool("fastboot", "经 fastboot 通道烧写与启动")
        serials = self.devices()
        if not serials:
            raise GlovesError("没有 fastboot 设备：确认 USB 已连接，且设备停在 fastboot 模式")
        self.serial = select_serial("fastboot", serials, self.serial)
        self.selected = True
        # ABL 一类 bootloader 不实现 getvar:version，只回 product；两处任一有回包即说明
        # gadget 在线，只拿 version 做判据会把真机当成失步
        if not (self.getvar("version") or self.getvar("product")):
            raise GlovesError(
                "fastboot 设备已枚举但没有回包，gadget 处在失步状态：断电后重新进入 fastboot 模式"
            )
        return self.serial

    def devices(self) -> list[str | None]:
        result = run(
            ["fastboot", "devices"], purpose="枚举 fastboot 设备", ui=self.ui, timeout=PROBE_TIMEOUT
        )
        return [
            None if line.split()[0] == FASTBOOT_NO_SERIAL else line.split()[0]
            for line in result.stdout.splitlines()
            if line.strip()
        ]

    def getvar(self, name: str, timeout: float | None = None) -> str | None:
        """读一个变量；无回包时返回 None，由调用方决定是否算失败。"""
        argv = self._target("getvar", name)
        self.ui.debug("$ " + " ".join(argv))
        try:
            result = subprocess.run(
                argv, capture_output=True, text=True, timeout=timeout or PROBE_TIMEOUT, check=False
            )
        except FileNotFoundError, subprocess.TimeoutExpired:
            return None
        for line in combine(result).splitlines():
            key, sep, value = line.partition(":")
            if sep and key.strip() == name:
                return value.strip()
        return None

    def flash(
        self,
        partition: str,
        image: Path,
        *,
        disable_verification: bool = False,
        timeout: float | None = None,
    ) -> None:
        argv = []
        if disable_verification:
            # 关掉校验与 verity 只对 vbmeta 有意义，两条选项一起给
            argv += ["--disable-verification", "--disable-verity"]
        argv += ["flash", partition, str(image)]
        run(
            self._target(*argv),
            purpose=f"烧写分区 {partition}",
            ui=self.ui,
            timeout=timeout or transfer_timeout(image.stat().st_size, base=self.timeout),
        )

    def erase(self, partition: str) -> None:
        run(
            self._target("erase", partition),
            purpose=f"擦除分区 {partition}",
            ui=self.ui,
            timeout=self.timeout,
        )

    def set_active(self, slot: str) -> None:
        run(
            self._target("set_active", slot),
            purpose=f"切换活动槽位 {slot}",
            ui=self.ui,
            timeout=self.timeout,
        )

    def reboot(self, target: str) -> None:
        """复位到目标：``system``、``bootloader``、``recovery`` 或 ``fastbootd``。"""
        argv = ["reboot"]
        if target == "fastbootd":
            argv.append("fastboot")
        elif target != "system":
            argv.append(target)
        run(self._target(*argv), purpose=f"复位到 {target}", ui=self.ui, timeout=self.timeout)
        if target == "fastbootd":
            # userspace fastboot 起来之前 super 写不进去，等到它自报身份
            userspace = self.getvar("is-userspace", timeout=self.timeout)
            if userspace != "yes":
                raise GlovesError(
                    f"设备没有进入 fastbootd：is-userspace 为 {userspace or '空'}，"
                    "确认设备支持动态分区"
                )

    def oem(self, command: str, *, timeout: float | None = None, check: bool = True) -> str:
        argv = self._target("oem", command)
        if not check:
            # bootm 之后内核接管 USB，回包丢失属预期
            self.ui.debug("$ " + " ".join(argv))
            try:
                result = subprocess.run(
                    argv, capture_output=True, text=True, timeout=timeout, check=False
                )
            except subprocess.TimeoutExpired:
                return ""
            return combine(result)
        result = run(argv, purpose=f"发送 oem {command}", ui=self.ui, timeout=timeout)
        return combine(result)


class Edl:
    """EDL 通道：按 LBA 读写分区，全部经 Firehose programmer。"""

    def __init__(self, ui: Ui, loader: Path, timeout: float = 600) -> None:
        self.ui = ui
        self.loader = loader
        self.timeout = timeout

    def require(self) -> None:
        require_tool("edl", "经 EDL 通道读写分区")
        if not self.loader.is_file():
            raise GlovesError(
                f"Firehose programmer 缺失: {self.loader}（配方 serve.loader 声明的路径）"
            )

    def _run(
        self, argv: list[str], purpose: str, *, timeout: float | None = None
    ) -> subprocess.CompletedProcess:
        return run(argv, purpose=purpose, ui=self.ui, timeout=timeout or self.timeout)

    def printgpt(self) -> str:
        """分区表原文：``Offset`` 与 ``Length`` 都是十六进制字节数。"""
        result = self._run(
            ["edl", "printgpt", f"--loader={self.loader}"], "读取分区表（确认设备处于 EDL 模式）"
        )
        return combine(result)

    def read(self, lba: int, sectors: int, out: Path, *, lun: int = 0) -> None:
        self._run(
            [
                "edl",
                "rs",
                str(lba),
                str(sectors),
                str(out),
                f"--lun={lun}",
                f"--loader={self.loader}",
            ],
            f"读取 LBA {lba} 起的 {sectors} 个扇区",
            timeout=transfer_timeout(sectors * EDL_SECTOR_SIZE, base=self.timeout),
        )
        if not out.is_file() or out.stat().st_size < sectors * EDL_SECTOR_SIZE:
            raise GlovesError(f"读取结果不完整: {out}")

    def write(self, lba: int, image: Path, *, lun: int = 0) -> None:
        self._run(
            ["edl", "ws", str(lba), str(image), f"--lun={lun}", f"--loader={self.loader}"],
            f"写入 LBA {lba}",
            timeout=transfer_timeout(image.stat().st_size, base=self.timeout),
        )

    def erase(self, partition: str) -> None:
        self._run(
            ["edl", "e", partition, f"--loader={self.loader}"],
            f"抹除分区 {partition}",
        )

    def reset(self) -> None:
        self._run(["edl", "reset", "--resetmode=reset", f"--loader={self.loader}"], "EDL 复位")


class Adb:
    """adb 通道：执行设备命令、复位与等待上线。"""

    def __init__(self, ui: Ui, timeout: float = DEFAULT_TIMEOUT, serial: str | None = None) -> None:
        self.ui = ui
        self.timeout = timeout
        self.serial = serial or env_serial()

    def _target(self, *tail: str) -> list[str]:
        if self.serial is None:
            raise GlovesError("尚未确定 adb 目标设备：先调用 require() 选定序列号")
        return ["adb", "-s", self.serial, *tail]

    def require(self) -> str:
        require_tool("adb", "经 adb 通道执行设备命令")
        serials = self.devices()
        if not serials:
            raise GlovesError("没有 adb 设备：确认 USB 已连接，且设备已进入 Android 用户空间")
        serial = select_serial("adb", serials, self.serial)
        if serial is None:
            raise GlovesError("adb 设备没有序列号，无法指定目标")
        self.serial = serial
        return serial

    def devices(self) -> list[str]:
        result = run(["adb", "devices"], purpose="枚举 adb 设备", ui=self.ui, timeout=PROBE_TIMEOUT)
        serials: list[str] = []
        for line in result.stdout.splitlines()[1:]:
            fields = line.split()
            if len(fields) >= 2 and fields[1] == "device":
                serials.append(fields[0])
        return serials

    def run(self, command: str, *, timeout: float | None = None) -> str:
        result = run(
            self._target("shell", command),
            purpose=f"设备上执行 {command}",
            ui=self.ui,
            timeout=timeout or self.timeout,
        )
        return result.stdout

    def reboot(self, target: str) -> None:
        """复位；``bootloader``、``fastboot``、``recovery`` 由设备侧解释。"""
        run(
            self._target("reboot", target),
            purpose=f"复位到 {target}",
            ui=self.ui,
            timeout=self.timeout,
        )


class Ssh:
    """USB 网口上的 ssh：设备侧地址由配方给出，缺省 10.0.0.2 的 root。"""

    def __init__(
        self, ui: Ui, host: str = "10.0.0.2", user: str = "root", timeout: float = DEFAULT_TIMEOUT
    ) -> None:
        self.ui = ui
        self.host = host
        self.user = user
        self.timeout = timeout

    def _argv(self, command: str) -> list[str]:
        return [
            "ssh",
            # 设备每次重刷都可能换主机密钥；首次连接照常写入，已知条目被替换时仍会拒绝
            "-o",
            "StrictHostKeyChecking=accept-new",
            "-o",
            "BatchMode=yes",
            "-o",
            f"ConnectTimeout={CONNECT_TIMEOUT}",
            "-o",
            "LogLevel=ERROR",
            f"{self.user}@{self.host}",
            command,
        ]

    def require(self) -> None:
        require_tool("ssh", "经 USB 网口执行设备命令")
        run(
            self._argv("true"),
            purpose=f"连接 {self.user}@{self.host}",
            ui=self.ui,
            timeout=CONNECT_TIMEOUT + self.timeout,
        )

    def run(self, command: str, *, timeout: float | None = None) -> str:
        result = run(
            self._argv(command),
            purpose=f"设备上执行 {command}",
            ui=self.ui,
            timeout=timeout or self.timeout,
        )
        return result.stdout
