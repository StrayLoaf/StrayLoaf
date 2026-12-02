# SPDX-License-Identifier: GPL-3.0-or-later
"""U-Boot 中转的 FIT 启动：写暂存分区、分段读回内存、bootm。

U-Boot 的 fastboot 后端只写物理分区，整条流程是「flash 写入 + ``oem run:`` 读回 + bootm」。
参数来自实机：逻辑块 4096 字节，UFS 单次传输上限 32 MiB，FIT 读入点避开帧缓冲。
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

from .channel import Fastboot
from .errors import RecipeError
from .ui import Ui

BLOCK_SIZE = 4096
CHUNK_BLOCKS = 8192
INITRD_IN_PLACE = "0xffffffffffffffff"
# 写入 80 MiB 的 FIT 需数十秒，超出缺省超时
FLASH_TIMEOUT = 300


@dataclass(frozen=True)
class BootSpec:
    """一次 FIT 启动的全部参数，由配方 serve 段的 boot 步骤给出。"""

    fit: Path
    cmdline: str
    addr: int
    staging: str
    staging_size: int | None
    block_size: int = BLOCK_SIZE
    chunk_blocks: int = CHUNK_BLOCKS

    def chunks(self) -> list[tuple[int, int]]:
        """按 32 MiB 上限切成 (起始块, 块数)。"""
        total = (self.fit.stat().st_size + self.block_size - 1) // self.block_size
        plan: list[tuple[int, int]] = []
        start = 0
        while start < total:
            count = min(total - start, self.chunk_blocks)
            plan.append((start, count))
            start += count
        return plan


def merge_cmdline(paths: list[Path]) -> str:
    """把若干命令行文件拼成一条：每行去注释，空行忽略。

    bootm 不读配置文件里的 bootargs，内核命令行与 bootconfig 条目经 U-Boot 的
    ``bootargs`` 传下去。
    """
    parts: list[str] = []
    for path in paths:
        for line in path.read_text(encoding="utf-8").splitlines():
            text = line.split("#", 1)[0].strip()
            if text:
                parts.append(text)
    if not parts:
        raise RecipeError("命令行文件合并后为空: " + "、".join(str(path) for path in paths))
    return " ".join(parts)


def parse_addr(text: str, what: str = "addr") -> int:
    try:
        return int(str(text), 0)
    except ValueError as exc:
        raise RecipeError(f"{what} 须为地址（例如 0xa6000000）: {text!r}") from exc


def parse_block(text: str, what: str = "起始块号") -> int:
    try:
        return int(str(text), 16)
    except ValueError as exc:
        raise RecipeError(f"{what} 须为十六进制块号: {text!r}") from exc


def boot(fastboot: Fastboot, spec: BootSpec, ui: Ui) -> None:
    size = spec.fit.stat().st_size
    if spec.staging_size is not None and size > spec.staging_size:
        raise RecipeError(
            f"FIT {spec.fit.name} 的 {size} 字节超过暂存分区 {spec.staging} 的 "
            f"{spec.staging_size} 字节"
        )

    # U-Boot 的 bootm 不读 FIT 里的 bootargs，内核命令行只能由环境变量提供
    fastboot.oem(f"run:setenv bootargs '{spec.cmdline}'")
    fastboot.oem(f"run:setenv initrd_high {INITRD_IN_PLACE}")

    ui.task(f"写入 {spec.staging}: {spec.fit.name}（{size} 字节）")
    fastboot.flash(spec.staging, spec.fit, timeout=FLASH_TIMEOUT)

    # 分区起始块号由 U-Boot 算出，再经 fastboot.<变量> 通道拿回主机
    fastboot.oem(f"run:part start scsi 0 {spec.staging} cs")
    fastboot.oem("run:setenv fastboot.cs ${cs}")
    start = fastboot.getvar("cs", timeout=fastboot.timeout)
    if not start:
        raise RecipeError(f"拿不到暂存分区 {spec.staging} 的起始块号")
    block = parse_block(start)

    address = spec.addr
    for index, (offset, count) in enumerate(spec.chunks()):
        ui.debug(f"读回第 {index} 段: 块 0x{block + offset:x} 共 {count} 块 → 0x{address:x}")
        fastboot.oem(f"run:scsi read 0x{address:x} 0x{block + offset:x} 0x{count:x}")
        address += count * spec.block_size

    ui.task(f"启动 FIT: 0x{spec.addr:x}")
    # 内核接管之后会话断开，回包拿不到属预期
    fastboot.oem(f"run:bootm 0x{spec.addr:x}", timeout=30, check=False)
