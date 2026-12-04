#!/usr/bin/env python3
"""核对 evreader 自测 CSV：注入值与帧结构逐项对照。"""

import csv
import sys

# fmt: off
# 期望表用定长元组，顺序与 COLUMNS 一致。所有字段都必须对上，
# 包括沿用上一帧的坐标，这样 slot 状态跟踪出错时会被立刻发现。
COLUMNS = (
    "slot", "tracking_id", "x", "y", "pressure",
    "touch_major", "touch_minor", "orientation", "btn_touch", "fresh",
)

# 每项为一帧：(pointers, 该帧的行)
EXPECTED = [
    (1, [(0, 100, 1000, 2000, 77, 300, 200, 500, 1, 1)]),
    (1, [(0, 100, 1010, 2030, 80, 300, 200, 500, 1, 1)]),
    (2, [(0, 100, 1010, 2030, 80, 300, 200, 500, 1, 0),
         (1, 101, 3000, 4000, 55, 410, 310, -250, 1, 1)]),
    (2, [(0, 100, 1020, 2060, 80, 300, 200, 500, 1, 1),
         (1, 101, 3010, 4040, 55, 410, 310, -250, 1, 1)]),
    (1, [(0, 100, 1020, 2060, 80, 300, 200, 500, 1, 0),
         (1, -1, 3010, 4040, 55, 410, 310, -250, 1, 1)]),
    (0, [(0, -1, 1020, 2060, 80, 300, 200, 500, 0, 1)]),
]
# fmt: on


def read_rows(path):
    with open(path, newline="", encoding="utf-8") as handle:
        body = handle.readlines()
    columns = None
    data = []
    for line in body:
        if line.startswith("# columns "):
            columns = line[len("# columns ") :].strip().split(",")
        elif not line.startswith("#"):
            data.append(line)
    if columns is None:
        raise SystemExit("CSV 缺少 # columns 表头")
    reader = csv.DictReader(data, fieldnames=columns)
    return [{key: int(value) for key, value in row.items()} for row in reader]


def group_by_report(rows):
    """同一 SYN_REPORT 的行共享 t_us，据此切帧。"""
    groups = []
    current = []
    last_t = None
    for row in rows:
        if last_t is not None and row["t_us"] != last_t:
            groups.append(current)
            current = []
        current.append(row)
        last_t = row["t_us"]
    if current:
        groups.append(current)
    return groups


def check(path):
    rows = read_rows(path)
    if not rows:
        return ["CSV 里没有任何样本行"]

    groups = group_by_report(rows)
    if len(groups) != len(EXPECTED):
        return [f"帧数 {len(groups)}，预期 {len(EXPECTED)}"]

    errors = []
    prev_t = None
    for index, (group, (pointers, want_rows)) in enumerate(zip(groups, EXPECTED, strict=False)):
        label = f"帧 {index + 1}"
        if len(group) != len(want_rows):
            errors.append(f"{label} 行数 {len(group)}，预期 {len(want_rows)}")
            continue
        for got, want in zip(group, want_rows, strict=False):
            for column, value in zip(COLUMNS, want, strict=False):
                if got[column] != value:
                    errors.append(
                        f"{label} slot {got['slot']} 的 {column} 为 {got[column]}，预期 {value}"
                    )
            if got["pointers"] != pointers:
                errors.append(f"{label} 的 pointers 为 {got['pointers']}，预期 {pointers}")
            # 注入只发 BTN_TOUCH，没有笔与橡皮按键，tool 列应始终为手指
            if got["tool"] != 1:
                errors.append(f"{label} slot {got['slot']} 的 tool 为 {got['tool']}，预期 1")
        # 注入按 4 ms 步进，调度抖动留 3 ms 余量
        if prev_t is not None:
            dt = group[0]["t_us"] - prev_t
            if not 2000 <= dt <= 12000:
                errors.append(f"{label} 与上一帧间隔 {dt} us，超出 2000..12000")
        prev_t = group[0]["t_us"]
        # 内核上报到读取的延迟应在几十微秒量级
        lat = group[0]["lat_us"]
        if not -5000 <= lat <= 20000:
            errors.append(f"{label} 的 lat_us 为 {lat}，偏离合理范围")

    if not errors:
        print(f"帧数 {len(groups)}，行数 {len(rows)}，逐项与注入值一致")
    return errors


def main():
    errors = check(sys.argv[1])
    for line in errors:
        print(line, file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
