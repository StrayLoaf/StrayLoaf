#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""从平台镜像的 mapping/<版本>.cil 生成 vendor 侧的 plat_pub_versioned.cil。

声明覆盖 mapping 里 expandtypeattribute 提到的全部版本化属性；属性集合随平台代次变化，
每次组装时现读。

用法：

    plat-pub-versioned.py --image <system.img> --version-file <plat_sepolicy_vers.txt> \\
        [--member-prefix /system/etc/selinux/mapping] --output <输出文件>
"""

import argparse
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# 只匹配行首的 expandtypeattribute 与 typeattribute，mapping 里每条独占一行
EXPAND = re.compile(r"^\(expandtypeattribute \(([A-Za-z0-9_]+)\)")
DECLARE = re.compile(r"^\(typeattribute ([A-Za-z0-9_]+)\)")

HEADER = """; 由 tools/host/selinux/plat-pub-versioned.py 从平台策略的 mapping 文件生成，
; 勿手工修改。内容为 mapping 里 expandtypeattribute 提到的全部版本化属性的声明。
"""


def dump_member(image: Path, member: str, target: Path) -> None:
    result = subprocess.run(
        ["debugfs", "-R", f"dump {member} {target}", str(image)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0 or not target.is_file() or target.stat().st_size == 0:
        detail = (result.stderr or result.stdout).strip()
        raise SystemExit(f"{image} 里没有 {member}" + (f"：{detail}" if detail else ""))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, help="平台 system 镜像")
    parser.add_argument("--version-file", required=True, help="内容为 vendor 版本的文本文件")
    parser.add_argument("--member-prefix", default="/system/etc/selinux/mapping")
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    version = Path(args.version_file).read_text(encoding="utf-8").strip()
    if not version:
        raise SystemExit(f"{args.version_file} 为空")
    member = f"{args.member_prefix.rstrip('/')}/{version}.cil"

    with tempfile.TemporaryDirectory() as workdir:
        mapping = Path(workdir) / "mapping.cil"
        dump_member(Path(args.image), member, mapping)
        names = []
        declared = set()
        for line in mapping.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            match = EXPAND.match(line)
            if match:
                names.append(match.group(1))
                continue
            match = DECLARE.match(line)
            if match:
                declared.add(match.group(1))

    if not names:
        raise SystemExit(f"{member} 里没有 expandtypeattribute 语句")

    # 平台代次与 vendor 版本相同时 mapping 是恒等映射，声明写在 mapping 自己里，
    # 这时不能重复声明，只写一份空文件占位
    missing = sorted(set(names) - declared)
    with open(args.output, "w", encoding="utf-8") as handle:
        handle.write(HEADER)
        handle.writelines(f"(typeattribute {name})\n" for name in missing)
    print(f"{member}: {len(names)} 条 expandtypeattribute，声明其中 {len(missing)} 个属性")
    return 0


if __name__ == "__main__":
    sys.exit(main())
