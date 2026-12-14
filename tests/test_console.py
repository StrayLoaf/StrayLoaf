# SPDX-License-Identifier: GPL-3.0-or-later
"""console：候选端口枚举、交互会话与按条件收集输出。

端口用 pty 模拟：从端交给 console，主端扮演设备。交互与 exec 的用例用一个简化的
EFI Shell 应答：带 ANSI 的逐字符回显、CR 提交、``echo <标记>%lasterror%`` 展开。
"""

from __future__ import annotations

import json
import os
import pty
import select
import threading
import time
from collections.abc import Callable
from pathlib import Path

import pytest

from gloves import serial
from gloves.cli import main
from gloves.errors import NotAvailable, UsageError


class Device:
    """pty 主端的设备侧：把收到的字节交给 handler，并把回包写回去。"""

    def __init__(self, master: int, handler: Callable[[bytes], bytes]) -> None:
        self.master = master
        self.handler = handler
        self.halt = threading.Event()
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.thread.start()

    def _loop(self) -> None:
        while not self.halt.is_set():
            ready, _, _ = select.select([self.master], [], [], 0.05)
            if not ready:
                continue
            try:
                data = os.read(self.master, 1024)
            except OSError:
                return
            if not data:
                return
            reply = self.handler(data)
            if reply:
                try:
                    os.write(self.master, reply)
                except OSError:
                    return

    def close(self) -> None:
        self.halt.set()
        self.thread.join(timeout=2)


class FakeShell:
    """简化的 EFI Shell：回显、CR 提交、lasterror 与逐命令输出。

    ``commands`` 把命令行映射到 ``(输出, lasterror)``。回显按真实 Shell 的写法带上
    光标定位序列，用来确认主机侧把这些噪声连同回显一起去掉。
    """

    def __init__(self, commands: dict[str, tuple[str, str]] | None = None) -> None:
        self.commands = commands or {}
        self.line = ""
        self.status = "0x0"

    def __call__(self, data: bytes) -> bytes:
        reply = bytearray()
        for byte in data:
            char = chr(byte)
            if char == "\r":
                reply += b"\r\n"
                reply += self._run(self.line)
                self.line = ""
                reply += b"\x1b[1;1HShell> "
            elif char == "\n":
                continue
            else:
                self.line += char
                reply += b"\x1b[2;1H" + char.encode()
        return bytes(reply)

    def _run(self, line: str) -> bytes:
        if not line:
            return b""
        if line.startswith("echo "):
            text = line[5:].replace("%lasterror%", self.status)
            return (text + "\r\n").encode()
        output, self.status = self.commands.get(line, ("命令不存在\r\n", "0x1"))
        return output.encode()


def make_root(tmp_path: Path) -> Path:
    (tmp_path / "recipe").mkdir()
    return tmp_path


def run(root: Path, *extra: str) -> int:
    return main(["-r", str(root), "--color", "never", "console", *extra])


@pytest.fixture
def device_port():
    """一对 pty：返回主端 fd 与从端路径。"""
    try:
        master, slave = pty.openpty()
    except OSError as exc:
        pytest.skip(f"当前环境无法创建 pty：{exc}")
    try:
        yield master, os.ttyname(slave)
    finally:
        os.close(master)
        os.close(slave)


def test_exec_returns_output_and_status(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, FakeShell({"uname -a": ("UEFI 2.10\r\n", "0x0")}))
    try:
        code = run(make_root(tmp_path), "--port", port, "--exec", "uname -a", "--timeout", "2")
    finally:
        dev.close()

    captured = capsys.readouterr()
    assert code == 0
    assert captured.out == "UEFI 2.10\n"


def test_exec_strips_echo_and_prompt(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, FakeShell({"dh -p UsbAcmSerialDxe": ("handle\r\n", "0x0")}))
    try:
        code = run(
            make_root(tmp_path), "--port", port, "--exec", "dh -p UsbAcmSerialDxe", "--timeout", "2"
        )
    finally:
        dev.close()

    captured = capsys.readouterr()
    assert code == 0
    assert captured.out == "handle\n"
    assert "Shell>" not in captured.out
    assert "__GLOVES_RC__" not in captured.out


def test_exec_nonzero_status_exits_one(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, FakeShell({"no-such-command": ("找不到命令\r\n", "0xf")}))
    try:
        code = run(
            make_root(tmp_path), "--port", port, "--exec", "no-such-command", "--timeout", "2"
        )
    finally:
        dev.close()

    captured = capsys.readouterr()
    assert code == 1
    assert "找不到命令" in captured.out


def test_exec_json_payload(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, FakeShell({"memmap": ("map\r\n", "0x0")}))
    try:
        code = run(
            make_root(tmp_path), "--port", port, "--exec", "memmap", "--timeout", "2", "--json"
        )
    finally:
        dev.close()

    payload = json.loads(capsys.readouterr().out)
    assert code == 0
    assert payload["port"] == port
    assert payload["command"] == "memmap"
    assert payload["output"] == "map"
    assert payload["status"] == "0x0"
    assert payload["matched"] is True


def test_exec_without_shell_exits_one(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, lambda data: b"")
    try:
        code = run(make_root(tmp_path), "--port", port, "--exec", "x", "--timeout", "0.3")
    finally:
        dev.close()

    assert code == 1
    assert "提示符" in capsys.readouterr().err


def test_expect_returns_when_matched(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, lambda data: b"done\r\n")
    try:
        code = run(
            make_root(tmp_path),
            "--port",
            port,
            "--exec",
            "x",
            "--expect",
            "done",
            "--timeout",
            "2",
        )
    finally:
        dev.close()

    captured = capsys.readouterr()
    assert code == 0
    assert captured.out == "done\r\n"


def test_expect_miss_exits_one(tmp_path, device_port, capsys):
    master, port = device_port
    dev = Device(master, lambda data: b"nothing\r\n")
    try:
        code = run(
            make_root(tmp_path),
            "--port",
            port,
            "--exec",
            "x",
            "--expect",
            "absent",
            "--timeout",
            "0.3",
        )
    finally:
        dev.close()

    captured = capsys.readouterr()
    assert code == 1
    assert "absent" in captured.err


def test_read_collects_without_sending(tmp_path, device_port, capsys):
    master, port = device_port
    os.write(master, "boot\r\n回答\r\n".encode())

    code = run(make_root(tmp_path), "--port", port, "--read", "0.3")

    captured = capsys.readouterr()
    assert code == 0
    assert "boot" in captured.out
    assert "回答" in captured.out


def test_clean_transcript_drops_echo_and_ansi() -> None:
    transcript = (
        "\x1b[1;1HShell> \x1b[2;1Hu"
        "\x1b[2;2Hn"
        "\x1b[2;3Ha"
        "\x1b[2;4Hm"
        "\x1b[2;5He"
        "\r\nUEFI 2.10\r\nShell> "
        "echo __GLOVES_RC__%lasterror%\r\n__GLOVES_RC__0x0\r\n"
    )

    assert serial.clean_transcript(transcript, "uname") == "UEFI 2.10"


class Terminal:
    """本机终端一侧的 pty：``session`` 从它读入、向它写出。"""

    def __init__(self) -> None:
        self.master, self.slave = pty.openpty()
        self.slave_path = os.ttyname(self.slave)


def wait_for(master: int, needle: bytes, timeout: float = 2.0) -> bytes:
    """在 ``timeout`` 秒内读到 ``needle``，返回读到的全部字节。"""
    buffer = bytearray()
    deadline = time.monotonic() + timeout
    while needle not in buffer and time.monotonic() < deadline:
        ready, _, _ = select.select([master], [], [], 0.05)
        if ready:
            buffer += os.read(master, 1024)
    return bytes(buffer)


class Recorder:
    """设备侧只负责接收：把串口上收到的字节记录下来，供用例断言。"""

    def __init__(self, master: int) -> None:
        self.master = master
        self.data = bytearray()
        self.halt = threading.Event()
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.thread.start()

    def _loop(self) -> None:
        while not self.halt.is_set():
            ready, _, _ = select.select([self.master], [], [], 0.05)
            if not ready:
                continue
            try:
                chunk = os.read(self.master, 1024)
            except OSError:
                return
            if not chunk:
                return
            self.data += chunk

    def wait_for(self, needle: bytes, timeout: float = 2.0) -> bool:
        deadline = time.monotonic() + timeout
        while needle not in self.data and time.monotonic() < deadline:
            time.sleep(0.01)
        return needle in self.data

    def close(self) -> None:
        self.halt.set()
        self.thread.join(timeout=2)


def test_session_bridges_both_directions(device_port):
    port_master, port_path = device_port
    terminal = Terminal()
    fd = os.open(port_path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    recorder = Recorder(port_master)
    try:
        bridge = threading.Thread(
            target=serial.session,
            args=(fd,),
            kwargs={"stdin": terminal.slave, "stdout": terminal.slave},
            daemon=True,
        )
        bridge.start()

        os.write(terminal.master, b"dh\r")
        assert recorder.wait_for(b"dh\r")

        os.write(port_master, b"output\r\n")
        assert b"output" in wait_for(terminal.master, b"output")

        os.write(terminal.master, b"\x1d")
        bridge.join(timeout=2)
        assert not bridge.is_alive()
    finally:
        recorder.close()
        os.close(fd)
        os.close(terminal.master)
        os.close(terminal.slave)


def test_candidates_maps_by_id_alias(tmp_path):
    dev = tmp_path / "dev"
    dev.mkdir()
    (dev / "ttyACM0").touch()
    (dev / "ttyUSB0").touch()
    by_id = tmp_path / "by-id"
    by_id.mkdir()
    (by_id / "usb-1209_0001-if00").symlink_to(dev / "ttyACM0")

    found = serial.candidates(dev, by_id)

    assert [port.path.name for port in found] == ["ttyACM0", "ttyUSB0"]
    assert found[0].alias == "usb-1209_0001-if00"
    assert found[0].label == f"{dev / 'ttyACM0'}  usb-1209_0001-if00"


def test_choose_requires_unique_candidate(tmp_path):
    dev = tmp_path / "dev"
    dev.mkdir()
    (dev / "ttyACM0").touch()
    (dev / "ttyACM1").touch()
    by_id = tmp_path / "by-id"

    with pytest.raises(UsageError, match="多个串口候选"):
        serial.choose(None, dev, by_id)


def test_choose_reports_missing(tmp_path):
    dev = tmp_path / "dev"
    dev.mkdir()
    with pytest.raises(NotAvailable, match="没有找到串口"):
        serial.choose(None, dev, tmp_path / "by-id")


def test_missing_port_exits_three(tmp_path, capsys):
    code = run(make_root(tmp_path), "--port", "/dev/definitely-absent", "--read", "0.1")

    assert code == 3
    assert "不存在" in capsys.readouterr().err


def test_wait_times_out(tmp_path, capsys):
    code = run(
        make_root(tmp_path),
        "--port",
        "/dev/definitely-absent",
        "--wait",
        "0.2",
        "--read",
        "0.1",
    )

    assert code == 3
    assert "不存在" in capsys.readouterr().err


def test_wait_opens_port_when_it_appears(tmp_path, device_port):
    """--wait 等到的端口按普通路径打开，DTR 在设备启动早期就能拉高。"""
    _, slave = device_port
    link = tmp_path / "ttyACM0"

    def create() -> None:
        time.sleep(0.3)
        link.symlink_to(slave)

    thread = threading.Thread(target=create)
    thread.start()
    started = time.monotonic()
    try:
        code = run(make_root(tmp_path), "--port", str(link), "--wait", "2", "--read", "0.1")
    finally:
        thread.join()

    assert code == 0
    assert time.monotonic() - started >= 0.25


def test_exec_and_read_conflict(tmp_path, capsys):
    code = run(make_root(tmp_path), "--exec", "x", "--read", "1")

    assert code == 2
    assert "只能选一个" in capsys.readouterr().err
