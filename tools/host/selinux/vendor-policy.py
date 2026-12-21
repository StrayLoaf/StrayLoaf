#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""按平台策略核对 vendor 侧 SELinux 策略，写出可下发的那一份。

缺失的类与许可一次列全。平台代次之间的已知差异由配方用 ``--allow-missing`` 逐条声明，
用到该许可的语句随之删去，其余缺失报错退出。

用法：

    vendor-policy.py --platform <plat_sepolicy.cil> --vendor <vendor_sepolicy.cil> \\
        [--allow-missing <类>:<许可>]... --output <输出文件>
"""

import argparse
import re
import sys

COMMON = re.compile(r"^\(common (\w+) \(([^)]*)\)\)", re.MULTILINE)
CLASS = re.compile(r"^\(class (\w+) \(([^)]*)\)\)", re.MULTILINE)
CLASSCOMMON = re.compile(r"^\(classcommon (\w+) (\w+)\)", re.MULTILINE)
USED = re.compile(r"\((allow|auditallow|dontaudit|neverallow)\s+[^\n]*?\((\w+) \(([^)]*)\)\)")


def declared_perms(path):
    with open(path, encoding="utf-8", errors="replace") as handle:
        text = handle.read()
    commons = {name: set(perms.split()) for name, perms in COMMON.findall(text)}
    classes = {}
    for name, perms in CLASS.findall(text):
        classes.setdefault(name, set()).update(perms.split())
    for cls, common in CLASSCOMMON.findall(text):
        classes.setdefault(cls, set()).update(commons.get(common, ()))
    return classes


def used_perms(vendor):
    """返回 {(类, 许可): [行号, ...]}，跳过注释行。"""
    used = {}
    for lineno, line in enumerate(vendor, 1):
        if line.lstrip().startswith(";"):
            continue
        for match in USED.finditer(line):
            cls, perms = match.group(2), match.group(3).split()
            for perm in perms:
                used.setdefault((cls, perm), []).append(lineno)
    return used


def drop_statement(line, missing):
    """把语句里落在 missing 的许可删掉；删空时整行去掉，返回 None。"""
    pieces = list(line)
    for match in reversed(list(USED.finditer(line))):
        cls, perms = match.group(2), match.group(3).split()
        keep = [perm for perm in perms if (cls, perm) not in missing]
        if len(keep) == len(perms):
            continue
        if not keep:
            return None
        pieces[match.start(3) : match.end(3)] = " ".join(keep)
    return "".join(pieces)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", required=True, help="平台策略 plat_sepolicy.cil")
    parser.add_argument("--vendor", required=True, help="vendor 侧策略 vendor_sepolicy.cil")
    parser.add_argument(
        "--vendor-modules",
        action="append",
        default=[],
        metavar="<dir>",
        help=(
            "配方模块根目录（modules/、hal/ 或 service/）；"
            "按模块名合并 selinux/vendor_sepolicy.cil，可重复，后者覆盖前者"
        ),
    )
    parser.add_argument(
        "--allow-missing",
        action="append",
        default=[],
        metavar="类:许可",
        help="可以按行删掉的缺失许可，可重复",
    )
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    allowed = set()
    for pair in args.allow_missing:
        cls, _, perm = pair.partition(":")
        if not cls or not perm:
            print(f"--allow-missing 需要 类:许可 形式，收到 {pair!r}", file=sys.stderr)
            return 2
        allowed.add((cls, perm))

    classes = declared_perms(args.platform)
    with open(args.vendor, encoding="utf-8", errors="replace") as handle:
        lines = handle.readlines()
    if args.vendor_modules:
        from pathlib import Path

        chosen: dict[str, Path] = {}
        for directory in map(Path, args.vendor_modules):
            if not directory.is_dir():
                print(f"模块目录不存在: {directory}", file=sys.stderr)
                return 1
            for path in directory.glob("*/selinux/vendor_sepolicy.cil"):
                if path.is_file():
                    chosen[path.parent.parent.name] = path
        for name in sorted(chosen):
            path = chosen[name]
            with open(path, encoding="utf-8", errors="replace") as handle:
                fragment = handle.readlines()
            lines.append(f"; 模块 {name} 伴随材料\n")
            lines.extend(fragment)
            if fragment and not fragment[-1].endswith("\n"):
                lines.append("\n")
    used = used_perms(lines)
    missing = {(cls, perm) for cls, perm in used if cls not in classes or perm not in classes[cls]}
    fatal = sorted(missing - allowed)
    if fatal:
        for cls, perm in fatal:
            where = ",".join(str(n) for n in used[(cls, perm)][:4])
            print(f"缺 {cls}:{perm}（vendor 策略第 {where} 行）", file=sys.stderr)
        return 1

    dropped = []
    output = []
    for lineno, line in enumerate(lines, 1):
        kept = drop_statement(line, missing) if not line.lstrip().startswith(";") else line
        if kept is None:
            dropped.append(lineno)
            continue
        output.append(kept)
    with open(args.output, "w", encoding="utf-8") as handle:
        handle.writelines(output)

    if missing:
        names = "、".join(f"{cls}:{perm}" for cls, perm in sorted(missing))
        print(f"平台策略缺 {names}，已删掉 vendor 策略的第 {', '.join(map(str, dropped))} 行")
    else:
        print("vendor 策略用到的类与许可都在平台策略里")
    return 0


if __name__ == "__main__":
    sys.exit(main())
