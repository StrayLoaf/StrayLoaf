#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""从 modem 分区的 FAT 镜像提取 CDSP 固件。

DBY-W09 的 CDSP 固件位于 modem 分区的 FAT 镜像里，成员为 ``image/cdsp.mdt``
与 ``image/cdsp.b00`` 起的分片。本脚本用 mtools 列出镜像内的 cdsp.* 成员并
整体拷出，产物目录可直接作为 pantry 的 ``dir:`` 来源。

mdt 的 BSS 段在 ELF 里带 ``p_filesz == 0``，镜像中因此没有对应的 b07、b10、
b12 文件；本脚本按镜像内实际存在的成员拷出，不补空文件。``qcom_mdt_load()``
只对 ``p_filesz`` 非零的段请求 b%02d，分片齐全即可启动。

镜像可以是裸 FAT（引导扇区从偏移 0 开始），也可以是带分区表的整盘镜像；FAT 的
定位与读取交给 mtools，本脚本不解析文件系统。

示例：

    python3 tools/host/qcom/dby-w09/cdsp-firmware.py \\
        --image dump/loaf/modem.img \\
        --output pantry/dby-w09/blobs/cdsp/vendor/firmware/qcom/sm8250/dby-w09

产物目录的指纹用 gloves 的算法核对，写进配方的 ``tree:`` 字段：

    uv run python -c 'import sys; from pathlib import Path; \\
        from gloves.digest import tree_digest; \\
        print(tree_digest(Path(sys.argv[1]), content=True))' <产物目录>
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
from pathlib import Path

# 成员所在目录与文件名前缀：固件的 firmware-name 写作 qcom/sm8250/dby-w09/cdsp.mdt，
# 分片名由 qcom_mdt_load() 把末三个字符换成 b%02d 得到。
MEMBER_DIR = "::/image"
MEMBER_PREFIX = "cdsp."


def run(argv: list[str]) -> str:
    """执行 mtools 命令，非零退出即终止，错误信息附最后一行输出。"""
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()
        raise SystemExit(f"命令失败 ({' '.join(argv)}): {detail[-1] if detail else '无输出'}")
    return result.stdout


def members(image: Path) -> list[str]:
    """列出镜像内的 cdsp 成员，返回裸文件名。"""
    listing = run(["mdir", "-b", "-i", str(image), MEMBER_DIR])
    names = []
    for line in listing.splitlines():
        name = line.strip().rsplit("/", 1)[-1]
        if name.startswith(MEMBER_PREFIX):
            names.append(name)
    if not names:
        raise SystemExit(f"{image} 的 {MEMBER_DIR} 下没有 {MEMBER_PREFIX}* 成员")
    # 加载入口是 .mdt，缺了它其余分片没有意义
    if "cdsp.mdt" not in names:
        raise SystemExit(f"{image} 的 {MEMBER_DIR} 下缺少 cdsp.mdt")
    return sorted(names)


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract(image: Path, output: Path, force: bool) -> None:
    if output.exists() and any(output.iterdir()):
        if not force:
            raise SystemExit(f"{output} 非空；确认要覆盖时加 --force")
        shutil.rmtree(output)
    output.mkdir(parents=True, exist_ok=True)

    names = members(image)
    total = 0
    for name in names:
        run(["mcopy", "-o", "-i", str(image), f"{MEMBER_DIR}/{name}", str(output / name)])
        size = (output / name).stat().st_size
        total += size
        print(f"{name:16} {size:>8}  {digest(output / name)}")
    print(f"{len(names)} 个成员，合计 {total} 字节，产物目录 {output}")


def main() -> None:
    parser = argparse.ArgumentParser(description="从 FAT 镜像提取 CDSP 固件分片")
    parser.add_argument("--image", required=True, help="modem 分区的镜像文件")
    parser.add_argument("--output", required=True, help="产物目录，写的成员平铺在根下")
    parser.add_argument("--force", action="store_true", help="产物目录非空时先清空")
    args = parser.parse_args()

    for tool in ("mdir", "mcopy"):
        if shutil.which(tool) is None:
            raise SystemExit(f"缺少 {tool}（mtools）")

    image = Path(args.image)
    if not image.is_file():
        raise SystemExit(f"镜像不存在: {image}")
    extract(image, Path(args.output), args.force)


if __name__ == "__main__":
    main()
