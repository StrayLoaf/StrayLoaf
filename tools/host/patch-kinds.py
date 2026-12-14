#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""统计补丁序列的层次分布，判定发布档是否残留诊断补丁。

每个配方目录里的 `series` 是补丁清单：每行一个补丁文件名，行尾用
`# kind: 名称` 标注这一条补丁与内核源码的耦合方式。层次取值固定：

  dt            只改设备树或设备树构建规则，产出可以脱离内核源码交付
  new-driver    新增的驱动文件，可以作为树外模块（Android 的 vendor 模块、
                Linux 的 DKMS 模块）
  driver-patch  修改内核里已有的驱动，模块化时需要整份重编所属模块
  core          内核主干流程（init、console、构建骨架）
  diag          只为开发期观测，发布档应当剔除，可叠加在任何层上

一条补丁同时具备多重性质时用 `+` 连接，例如 `new-driver+driver-patch`。

用法：
  tools/host/patch-kinds.py
  tools/host/patch-kinds.py --kind core
  tools/host/patch-kinds.py --profile release
"""

import argparse
import re
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent

KINDS = {
    "dt": "只改设备树",
    "new-driver": "新增驱动文件",
    "driver-patch": "修改已有驱动",
    "core": "内核主干流程",
    "diag": "开发期观测",
}

# series 里补丁行的写法：文件名与行尾注释之间至少两个空格，注释里再写 kind
PATCH_LINE = re.compile(r"^(?P<name>[^\s#]+\.patch)\s+(?P<comment>#.*)$")
KIND_TAG = re.compile(r"kind:\s*(?P<value>[^\s#]+)")


class Problem:
    """一处校验失败。单独成类是为了把文件名与理由一起打印。"""

    def __init__(self, path: Path, reason: str) -> None:
        self.path = path
        self.reason = reason


def parse_series(series: Path) -> tuple[list[tuple[str, list[str]]], list[Problem]]:
    """读出 series 里的补丁与层次，返回条目与校验问题。"""
    entries: list[tuple[str, list[str]]] = []
    problems: list[Problem] = []
    seen: Counter[str] = Counter()
    for line in series.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        matched = PATCH_LINE.match(stripped)
        if matched is None:
            problems.append(Problem(series, f"补丁行缺少 kind 标注：{line}"))
            continue
        name = matched.group("name")
        seen[name] += 1
        tag = KIND_TAG.search(matched.group("comment"))
        if tag is None:
            problems.append(Problem(series, f"补丁行缺少 kind 标注：{name}"))
            continue
        kinds = tag.group("value").split("+")
        unknown = [kind for kind in kinds if kind not in KINDS]
        if unknown:
            problems.append(Problem(series, f"{name} 的层次取值未知：{' '.join(unknown)}"))
            continue
        entries.append((name, kinds))

    for name, count in seen.items():
        if count > 1:
            problems.append(Problem(series, f"{name} 重复列出 {count} 次"))
    for name in [name for name, _ in entries]:
        if not (series.parent / name).is_file():
            problems.append(Problem(series, f"补丁文件不存在：{name}"))
    listed = {name for name, _ in entries}
    for stray in sorted(p.name for p in series.parent.glob("*.patch")):
        if stray not in listed:
            problems.append(Problem(series, f"补丁未列入 series：{stray}"))
    return entries, problems


def find_series(root: Path) -> list[Path]:
    """找出仓库里全部内核补丁的 series 文件，按路径排序。

    只取配方的 `patches/` 与 `shared/patches/` 两处。`shared/patches/external/`
    下放的是其他组件的补丁（U-Boot 一类），层次分类不适用，不参与统计。
    """
    found = list(root.glob("recipe/*/*/patches/series"))
    found += list(root.glob("recipe/*/*/shared/patches/series"))
    return sorted(path for path in found if path.is_file())


def shown(path: Path) -> str:
    """输出用的路径：仓库内的写相对路径，仓库外的保留绝对路径。"""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def report(entries: list[tuple[str, list[str]]], series: Path) -> None:
    """按层次分组打印补丁清单。"""
    print(shown(series))
    groups: dict[str, list[str]] = {kind: [] for kind in KINDS}
    for name, kinds in entries:
        for kind in kinds:
            groups[kind].append(name)
    for kind, label in KINDS.items():
        names = groups[kind]
        print(f"  {kind:<13} {len(names):>3} 条  {label}")
        for name in names:
            print(f"      {name}")
    print(f"  合计 {len(entries)} 条")


def main() -> int:
    parser = argparse.ArgumentParser(description="统计补丁序列的层次分布")
    parser.add_argument("series", nargs="*", type=Path, help="series 文件，缺省扫描整个仓库")
    parser.add_argument("--kind", choices=sorted(KINDS), help="只列某个层次")
    parser.add_argument(
        "--profile",
        choices=["release"],
        help="按发布档判定：诊断类补丁仍然存在时终止",
    )
    args = parser.parse_args()

    series_files = args.series or find_series(ROOT)
    if not series_files:
        print("没有找到 series 文件", file=sys.stderr)
        return 1

    problems: list[Problem] = []
    total: Counter[str] = Counter()
    for series in series_files:
        entries, found = parse_series(series)
        problems.extend(found)
        if args.kind:
            hit = [(name, kinds) for name, kinds in entries if args.kind in kinds]
            print(shown(series))
            for name, _ in hit:
                print(f"  {name}")
            total[args.kind] += len(hit)
        else:
            report(entries, series)
        if args.profile == "release":
            for name, kinds in entries:
                if "diag" in kinds:
                    problems.append(Problem(series, f"发布档里仍保留诊断补丁：{name}"))
        if not args.kind:
            for _, kinds in entries:
                for kind in kinds:
                    total[kind] += 1

    if args.kind:
        print(f"合计 {total[args.kind]} 条")

    if problems:
        print("", file=sys.stderr)
        for problem in problems:
            print(f"{shown(problem.path)}: {problem.reason}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
