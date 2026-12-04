#!/usr/bin/python3
"""分析 pen-capture.py 采集到的 hidraw 报文。

脚本只做统计与切分，不预设报文布局：按阶段分组后，对每种报文与
每个字节偏移输出取值范围与不同取值个数，用于从原始数据反推字段
含义。压力字段按小端 16 位候选偏移单独统计。

用法：
  pen-analyze.py dumps/extracted/pen-capture/1/pen-cap-1.log
  pen-analyze.py CAPTURE --type 0x55 --hexdump
"""

import argparse
from collections import Counter, OrderedDict


def byte_range(values):
    return min(values), max(values)


def parse_capture(path):
    phases = OrderedDict()
    current = "prelude"
    phases[current] = []
    with open(path, encoding="ascii", errors="replace") as handle:
        for line in handle:
            parts = line.split()
            if not parts:
                continue
            tag = parts[0]
            if tag == "MARK" and len(parts) >= 4:
                current = parts[1]
                phases.setdefault(current, [])
                phases[current].append(("MARK", float(parts[2]), None))
            elif tag == "ANCHOR" and len(parts) >= 3:
                phases[current].append(("ANCHOR", float(parts[1]), None))
            elif tag in ("OPEN", "CLOSE"):
                phases[current].append((tag, float(parts[2]), parts[1]))
            elif tag.upper() == "DONE":
                continue
            else:
                # 报文行：<单调时钟> <序号> <hex>
                if len(parts) >= 3:
                    try:
                        data = bytes.fromhex(parts[2])
                    except ValueError:
                        continue
                    phases[current].append(("DATA", float(parts[0]), data))
    return phases


def report_stats(reports):
    """reports 为 bytes 列表，返回每个偏移的统计。"""
    length = max(len(r) for r in reports)
    offsets = []
    for index in range(length):
        values = [r[index] for r in reports if len(r) > index]
        low, high = byte_range(values)
        offsets.append((index, low, high, len(set(values))))
    return offsets


def pair_stats(reports, offset):
    values = [r[offset] | (r[offset + 1] << 8) for r in reports if len(r) > offset + 1]
    if not values:
        return None
    low, high = byte_range(values)
    return low, high, len(set(values))


def main():
    parser = argparse.ArgumentParser(description="分析 M-Pencil 3 hidraw 采集")
    parser.add_argument("capture", help="pen-capture.py 输出文件")
    parser.add_argument("--type", default=None, help="只看指定报告 ID，如 0x55")
    parser.add_argument("--hexdump", action="store_true", help="输出阶段内去重后的完整报文")
    args = parser.parse_args()

    wanted = None
    if args.type is not None:
        wanted = int(args.type, 16)

    phases = parse_capture(args.capture)
    for name, events in phases.items():
        reports = [data for kind, _, data in events if kind == "DATA"]
        marks = [t for kind, t, _ in events if kind == "MARK"]
        if not reports and not marks:
            continue
        print(f"== 阶段 {name}: 报文 {len(reports)} 条")
        if not reports:
            continue
        by_id = {}
        for data in reports:
            by_id.setdefault(data[0], []).append(data)
        for report_id in sorted(by_id):
            if wanted is not None and report_id != wanted:
                continue
            group = by_id[report_id]
            lengths = Counter(len(r) for r in group)
            print(f"  报告 0x{report_id:02x}: {len(group)} 条，长度 {dict(lengths)}")
            print("    偏移  最小  最大  取值数")
            for index, low, high, distinct in report_stats(group):
                print(f"    {index:4d}  {low:4d}  {high:4d}  {distinct:5d}")
            # 0x55 的四路压力候选：偏移 3、5、7、9 起的小端 16 位。
            if report_id == 0x55:
                for offset in (3, 5, 7, 9):
                    stats = pair_stats(group, offset)
                    if stats is None:
                        continue
                    low, high, distinct = stats
                    print(f"    LE16[{offset:2d}]: 最小 {low:5d} 最大 {high:5d} 取值 {distinct}")
            if args.hexdump:
                for data in sorted(set(group)):
                    print(f"    {data.hex()}")


if __name__ == "__main__":
    main()
