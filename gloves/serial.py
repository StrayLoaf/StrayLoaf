# SPDX-License-Identifier: GPL-3.0-or-later
"""串口传输层：候选端口枚举、raw 打开、按条件收集输出与交互会话。

`gloves console` 的底层。这里不处理终端交互：调用方给出命令与停止条件，模块负责在
raw 模式下收发字节。设备侧把控制台内容写成 ANSI 字节流，主机因此只负责透明搬运，
不处理行编辑、回显与换行转换；`session` 只把本机终端与串口对接，`exec_framed`
负责把回显、提示符与结束标记从会话记录里拆开。

端口不按厂商 ID 识别：`/dev/serial/by-id` 给出稳定别名，`ttyACM*` 与 `ttyUSB*`
覆盖 USB CDC-ACM 与 USB 串口桥。候选多于一个时交由调用方选择，避免接错设备。
"""

from __future__ import annotations

import contextlib
import fcntl
import os
import re
import select
import termios
import time
from dataclasses import dataclass
from pathlib import Path

from .errors import NotAvailable, UsageError

# 一次读取的上限；设备侧 bulk 端点包长与它无关，分片由驱动完成
READ_SIZE = 4096
# 打开端口后先丢弃积压的时间：设备上电以来的输出对本次调用没有意义
SETTLE = 0.2
# 等待数据的轮询粒度，决定匹配检查的最长间隔
SLICE = 0.05
# Shell 的提示符：缺省是 "Shell> "，cd 之后变成 "FS0:\> "，按行首的相对形态匹配
PROMPT = re.compile(r"(?:^|[\r\n])(?:Shell|[A-Za-z0-9]+:[^\r\n>]*)> ?")
# 结束标记：命令运行完毕后由 Shell 自己打印 lasterror 的十六进制值
MARKER = "__GLOVES_RC__"
STATUS = re.compile(MARKER + r"(0x[0-9A-Fa-f]+)")
# ANSI 控制序列：Shell 的行编辑逐字符重画，回显里夹着光标定位
ESCAPE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]")
# 交互会话的退出键：0x1D 即 Ctrl-] ，与 telnet 一类客户端一致
DETACH = 0x1D
# USB CDC-ACM 与 USB 串口桥在 Linux 上的两种命名
PORT_PATTERNS = ("ttyACM*", "ttyUSB*")
# 稳定别名的目录，链接名带有厂商与型号描述
BY_ID = Path("/dev/serial/by-id")
# 候选串口的扫描根目录
DEV = Path("/dev")


@dataclass(frozen=True)
class Port:
    """一个候选串口，``alias`` 取自 ``/dev/serial/by-id``，缺省为空。"""

    path: Path
    alias: str = ""

    @property
    def label(self) -> str:
        return f"{self.path}  {self.alias}" if self.alias else str(self.path)


@dataclass(frozen=True)
class Collected:
    """一次收集的结果。``matched`` 只在使用 ``--expect`` 时有意义。"""

    output: str
    matched: bool
    timed_out: bool


@dataclass(frozen=True)
class Executed:
    """一次带结束标记的执行结果。``status`` 是设备侧 lasterror 的原文。"""

    output: str
    status: str | None
    matched: bool


def _by_id_aliases(by_id: Path) -> dict[Path, str]:
    """把 ``by_id`` 下链接反查成 tty 路径到别名的映射。"""
    aliases: dict[Path, str] = {}
    if not by_id.is_dir():
        return aliases
    for link in sorted(by_id.iterdir()):
        try:
            aliases.setdefault(link.resolve(), link.name)
        except OSError:
            # 链接指向的设备已经拔掉，跳过这一项
            continue
    return aliases


def candidates(dev: Path = DEV, by_id: Path = BY_ID) -> list[Port]:
    """枚举 ``dev`` 下的候选串口，``by_id`` 的别名一并带上。"""
    aliases = _by_id_aliases(by_id)
    found: list[Port] = []
    seen: set[Path] = set()
    for pattern in PORT_PATTERNS:
        for path in sorted(dev.glob(pattern)):
            if path in seen:
                continue
            seen.add(path)
            found.append(Port(path, aliases.get(path.resolve(), "")))
    return found


def choose(explicit: str | None, dev: Path = DEV, by_id: Path = BY_ID) -> Port:
    """选定一个端口：显式给出时核对存在，缺省要求候选唯一。"""
    if explicit:
        path = Path(explicit)
        if not path.exists():
            raise NotAvailable(f"串口 {path} 不存在")
        return Port(path, _by_id_aliases(by_id).get(path.resolve(), ""))
    found = candidates(dev, by_id)
    if not found:
        raise NotAvailable("没有找到串口，用 --port 指定，或 --list 查看候选")
    if len(found) > 1:
        listing = "\n".join(f"  {port.label}" for port in found)
        raise UsageError(f"有多个串口候选，用 --port 指定其中一个：\n{listing}")
    return found[0]


def set_raw(fd: int) -> list:
    """把描述符切成 8N1、无回显、无行缓冲、无信号转换的 raw 模式，返回原属性。"""
    attrs = termios.tcgetattr(fd)
    iflag, oflag, cflag, lflag, ispeed, ospeed, cc = attrs
    iflag &= ~(
        termios.IGNBRK
        | termios.BRKINT
        | termios.PARMRK
        | termios.ISTRIP
        | termios.INLCR
        | termios.IGNCR
        | termios.ICRNL
        | termios.IXON
        | termios.IXOFF
    )
    oflag &= ~termios.OPOST
    lflag &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
    cflag &= ~(termios.CSIZE | termios.PARENB)
    cflag |= termios.CS8 | termios.CREAD | termios.CLOCAL
    cc[termios.VMIN] = 0
    cc[termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, [iflag, oflag, cflag, lflag, ispeed, ospeed, cc])
    # 明确置位 DTR/RTS：设备侧按主机的 DTR 判断是否接管控制台，部分驱动在
    # CLOCAL 下打开端口时不会自动置位，不能把门控建立在驱动的默认行为上。
    # pty 与没有调制解调器线的串口不支持这两个控制请求，保持打开状态即可。
    with contextlib.suppress(OSError):
        fcntl.ioctl(fd, termios.TIOCMBIS, termios.TIOCM_DTR | termios.TIOCM_RTS)
    return attrs


def set_interactive(fd: int) -> list:
    """本机终端切成「输入 raw、输出保留 ONLCR」，返回原属性。

    设备侧的 TtyTerm 终端把换行写成单个 LF，而本机终端需要 CRLF 才能回到行首。
    输出侧保留 OPOST 与 ONLCR 让内核补上 CR；输入侧按 raw 处理，回车、退格与 Ctrl-C
    原样交给设备侧的 Shell。
    """
    attrs = termios.tcgetattr(fd)
    iflag, oflag, cflag, lflag, ispeed, ospeed, cc = attrs
    iflag &= ~(
        termios.IGNBRK
        | termios.BRKINT
        | termios.PARMRK
        | termios.ISTRIP
        | termios.INLCR
        | termios.IGNCR
        | termios.ICRNL
        | termios.IXON
        | termios.IXOFF
    )
    lflag &= ~(termios.ECHO | termios.ECHONL | termios.ICANON | termios.ISIG | termios.IEXTEN)
    cflag &= ~(termios.CSIZE | termios.PARENB)
    cflag |= termios.CS8 | termios.CREAD | termios.CLOCAL
    oflag |= termios.OPOST | termios.ONLCR
    cc[termios.VMIN] = 0
    cc[termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, [iflag, oflag, cflag, lflag, ispeed, ospeed, cc])
    return attrs


def restore(fd: int, attrs: list) -> None:
    """恢复进入 raw 之前的属性。"""
    termios.tcsetattr(fd, termios.TCSANOW, attrs)


def open_raw(path: Path) -> int:
    """以非阻塞方式打开串口并切到 raw 模式；失败时说明是哪个端口。"""
    try:
        fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    except OSError as exc:
        raise NotAvailable(f"打开串口 {path} 失败：{exc.strerror}") from exc
    set_raw(fd)
    return fd


def write_all(fd: int, data: bytes) -> None:
    """非阻塞描述符可能短写，循环写出全部数据。"""
    view = memoryview(data)
    while view:
        try:
            written = os.write(fd, view)
        except BlockingIOError:
            select.select([], [fd], [], SLICE)
            continue
        except OSError as exc:
            raise NotAvailable(f"写入串口失败：{exc.strerror}") from exc
        if written <= 0:
            raise NotAvailable("写入串口失败：描述符已关闭")
        view = view[written:]


def drain(fd: int, seconds: float) -> bytes:
    """收集指定时长内的全部输出。"""
    chunks: list[bytes] = []
    deadline = time.monotonic() + seconds
    while True:
        remain = deadline - time.monotonic()
        if remain <= 0:
            break
        ready, _, _ = select.select([fd], [], [], remain)
        if not ready:
            break
        try:
            data = os.read(fd, READ_SIZE)
        except BlockingIOError:
            continue
        except OSError as exc:
            raise NotAvailable(f"读取串口失败：{exc.strerror}") from exc
        if not data:
            raise NotAvailable("串口已断开")
        chunks.append(data)
    return b"".join(chunks)


def collect(fd: int, *, expect: str | None, timeout: float) -> Collected:
    """读到匹配 ``expect`` 或超过 ``timeout`` 为止。

    匹配按整个累积缓冲区做，因此正则跨块也成立。设备回显会重现命令本身，
    正则写得过宽会在回显处提前命中，调用方应带上提示符或标记一起匹配。
    """
    pattern = re.compile(expect) if expect else None
    buffer = bytearray()
    deadline = time.monotonic() + timeout
    while True:
        remain = deadline - time.monotonic()
        if remain <= 0:
            return Collected(_decode(buffer), False, True)
        ready, _, _ = select.select([fd], [], [], min(remain, SLICE))
        if not ready:
            if pattern and pattern.search(_decode(buffer)):
                return Collected(_decode(buffer), True, False)
            continue
        try:
            data = os.read(fd, READ_SIZE)
        except BlockingIOError:
            continue
        except OSError as exc:
            raise NotAvailable(f"读取串口失败：{exc.strerror}") from exc
        if not data:
            raise NotAvailable("串口已断开")
        buffer += data
        if pattern and pattern.search(_decode(buffer)):
            return Collected(_decode(buffer), True, False)


def exec_command(fd: int, command: str, *, expect: str | None, timeout: float) -> Collected:
    """丢弃积压、发送一条命令，然后按 ``expect`` 或超时收集输出。

    行结束符用 CR：EFI Shell 的行编辑器只把 CR 当作提交键，LF 落在默认分支里被丢弃。
    """
    drain(fd, SETTLE)
    write_all(fd, (command + "\r").encode())
    return collect(fd, expect=expect, timeout=timeout)


def await_prompt(fd: int, timeout: float) -> bool:
    """发送回车并等待 Shell 重新给出提示符，设备侧还没有 Shell 时返回 False。

    回车既是唤醒也是探测：Shell 在提示符处收到空行会立刻重画一次提示符；Shell 忙或
    不在时只能等到超时。调用方据此在发送命令之前判定通道是否可用。
    """
    drain(fd, SETTLE)
    write_all(fd, b"\r")
    buffer = bytearray()
    deadline = time.monotonic() + timeout
    while True:
        remain = deadline - time.monotonic()
        if remain <= 0:
            return False
        ready, _, _ = select.select([fd], [], [], min(remain, SLICE))
        if not ready:
            continue
        buffer += _read(fd)
        if PROMPT.search(ESCAPE.sub("", _decode(buffer))):
            return True


def exec_framed(fd: int, command: str, timeout: float) -> Executed:
    """执行一条命令并取回输出与退出码。

    结束标记带在第二条命令行上：Shell 执行完第一条命令之后才读它，``%lasterror%``
    因此在那一刻展开成前一条命令的状态。标记与命令一起先写出去，设备侧在命令执行
    期间不会读取输入，只要两行合计不超出口缓冲就能赶上本轮。
    """
    write_all(fd, (command + "\r").encode())
    write_all(fd, (f"echo {MARKER}%lasterror%\r").encode())
    buffer = bytearray()
    deadline = time.monotonic() + timeout
    while True:
        text = _decode(buffer)
        hit = STATUS.search(text)
        if hit:
            return Executed(clean_transcript(text, command), hit.group(1), True)
        remain = deadline - time.monotonic()
        if remain <= 0:
            return Executed(clean_transcript(text, command), None, False)
        ready, _, _ = select.select([fd], [], [], min(remain, SLICE))
        if ready:
            buffer += _read(fd)


def clean_transcript(text: str, command: str) -> str:
    """从会话记录里剥掉 ANSI、回显与提示符，留下命令自身的输出。

    行编辑器逐字符重画，回显中夹着光标定位序列，先整体剥掉再按文本定位。命令回显、
    标记行的回显与两处提示符各去一次；命令被编辑器改写过（超宽行折行）时只能尽力
    而为，残留的回显会留在输出里。
    """
    text = ESCAPE.sub("", text)
    cut = text.find(f"echo {MARKER}")
    if cut >= 0:
        text = text[:cut]
    at = text.find(command)
    if at >= 0:
        text = text[at + len(command) :]
    text = PROMPT.sub("", text)
    return text.replace("\r\n", "\n").replace("\r", "").strip("\n")


def session(fd: int, stdin: int = 0, stdout: int = 1) -> None:
    """把本机终端与串口对接，直到按下 Ctrl-] 或任一侧断开。

    本机终端切到 raw：回车、退格、Ctrl-C 全部原样交给设备侧，Shell 自己负责行编辑
    与中断。退出时恢复终端属性，异常路径同样得到处理。
    """
    interactive = os.isatty(stdin)
    attrs = termios.tcgetattr(stdin) if interactive else None
    try:
        if attrs is not None:
            set_interactive(stdin)
        while True:
            ready, _, _ = select.select([fd, stdin], [], [])
            if fd in ready:
                os.write(stdout, _read(fd))
            if stdin in ready:
                data = os.read(stdin, READ_SIZE)
                if not data:
                    return
                cut = data.find(bytes((DETACH,)))
                if cut >= 0:
                    write_all(fd, data[:cut])
                    return
                write_all(fd, data)
    finally:
        if attrs is not None:
            restore(stdin, attrs)


def read_for(fd: int, seconds: float) -> str:
    """只读取指定时长，不发送任何内容。"""
    return _decode(drain(fd, seconds))


def _decode(data: bytearray | bytes) -> str:
    # 设备侧按 UTF-8 输出，遇到半截序列时用替换字符保留已收到的字节
    return bytes(data).decode("utf-8", "replace")


def _read(fd: int) -> bytes:
    """读一次串口，空读视为断开。"""
    try:
        data = os.read(fd, READ_SIZE)
    except BlockingIOError:
        return b""
    except OSError as exc:
        raise NotAvailable(f"读取串口失败：{exc.strerror}") from exc
    if not data:
        raise NotAvailable("串口已断开")
    return data
