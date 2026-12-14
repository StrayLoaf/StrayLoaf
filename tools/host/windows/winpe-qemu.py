#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""在一台 AArch64 虚拟机上试引导 ESP 载荷，按需抓屏。

设备上的 ``esp`` 是一块 GPT 分区，固件按分区句柄挂 FAT；直接拿 FAT32 的 superfloppy
给 QEMU 时 AAVMF 的 PartitionDxe 找不到分区表，bootmgr 根本不会被装载。这里先把载荷
包进一份带 GPT 的整盘镜像，再把帧缓冲的每一次变化存成 PNG：屏幕上的状态码与真机一致，
两者可以逐项对照。

宿主需要 ``qemu-system-aarch64``、``parted`` 与 AAVMF（Arch 的 ``edk2-aarch64`` 包提供
``/usr/share/edk2/aarch64/QEMU_EFI.fd``）。QEMU 11 的 virtio-gpu 在独立包里，这份脚本
统一用 ``ramfb``：AAVMF 的 QemuRamfbDxe 会把它接成 GOP 控制台，800x600 的黑底白字足够
判读状态码。

示例：

    python3 tools/host/windows/winpe-qemu.py \\
        --esp out/oven/dby-w09/woa/bake/payloads/esp/payload.img --workdir .tmp/qemu-woa
"""

import argparse
import hashlib
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

AAVMF = Path("/usr/share/edk2/aarch64/QEMU_EFI.fd")
# 分区起点按 1 MiB 对齐，末端之后留 1 MiB 给备份 GPT
ALIGN = 1 << 20


def run(argv: list[str], **kwargs) -> subprocess.CompletedProcess:
    """执行外部命令，非零退出即终止，错误信息附最后一行输出。"""
    result = subprocess.run(argv, capture_output=True, text=True, check=False, **kwargs)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise SystemExit(f"命令失败 ({' '.join(argv)}): {detail[-1] if detail else '无输出'}")
    return result


def wrap(payload: Path, disk: Path) -> None:
    """把 FAT32 载荷包进一份带 GPT 的整盘镜像。"""
    size = payload.stat().st_size
    if size % 512:
        raise SystemExit(f"载荷长度不是 512 的整数倍: {size} 字节，不能按扇区写入")
    total = ALIGN + size + ALIGN
    disk.unlink(missing_ok=True)
    with disk.open("wb") as file:
        file.truncate(total)
    run(["parted", "-s", str(disk), "mklabel", "gpt"])
    end_kib = (ALIGN + size) // 1024
    run(["parted", "-s", str(disk), "mkpart", "esp", "fat32", "1MiB", f"{end_kib}KiB"])
    run(["parted", "-s", str(disk), "set", "1", "esp", "on"])
    with payload.open("rb") as source, disk.open("r+b") as target:
        target.seek(ALIGN)
        shutil.copyfileobj(source, target, 1 << 22)


def hmp(sock: Path, command: str) -> str:
    """向 HMP 监视器发一条命令，返回正文。"""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.connect(str(sock))
        time.sleep(0.05)
        client.sendall(b"\n")
        time.sleep(0.05)
        client.recv(65536)
        client.sendall(command.encode() + b"\n")
        time.sleep(0.2)
        chunks = []
        client.settimeout(0.2)
        while True:
            try:
                data = client.recv(65536)
            except TimeoutError:
                break
            if not data:
                break
            chunks.append(data)
        return b"".join(chunks).decode(errors="replace")


def qemu_argv(disk: Path, work: Path, args) -> list[str]:
    """虚拟机命令行：ramfb 提供显示，virtio-blk 挂载整盘，串口与监视器写入工作目录。"""
    return [
        "qemu-system-aarch64",
        "-M",
        "virt",
        "-cpu",
        "max",
        "-accel",
        "tcg,thread=multi",
        "-smp",
        str(args.cpus),
        "-m",
        args.memory,
        "-bios",
        str(AAVMF),
        "-display",
        "none",
        "-device",
        "ramfb",
        "-device",
        "qemu-xhci",
        "-device",
        "usb-kbd",
        "-device",
        "usb-tablet",
        "-device",
        "virtio-blk-pci,drive=esp,bootindex=0",
        "-drive",
        f"file={disk},format=raw,if=none,id=esp",
        "-serial",
        f"file:{work / 'serial.log'}",
        "-monitor",
        f"unix:{work / 'monitor.sock'},server=on,wait=off",
    ]


def capture(work: Path, args) -> int:
    """启动虚拟机并按间隔截屏，返回保存的帧数。

    帧缓冲每次变化都保存一份 PNG，内容相同的帧直接丢弃；一串帧按序号排列，屏幕上文字
    停留的时间足够长，状态码不会漏掉。
    """
    monitor = work / "monitor.sock"
    process = subprocess.Popen(
        qemu_argv(work / "disk.img", work, args),
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    frames = 0
    try:
        for _ in range(200):
            if monitor.exists():
                break
            time.sleep(0.05)
        deadline = time.monotonic() + args.seconds
        previous = b""
        while time.monotonic() < deadline and process.poll() is None:
            time.sleep(args.interval)
            shot = work / "current.png"
            try:
                hmp(monitor, f"screendump {shot} -f png")
            except OSError:
                # 虚拟机已经退出，监视器断开是预期状态，直接结束循环
                break
            if not shot.is_file():
                continue
            data = shot.read_bytes()
            if data == previous:
                continue
            previous = data
            frames += 1
            target = work / f"frame-{frames:04d}.png"
            shot.replace(target)
            print(f"{time.strftime('%H:%M:%S')} 帧 {target.name}  {len(data)} 字节", flush=True)
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
        (work / "current.png").unlink(missing_ok=True)
        if process.returncode not in (0, -15):
            detail = (process.stderr.read() or "").strip().splitlines()
            if detail:
                print(f"QEMU 退出 {process.returncode}: {detail[-1]}", file=sys.stderr)
    return frames


def main() -> int:
    parser = argparse.ArgumentParser(description="在 QEMU/AAVMF 上试引导 ESP 载荷")
    parser.add_argument("--esp", required=True, help="FAT32 的 ESP 载荷，自带分区表时直接挂载")
    parser.add_argument("--workdir", required=True, help="整盘镜像、抓屏与串口日志的目录")
    parser.add_argument("--seconds", type=int, default=600, help="总观察时长")
    parser.add_argument("--interval", type=float, default=0.5, help="抓屏间隔")
    parser.add_argument("--memory", default="4G", help="内存大小")
    parser.add_argument("--cpus", type=int, default=8, help="虚拟 CPU 数")
    args = parser.parse_args()

    for tool, package in (("qemu-system-aarch64", "qemu-emulators-full"), ("parted", "parted")):
        if shutil.which(tool) is None:
            raise SystemExit(f"缺少 {tool}（{package}）")
    if not AAVMF.is_file():
        raise SystemExit(f"缺少 AAVMF 固件: {AAVMF}（edk2-aarch64）")

    payload = Path(args.esp).resolve()
    work = Path(args.workdir).resolve()
    work.mkdir(parents=True, exist_ok=True)
    disk = work / "disk.img"
    wrap(payload, disk)
    print(f"整盘镜像 {disk}  {disk.stat().st_size} 字节")
    print(f"载荷 sha256 {hashlib.sha256(payload.read_bytes()).hexdigest()}")
    frames = capture(work, args)
    print(f"共 {frames} 帧，串口日志 {work / 'serial.log'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
