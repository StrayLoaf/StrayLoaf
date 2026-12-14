# SPDX-License-Identifier: GPL-3.0-or-later
"""gloves console：把设备暴露的串口当作调试通道使用。

三种用法：未提供参数（或 ``--shell``）时把本机终端接到设备侧的 UEFI Shell 上，等价于
``adb shell``；``--exec`` 执行一条命令并取回输出与退出码；``--read`` 只采集一段时间的
输出，供脚本判断设备当下在做什么。

设备侧的 Shell 是固件卷里的 EFI Shell，行编辑与提示符都由它负责。``--exec`` 因此借助
两条命令行取得状态：第一条是用户的命令，第二条 ``echo <标记>%lasterror%`` 在命令结束之后
才被读取，展开出的十六进制状态就是退出码。回显、ANSI 与提示符在这一层剥掉。
"""

from __future__ import annotations

import json
import os
import sys
import time

from .. import serial
from ..errors import NotAvailable, UsageError
from ..layout import Layout
from ..ui import Ui

# 设备侧 EFI_SUCCESS 的写法；其余取值都按失败处理
DEVICE_OK = "0x0"


def run(layout: Layout, ui: Ui, args) -> int:
    if args.list_ports:
        return _list(ui, args)

    operations = [args.command is not None, args.read is not None, args.shell]
    if sum(operations) > 1:
        raise UsageError("--exec、--read 与 --shell 只能选一个")
    if not any(operations):
        # 缺省进入交互会话，与 adb shell 的默认行为一致
        if not sys.stdin.isatty():
            raise UsageError("没有给出操作，且标准输入不是终端；脚本请用 --exec 或 --read")
        args.shell = True
    if args.shell and args.json:
        raise UsageError("--json 只用于 --exec、--read 与 --list")

    port = _choose(args)
    fd = serial.open_raw(port.path)
    try:
        if args.shell:
            print("按 Ctrl-] 断开", file=sys.stderr, flush=True)
            try:
                serial.session(fd)
            finally:
                # 设备侧最后一段输出可能没有换行，先补一个再交代退出
                print("\n[已断开]", file=sys.stderr, flush=True)
            return 0
        if args.read is not None:
            result = serial.Collected(serial.read_for(fd, args.read), False, False)
            _report(port, args, result, None)
            return 0
        return _exec(fd, port, args, ui)
    finally:
        os.close(fd)


def _choose(args) -> serial.Port:
    """选定端口；`--wait` 给出时等它出现，复位与刚烧写之后用这一项。"""
    if not args.wait:
        return serial.choose(args.port)

    deadline = time.monotonic() + args.wait
    while True:
        try:
            return serial.choose(args.port)
        except NotAvailable:
            if time.monotonic() >= deadline:
                raise
            # 设备复位时 ttyACM 会先消失再出现，200ms 一轮足以重连
            time.sleep(0.2)


def _exec(fd: int, port: serial.Port, args, ui: Ui) -> int:
    if args.expect:
        # 给出停止条件时按正则收尾：命中之后的处理由调用方决定，退出码由此忽略
        result = serial.exec_command(fd, args.command, expect=args.expect, timeout=args.timeout)
        _report(port, args, result, None)
        if not result.matched:
            print(f"未匹配 {args.expect!r}（{args.timeout} 秒内）", file=sys.stderr)
            return 1
        return 0

    if not serial.await_prompt(fd, args.timeout):
        ui.warn(f"设备在 {args.timeout} 秒内没有回到 Shell 提示符，先用 --read 看一眼端口输出")
        if args.json:
            _report(port, args, serial.Executed("", None, False), None)
        return 1
    result = serial.exec_framed(fd, args.command, args.timeout)
    _report(port, args, result, result.status)
    if not result.matched:
        print(f"设备在 {args.timeout} 秒内没有交出结束标记", file=sys.stderr)
        return 1
    if result.status != DEVICE_OK:
        return 1
    return 0


def _report(port: serial.Port, args, result, status: str | None) -> None:
    """把一次结果写到标准输出；``--json`` 时交出完整字段。"""
    output = result.output
    if args.json:
        print(
            json.dumps(
                {
                    "port": str(port.path),
                    "alias": port.alias,
                    "command": args.command,
                    "output": output,
                    "matched": result.matched,
                    "timed_out": getattr(result, "timed_out", False),
                    "status": status,
                },
                ensure_ascii=False,
            )
        )
        return
    sys.stdout.write(output)
    if output and not output.endswith("\n"):
        sys.stdout.write("\n")
    sys.stdout.flush()


def _list(ui: Ui, args) -> int:
    found = serial.candidates()
    if args.json:
        print(
            json.dumps(
                [{"path": str(port.path), "alias": port.alias} for port in found],
                ensure_ascii=False,
            )
        )
        return 0
    if not found:
        ui.warn("没有找到串口候选")
        return 0
    for port in found:
        ui.plain(port.label)
    return 0
