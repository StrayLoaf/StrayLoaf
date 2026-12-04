#!/usr/bin/python3
"""解析内核日志中的 nvt-pen-frame 十六进制帧。

输入为 dmesg 或 journalctl 的输出，每一帧以 "nvt-pen-frame:" 开头，
后续行为 print_hex_dump 的 16 字节行。脚本重建整帧后按厂商布局计算
笔尖线号与面板像素，用于离线复核内核解算结果。

帧布局：偏移 6 起为同步字与序号，节点数据从偏移 12 开始。
X 轴为节点 893..924 连续 32 线；Y 轴为基址 989 与 1385 的两组
4 相位跨步数组，每相位 50 线，取幅度最大者，再按幅度加权融合。

用法：
  pen-frame-parse.py pen-frames.log
  pen-frame-parse.py pen-frames.log --region 880 1060
"""

import argparse
import re
import sys

NODE_OFF = 12
X_OFF = 893
X_LINES = 32
Y_BASE0 = 989
Y_BASE1 = 1385
Y_PHASES = 4
Y_SLOTS = 50
Y_STRIDE = 4

# 解算访问到的最大节点与完整帧的最小长度
MAX_NODE = max(X_OFF + X_LINES - 1, Y_BASE1 + Y_PHASES - 1 + (Y_SLOTS - 1) * Y_STRIDE)
MIN_FRAME_LEN = NODE_OFF + (MAX_NODE + 1) * 2

HEX_LINE = re.compile(r"^\s*([0-9a-fA-F]{8}):\s+((?:[0-9a-fA-F]{2}\s*)+)$")


def parse_frames(path):
    frames = []
    current = bytearray()

    with open(path, encoding="utf-8", errors="replace") as handle:
        for line in handle:
            # print_hex_dump 每一行都带同一个前缀，按偏移列切分帧：
            # 偏移 0 开始新帧，其余行必须与当前长度衔接。
            body = line
            for candidate in ("nvt-pen-frame:", "nvt-frame:"):
                if candidate in body:
                    body = body.split(candidate, 1)[1]
                    break
            else:
                continue

            match = HEX_LINE.match(body)
            if not match:
                continue

            offset = int(match.group(1), 16)
            data = bytes.fromhex(match.group(2))
            if offset == 0:
                if current:
                    frames.append(bytes(current))
                current = bytearray()
            if offset != len(current):
                # 偏移不连续说明帧被截断，丢弃当前内容重新同步
                current = bytearray()
                if offset != 0:
                    continue
            current.extend(data)

    if current:
        frames.append(bytes(current))

    # 截断帧缺少 Y 轴尾部节点，继续解算会读到相邻字节或越界
    complete = [f for f in frames if len(f) >= MIN_FRAME_LEN]
    dropped = len(frames) - len(complete)
    if dropped:
        print(f"丢弃 {dropped} 个截断帧（少于 {MIN_FRAME_LEN} 字节）", file=sys.stderr)
    return complete


def u16(frame, node):
    off = NODE_OFF + node * 2
    return frame[off] | (frame[off + 1] << 8)


def q10(values):
    """峰值线号 × 1024 + 512，再用相邻两线插值到 1/1024 线。"""
    best = max(range(len(values)), key=lambda i: values[i])
    base = best * 1024 + 512
    if best == 0 or best == len(values) - 1:
        return base, best
    peak, left, right = values[best], values[best - 1], values[best + 1]
    lo = min(left, right)
    den = peak - lo
    if den <= 0:
        return base, best
    step = (max(left, right) - lo) * 1024 / den
    return base + (step / 2 if right >= left else -step / 2), best


def y_track(frame, base):
    best = None
    for phase in range(Y_PHASES):
        values = [u16(frame, base + phase + i * Y_STRIDE) for i in range(Y_SLOTS)]
        amp = max(values)
        if best is None or amp > best[0]:
            best = (amp, phase, values)
    if best is None or best[0] == 0:
        return None
    amp, phase, values = best
    q, line = q10(values)
    return q, amp, line, phase


def x_px(q):
    # 窗口起点 893 比厂商标定脚本早 3 个节点，截距相应减去 1199.5
    return (0.390453 * q + 5.96) / 8


def y_px(q):
    return (0.408203 * q - 297.45) / 8


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument(
        "--region",
        nargs=2,
        type=int,
        default=None,
        help="输出节点区间的原始值，参数为起止节点",
    )
    parser.add_argument("--limit", type=int, default=0, help="最多处理多少帧，0 表示全部")
    args = parser.parse_args()

    frames = parse_frames(args.log)
    print(f"帧数 {len(frames)}，长度 {sorted({len(f) for f in frames})}")

    limit = args.limit if args.limit else len(frames)
    for index, frame in enumerate(frames[:limit]):
        status = " ".join(f"{b:02x}" for b in frame[:6])
        sync = " ".join(f"{b:02x}" for b in frame[6:10])
        xq, xline = q10([u16(frame, X_OFF + i) for i in range(X_LINES)])
        y0 = y_track(frame, Y_BASE0)
        y1 = y_track(frame, Y_BASE1)
        if y0 and y1:
            yq = (y0[0] * y0[1] + y1[0] * y1[1]) / (y0[1] + y1[1])
        elif y0 or y1:
            yq = (y0 or y1)[0]
        else:
            yq = None
        ys = f"{y_px(yq):7.1f}" if yq is not None else "   ----"
        print(
            f"{index:4d} status {status} sync {sync} "
            f"x {xline:2d}/{xq:9.1f}/{x_px(xq):7.1f} "
            f"y0 {(y0[2] if y0 else -1):2d}/{y0[0] if y0 else 0:9.1f} "
            f"y1 {(y1[2] if y1 else -1):2d}/{y1[0] if y1 else 0:9.1f} "
            f"py {ys}"
        )

    if args.region:
        start, end = args.region
        start = max(start, 0)
        end = min(end, MAX_NODE + 1)
        if start >= end:
            parser.error(f"--region 超出节点范围 0..{MAX_NODE}")
        for index, frame in enumerate(frames[:limit]):
            values = [u16(frame, n) for n in range(start, end)]
            print(f"frame {index}: " + " ".join(f"{v:04x}" for v in values))


if __name__ == "__main__":
    main()
