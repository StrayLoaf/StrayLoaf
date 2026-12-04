#!/usr/bin/python3
"""采集 HUAWEI M-Pencil 3 的 hidraw 原始报文。

报文节点按 HID_ID 匹配蓝牙总线与 VID/PID，不依赖 /dev/hidraw 编号：
笔重连后编号会变化，按编号写死的脚本会读错设备。

每行输出单调时钟（秒，微秒精度）、序号与报文十六进制。使用单调时钟
是因为设备没有可靠实时时钟，与 btmon 对照时以同一次采集的相对时间为准。

用法：
  pen-capture.py --duration 120 --out /tmp/pen-capture.log
  pen-capture.py --duration 120 --phases hover:20,stroke:20,press:20,lift:10 \
      --out /tmp/pen-capture.log

阶段标记写入输出流，形如 "MARK <名称> <单调时钟> <相对秒>"，与报文使用
同一时钟，离线分析可以按标记切分。
"""

import argparse
import contextlib
import os
import select
import subprocess
import sys
import time

# 蓝牙 HID 总线号为 0005，设备为 HUAWEI M-Pencil 3。
PEN_BUS = "0005"
PEN_VID = "000012D1"
PEN_PID = "000010A5"

HIDRAW_ROOT = "/sys/class/hidraw"

# 阶段名称到操作提示的映射，桌面通知直接使用这些文案。
PHASE_TEXT = {
    "away": "把笔放在桌上，离屏幕远一些",
    "hover": "笔尖离屏幕 5~10 mm 缓慢平移",
    "touch": "轻触屏幕并保持不动",
    "light": "最小压力慢慢画长横线",
    "hard": "用力压住画线，接近最大压力",
    "press": "逐渐加大压力并保持",
    "lift": "把笔移开屏幕 10 cm 以上并保持不动",
    "btn_down": "悬停，按住笔身侧键",
    "btn_up": "松开侧键，保持悬停",
    "btn_touch": "按住侧键并轻触书写",
    "btn_touch_up": "松开侧键并停止接触，保持悬停",
    "single": "轻点笔身 1 次，然后保持悬停等待",
    "double": "快速轻点笔身 2 次（双击），然后等待",
    "single3": "轻点笔身 3 次，每次间隔约 2 秒",
    "double3": "双击笔身 3 次，每次间隔约 2 秒",
    "side": "按住笔身侧键，先悬停再轻画",
    "eraser": "笔尾橡皮端朝下轻画；没有橡皮端则保持悬停",
    "tilt": "笔倾斜约 45 度悬停并书写",
}


def read_uevent(node):
    path = os.path.join(HIDRAW_ROOT, node, "device", "uevent")
    with open(path, encoding="ascii") as handle:
        text = handle.read()
    fields = {}
    for line in text.splitlines():
        key, sep, value = line.partition("=")
        if sep:
            fields[key] = value
    return fields


def find_pen_nodes():
    """返回匹配笔 VID/PID 的 hidraw 节点路径列表。"""
    nodes = []
    try:
        entries = sorted(os.listdir(HIDRAW_ROOT))
    except OSError:
        return nodes
    for entry in entries:
        try:
            fields = read_uevent(entry)
        except OSError:
            continue
        parts = fields.get("HID_ID", "").split(":")
        if len(parts) != 3:
            continue
        if parts[0] == PEN_BUS and parts[1].upper() == PEN_VID and parts[2].upper() == PEN_PID:
            nodes.append(os.path.join("/dev", entry))
    return nodes


def parse_phases(text):
    phases = []
    for item in text.split(","):
        item = item.strip()
        if not item:
            continue
        name, sep, seconds = item.partition(":")
        if not sep or not name:
            raise SystemExit(f"阶段格式无效：{item}，应为 名称:秒数")
        try:
            duration = float(seconds)
        except ValueError:
            raise SystemExit(f"阶段时长无效：{item}") from None
        if duration < 0:
            raise SystemExit(f"阶段时长不能为负：{item}")
        phases.append((name, duration))
    return phases


def open_pen_node(explicit):
    if explicit:
        return explicit
    nodes = find_pen_nodes()
    return nodes[0] if nodes else None


def active_session():
    """返回 seat0 上第一个非 root 会话的 (用户名, UID)，没有则返回 None。"""
    try:
        result = subprocess.run(
            ["loginctl", "list-sessions", "--no-legend"],
            check=False,
            capture_output=True,
            text=True,
            timeout=2,
        )
    except OSError, subprocess.SubprocessError:
        return None
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) < 4:
            continue
        uid, user, seat = parts[1], parts[2], parts[3]
        if seat != "seat0" or user in ("root", "-"):
            continue
        return user, uid
    return None


def notify(title, body):
    """向桌面会话发送 KDE 通知，没有可用会话时静默跳过。"""
    session = active_session()
    if session is None:
        return
    user, uid = session
    # runuser 会重置部分环境变量，D-Bus 地址必须在 env 里显式传入。
    with contextlib.suppress(OSError):
        subprocess.Popen(
            [
                "runuser",
                "-u",
                user,
                "--",
                "env",
                f"XDG_RUNTIME_DIR=/run/user/{uid}",
                f"DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/{uid}/bus",
                "notify-send",
                "-a",
                "StrayLoaf 数位笔",
                "-t",
                "5000",
                title,
                body,
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )


def main():
    parser = argparse.ArgumentParser(description="M-Pencil 3 hidraw 报文采集")
    parser.add_argument("--duration", type=float, default=30.0, help="采集时长，单位秒")
    parser.add_argument("--out", default="-", help="输出文件，默认标准输出")
    parser.add_argument("--node", default=None, help="指定 hidraw 节点，默认按 VID/PID 查找")
    parser.add_argument("--phases", default="", help="阶段日程，形如 hover:20,stroke:20")
    parser.add_argument("--lead-in", type=float, default=0.0, help="阶段开始前的等待秒数")
    parser.add_argument(
        "--anchor",
        choices=("start", "report"),
        default="report",
        help="阶段计时基准：start 为采集开始，report 为首条报文",
    )
    parser.add_argument("--notify", action="store_true", help="阶段切换时向桌面会话发送 KDE 通知")
    parser.add_argument("--stop-after-phases", action="store_true", help="全部阶段结束后停止采集")
    args = parser.parse_args()

    if args.duration <= 0:
        parser.error("--duration 必须大于 0")

    phases = parse_phases(args.phases)
    # 阶段名称允许使用中文，输出文件按 UTF-8 编码；报文与时间戳均为 ASCII，
    # 离线分析脚本按行切分，不受编码影响。
    # 输出文件在 finally 中关闭，便于同一段收尾逻辑处理标准输出
    out = sys.stdout if args.out == "-" else open(args.out, "w", encoding="utf-8")  # noqa: SIM115

    start = time.monotonic()
    deadline = start + args.duration
    # 没有阶段日程时把整段采集当作一个阶段，输出格式保持一致。
    if not phases:
        phases = [("capture", args.duration)]
    phase_index = 0
    # 阶段计时基准。按报文锚定时，笔没有上报的阶段标记不会提前推进，
    # 用户可以从容开始动作，采集整体仍受 duration 硬上限约束。
    if args.anchor == "start":
        anchor = start + args.lead_in
        next_phase_at = anchor
        if args.notify:
            notify("采集开始", f"{args.lead_in:.0f} 秒后进入第一阶段，请按通知操作")
    else:
        anchor = None
        next_phase_at = None

    fd = None
    seq = 0
    opens = 0
    report_ids = {}
    report_lens = {}

    def emit(line):
        out.write(line + "\n")
        out.flush()

    try:
        while True:
            now = time.monotonic()
            if now >= deadline:
                break

            if anchor is not None and phase_index >= len(phases):
                # 最后一个阶段的时间用完后结束采集，避免无人值守时一直运行。
                if args.stop_after_phases and now >= next_phase_at:
                    emit(f"DONE {now:.6f} {now - start:.3f}")
                    if args.notify:
                        notify("采集结束", "全部阶段完成，可以放下笔")
                    break
            elif anchor is not None and now >= next_phase_at:
                name, seconds = phases[phase_index]
                emit(f"MARK {name} {now:.6f} {now - start:.3f}")
                if args.notify:
                    notify(f"{name}（{seconds:.0f} 秒）", PHASE_TEXT.get(name, name))
                next_phase_at = now + seconds
                phase_index += 1

            if fd is None:
                node = open_pen_node(args.node)
                if node is None:
                    # 笔未连接或正在重连，静默等待，阶段标记照常推进。
                    time.sleep(0.05)
                    continue
                try:
                    fd = os.open(node, os.O_RDONLY | os.O_NONBLOCK)
                    opens += 1
                    # 同一行里的两个时间必须取自同一个时刻
                    opened_at = time.monotonic()
                    emit(f"OPEN {node} {opened_at:.6f} {opened_at - start:.3f}")
                except OSError:
                    time.sleep(0.05)
                    continue

            try:
                ready, _, _ = select.select([fd], [], [], 0.05)
            except OSError:
                ready = []
            if not ready:
                continue

            try:
                data = os.read(fd, 64)
            except BlockingIOError:
                continue
            except OSError:
                # 笔断开时节点失效，关闭后重新查找。两个时间取自同一时刻。
                closed_at = time.monotonic()
                emit(f"CLOSE {closed_at:.6f} {closed_at - start:.3f}")
                os.close(fd)
                fd = None
                continue

            if not data:
                continue

            if anchor is None:
                anchor = time.monotonic() + args.lead_in
                next_phase_at = anchor
                emit(f"ANCHOR {anchor:.6f} {anchor - start:.3f}")
                if args.notify:
                    notify("采集开始", "已检测到笔，保持悬停，第一段动作即将开始")

            seq += 1
            key = data[0]
            report_ids[key] = report_ids.get(key, 0) + 1
            report_lens[len(data)] = report_lens.get(len(data), 0) + 1
            emit(f"{time.monotonic():.6f} {seq} {data.hex()}")
    except KeyboardInterrupt:
        print("采集被中断", file=sys.stderr)
    finally:
        if fd is not None:
            os.close(fd)
        if out is not sys.stdout:
            out.close()

    summary = (
        f"done reports={seq} opens={opens} "
        f"anchor={'none' if anchor is None else f'{anchor - start:.3f}'} "
        f"ids={{{', '.join(f'0x{k:02x}:{v}' for k, v in sorted(report_ids.items()))}}} "
        f"lens={{{', '.join(f'{k}:{v}' for k, v in sorted(report_lens.items()))}}}"
    )
    print(summary, file=sys.stderr, flush=True)


if __name__ == "__main__":
    main()
