#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""分析手写笔测试应用采集的 CSV，并可与 evreader 原始流对照。

测试重点是运动轨迹的噪声、压力抖动、采样间隔和输入层合并情况。
定位噪声来源时先看应用 CSV 的局部残差；若同时采集 evreader，用原始
驱动单位的残差与换算后的像素残差对照，判断噪声落在输入层之前还是之后。

用法：
  tools/pen-test/analyze.py path/to/pen-*.csv
  tools/pen-test/analyze.py path/to/pen-*.csv --evreader path/to/evreader.csv
"""

from __future__ import annotations

import argparse
import csv
import math
import statistics
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

ACTION_UP = 1
ACTION_MOVE = 2
ACTION_CANCEL = 3
ACTION_POINTER_DOWN = 5
ACTION_POINTER_UP = 6
ACTION_HOVER_MOVE = 7
ACTION_HOVER_ENTER = 9
ACTION_HOVER_EXIT = 10
HOVER_ACTIONS = {ACTION_HOVER_MOVE, ACTION_HOVER_ENTER, ACTION_HOVER_EXIT}

# 驱动坐标整数映射到屏幕像素的步长为 0.125 px；InputConsumer 重采样插值坐标会偏离该网格
GRID_PX = 0.125
# 分析脚本统一用 2 表示笔、3 表示橡皮；MotionEvent 的 ERASER 为 4，evreader 的橡皮为 3
APP_TOOL_MAP = {2: 2, 4: 3}


@dataclass
class Point:
    t_us: int
    recv_us: int
    x: float
    y: float
    pressure: float
    tool: int
    is_current: bool = True
    resampled: bool = False


@dataclass
class Frame:
    frame: int
    action: int
    recv_us: int
    history_size: int
    samples: list[Point]


@dataclass
class AppData:
    path: Path
    started: str
    build: str
    clock: str
    display_w: int
    display_h: int
    density: str
    devices: list[str]
    frames: list[Frame]
    marks: list[tuple[int, int, str]]


@dataclass
class EvData:
    path: Path
    started: str
    device: str
    ranges: dict[str, tuple[int, int]]
    points: list[dict[str, int]]
    strokes: list[list[Point]]
    hovers: list[list[Point]]


@dataclass
class MotionStats:
    n: int
    n_coord: int
    n_pressure: int
    n_resampled: int
    duration_ms: float
    rate_hz: float
    rate_all_hz: float
    path_px: float
    net_px: float
    step_med: float
    step_p95: float
    step_max: float
    line_rms: float
    line_p95: float
    line_max: float
    jitter_n: int
    jitter_rms_x: float
    jitter_rms_y: float
    jitter_rms: float
    jitter_p95: float
    jitter_max: float
    jitter_rms_raw: float
    lag1: float
    out1: int
    out3: int
    out8: int
    p_min: float
    p_max: float
    p_mean: float
    p_rms: float
    p_p95: float
    p_max_dev: float
    tools: str
    t0_us: int
    t1_us: int
    bbox_diag: float
    hold_std_x: float
    hold_std_y: float
    mark: str = ""


def mean(values: list[float]) -> float:
    return statistics.fmean(values) if values else 0.0


def rms(values: list[float]) -> float:
    return math.sqrt(sum(v * v for v in values) / len(values)) if values else 0.0


def quantile(values: list[float], q: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    pos = (len(ordered) - 1) * q
    low = math.floor(pos)
    high = math.ceil(pos)
    if low == high:
        return ordered[low]
    frac = pos - low
    return ordered[low] * (1 - frac) + ordered[high] * frac


def solve_linear(matrix: list[list[float]], rhs: list[float]) -> list[float] | None:
    n = len(rhs)
    augmented = [matrix[i][:] + [rhs[i]] for i in range(n)]
    for col in range(n):
        pivot = max(range(col, n), key=lambda row: abs(augmented[row][col]))
        if abs(augmented[pivot][col]) < 1e-12:
            return None
        augmented[col], augmented[pivot] = augmented[pivot], augmented[col]
        value = augmented[col][col]
        for row in range(col + 1, n):
            factor = augmented[row][col] / value
            if factor == 0:
                continue
            for index in range(col, n + 1):
                augmented[row][index] -= factor * augmented[col][index]
    result = [0.0] * n
    for row in range(n - 1, -1, -1):
        total = augmented[row][n] - sum(
            augmented[row][col] * result[col] for col in range(row + 1, n)
        )
        result[row] = total / augmented[row][row]
    return result


def fit_center(values: list[float], times: list[float], center: int, window: int) -> float | None:
    """在局部窗口按实际时间戳拟合多项式，返回中心时刻的拟合值。"""
    start = center - window // 2
    stop = start + window
    rel = [times[i] - times[center] for i in range(start, stop)]
    scale = max(abs(v) for v in rel)
    if scale <= 0:
        return None
    xs = [v / scale for v in rel]
    ys = [values[i] for i in range(start, stop)]
    for degree in (3, 2, 1):
        size = degree + 1
        matrix = [[sum(x ** (k + m) for x in xs) for m in range(size)] for k in range(size)]
        rhs = [sum(y * (x**k) for x, y in zip(xs, ys, strict=True)) for k in range(size)]
        coeffs = solve_linear(matrix, rhs)
        if coeffs is not None:
            return coeffs[0]
    return None


def local_poly_residuals(values: list[float], times: list[int]) -> dict[int, float]:
    """7 点局部多项式残差，按样本实际时间戳拟合，避免采样间隔不齐引入误差。"""
    n = len(values)
    if n < 7:
        return {}
    rel_times = [t / 1_000_000.0 for t in times]
    result: dict[int, float] = {}
    for index in range(3, n - 3):
        fitted = fit_center(values, rel_times, index, 7)
        if fitted is not None:
            result[index] = values[index] - fitted
    return result


def lag1_corr(values: list[float]) -> float:
    if len(values) < 3:
        return 0.0
    center = mean(values)
    denom = sum((v - center) ** 2 for v in values)
    if denom == 0:
        return 0.0
    return (
        sum((values[i] - center) * (values[i + 1] - center) for i in range(len(values) - 1)) / denom
    )


def coordinate_change_points(points: list[Point]) -> list[Point]:
    """只保留更新坐标的原始样本，剔除重采样与压力更新时的旧坐标重复行。"""
    sequence = [p for p in points if not p.resampled]
    if not sequence:
        sequence = points
    result: list[Point] = []
    for point in sequence:
        if result and abs(point.x - result[-1].x) < 1e-4 and abs(point.y - result[-1].y) < 1e-4:
            continue
        result.append(point)
    return result


def pressure_change_points(points: list[Point]) -> list[Point]:
    """只保留压力发生变化的样本，压力与坐标分属两条上报链路。"""
    result: list[Point] = []
    for point in points:
        if point.resampled:
            continue
        if result and abs(point.pressure - result[-1].pressure) < 1e-5:
            continue
        result.append(point)
    return result


def motion_stats(
    points: list[Point],
    raw_scale: float,
    pressure_max: float,
    mark: str = "",
) -> MotionStats:
    n = len(points)
    coord = coordinate_change_points(points)
    pressure_points = pressure_change_points(points)
    n_coord = len(coord)
    n_pressure = len(pressure_points)
    n_resampled = sum(1 for p in points if p.resampled)
    xs = [p.x for p in coord]
    ys = [p.y for p in coord]
    ts = [p.t_us for p in coord]
    ts_base = [p.t_us for p in points]
    ps = [p.pressure * pressure_max for p in pressure_points]
    ts_p = [p.t_us for p in pressure_points]
    duration_us = ts_base[-1] - ts_base[0] if len(ts_base) > 1 else 0
    duration_ms = duration_us / 1000.0
    rate_hz = (len(coord) - 1) * 1_000_000.0 / duration_us if duration_us > 0 else 0.0
    rate_all_hz = (n - 1) * 1_000_000.0 / duration_us if duration_us > 0 else 0.0

    steps = [math.hypot(xs[i] - xs[i - 1], ys[i] - ys[i - 1]) for i in range(1, len(coord))]
    path_px = sum(steps)
    net_px = math.hypot(xs[-1] - xs[0], ys[-1] - ys[0]) if len(coord) > 1 else 0.0

    mx = mean(xs)
    my = mean(ys)
    vx = sum((x - mx) ** 2 for x in xs) / len(xs)
    vy = sum((y - my) ** 2 for y in ys) / len(ys)
    cov = sum((x - mx) * (y - my) for x, y in zip(xs, ys, strict=True)) / len(xs)
    angle = 0.5 * math.atan2(2 * cov, vx - vy)
    nx = -math.sin(angle)
    ny = math.cos(angle)
    perp = [(x - mx) * nx + (y - my) * ny for x, y in zip(xs, ys, strict=True)]
    perp_abs = [abs(v) for v in perp]

    rx_map = local_poly_residuals(xs, ts)
    ry_map = local_poly_residuals(ys, ts)
    valid_indices = sorted(set(rx_map) & set(ry_map))
    jitter_n = len(valid_indices)
    if jitter_n:
        rx = [rx_map[i] for i in valid_indices]
        ry = [ry_map[i] for i in valid_indices]
        radial = [math.hypot(rx_map[i], ry_map[i]) for i in valid_indices]
        jitter_rms = rms(radial)
        jitter_p95 = quantile(radial, 0.95)
        jitter_max = max(radial)
        jitter_rms_x = rms(rx)
        jitter_rms_y = rms(ry)
        lag = (lag1_corr(rx) + lag1_corr(ry)) / 2.0
        out1 = sum(1 for v in radial if v > 1.0)
        out3 = sum(1 for v in radial if v > 3.0)
        out8 = sum(1 for v in radial if v > 8.0)
    else:
        jitter_rms = jitter_p95 = jitter_max = 0.0
        jitter_rms_x = jitter_rms_y = 0.0
        lag = 0.0
        out1 = out3 = out8 = 0

    p_map = local_poly_residuals(ps, ts_p)
    if p_map:
        p_res = list(p_map.values())
        p_rms = rms(p_res)
        p_p95 = quantile([abs(v) for v in p_res], 0.95)
        p_max_dev = max(abs(v) for v in p_res)
    else:
        p_rms = p_p95 = p_max_dev = 0.0

    span_x = max(xs) - min(xs)
    span_y = max(ys) - min(ys)
    tools = "/".join(str(t) for t in sorted({p.tool for p in points}))
    return MotionStats(
        n=n,
        n_coord=n_coord,
        n_pressure=n_pressure,
        n_resampled=n_resampled,
        duration_ms=duration_ms,
        rate_hz=rate_hz,
        rate_all_hz=rate_all_hz,
        path_px=path_px,
        net_px=net_px,
        step_med=quantile(steps, 0.5),
        step_p95=quantile(steps, 0.95),
        step_max=max(steps) if steps else 0.0,
        line_rms=rms(perp),
        line_p95=quantile(perp_abs, 0.95),
        line_max=max(perp_abs) if perp_abs else 0.0,
        jitter_n=jitter_n,
        jitter_rms_x=jitter_rms_x,
        jitter_rms_y=jitter_rms_y,
        jitter_rms=jitter_rms,
        jitter_p95=jitter_p95,
        jitter_max=jitter_max,
        jitter_rms_raw=jitter_rms * raw_scale,
        lag1=lag,
        out1=out1,
        out3=out3,
        out8=out8,
        p_min=min(ps) if ps else 0.0,
        p_max=max(ps) if ps else 0.0,
        p_mean=mean(ps),
        p_rms=p_rms,
        p_p95=p_p95,
        p_max_dev=p_max_dev,
        tools=tools,
        t0_us=ts_base[0],
        t1_us=ts_base[-1],
        bbox_diag=math.hypot(span_x, span_y),
        hold_std_x=statistics.pstdev(xs) if len(coord) > 1 else 0.0,
        hold_std_y=statistics.pstdev(ys) if len(coord) > 1 else 0.0,
        mark=mark,
    )


def is_resampled(x: float, y: float) -> bool:
    return abs(x / GRID_PX - round(x / GRID_PX)) > 0.002 or (
        abs(y / GRID_PX - round(y / GRID_PX)) > 0.002
    )


def append_unique(segment: list[Point], points: list[Point]) -> None:
    for point in points:
        if segment:
            last = segment[-1]
            if (
                last.t_us == point.t_us
                and abs(last.x - point.x) < 1e-6
                and abs(last.y - point.y) < 1e-6
                and abs(last.pressure - point.pressure) < 1e-7
            ):
                continue
        segment.append(point)


def parse_app(path: Path) -> AppData:
    lines = path.read_text(encoding="utf-8").splitlines()
    columns: list[str] = []
    started = ""
    build = ""
    clock = ""
    display_w = 0
    display_h = 0
    density = ""
    devices: list[str] = []
    marks: list[tuple[int, int, str]] = []
    data_lines: list[str] = []
    for line in lines:
        if line.startswith("# columns "):
            columns = line[len("# columns ") :].split(",")
        elif line.startswith("# mark "):
            parts = line.split()
            if len(parts) >= 4:
                marks.append((int(parts[2]), int(parts[3]), " ".join(parts[4:])))
        elif line.startswith("# started "):
            started = line[len("# started ") :]
        elif line.startswith("# build "):
            build = line[len("# build ") :]
        elif line.startswith("# clock "):
            clock = line[len("# clock ") :]
        elif line.startswith("# display "):
            parts = line[len("# display ") :].split()
            if parts and "x" in parts[0]:
                width_text, height_text = parts[0].split("x", 1)
                display_w = int(width_text)
                display_h = int(height_text)
            if len(parts) >= 3 and parts[1] == "density":
                density = parts[2]
        elif line.startswith("# device "):
            devices.append(line[len("# device ") :])
        elif line.startswith("#") or not line.strip():
            continue
        else:
            data_lines.append(line)
    if not columns:
        raise SystemExit(f"{path}: 缺少 # columns 表头")

    by_frame: dict[int, list[dict[str, str]]] = {}
    for row in csv.DictReader(data_lines, fieldnames=columns):
        try:
            frame = int(row["frame"])
            pointer = int(row["pointer"])
            tool = APP_TOOL_MAP.get(int(row["tool_type"]))
        except KeyError, TypeError, ValueError:
            continue
        if pointer != 0 or tool is None:
            continue
        by_frame.setdefault(frame, []).append(row)

    frames: list[Frame] = []
    for frame_id, rows in by_frame.items():
        rows.sort(key=lambda r: int(r["sample"]))
        history_size = int(rows[0]["history_size"])
        action = int(rows[0]["action"])
        recv_us = int(rows[0]["recv_us"])
        samples = []
        for row in rows:
            x = float(row["view_x"])
            y = float(row["view_y"])
            sample_tool = APP_TOOL_MAP[int(row["tool_type"])]
            samples.append(
                Point(
                    t_us=int(row["t_us"]),
                    recv_us=int(row["recv_us"]),
                    x=x,
                    y=y,
                    pressure=float(row["pressure"]),
                    tool=sample_tool,
                    is_current=int(row["sample"]) == history_size,
                    resampled=is_resampled(x, y),
                )
            )
        frames.append(Frame(frame_id, action, recv_us, history_size, samples))
    return AppData(
        path=path,
        started=started,
        build=build,
        clock=clock,
        display_w=display_w,
        display_h=display_h,
        density=density,
        devices=devices,
        frames=frames,
        marks=marks,
    )


def segment_contact(frames: list[Frame]) -> list[list[Point]]:
    strokes: list[list[Point]] = []
    active: list[Point] = []
    for frame in frames:
        action = frame.action
        if action in HOVER_ACTIONS:
            if active:
                strokes.append(active)
                active = []
            continue
        if action == 0:  # ACTION_DOWN
            if active:
                strokes.append(active)
            active = []
            append_unique(active, frame.samples)
        elif action == ACTION_UP:
            if not active:
                active = []
            append_unique(active, frame.samples)
            strokes.append(active)
            active = []
        elif action == ACTION_CANCEL:
            if active:
                strokes.append(active)
            active = []
        elif action in (ACTION_MOVE, ACTION_POINTER_DOWN, ACTION_POINTER_UP):
            if not active:
                active = []
            append_unique(active, frame.samples)
    if active:
        strokes.append(active)
    return [stroke for stroke in strokes if len(stroke) >= 2]


def segment_hover(frames: list[Frame]) -> list[list[Point]]:
    sessions: list[list[Point]] = []
    current: list[Point] = []
    last_t = 0
    for frame in frames:
        action = frame.action
        if action not in HOVER_ACTIONS:
            if current:
                sessions.append(current)
                current = []
                last_t = 0
            continue
        if action == ACTION_HOVER_ENTER:
            if current:
                sessions.append(current)
            current = []
            last_t = 0
        elif action == ACTION_HOVER_EXIT:
            if current:
                sessions.append(current)
                current = []
                last_t = 0
            continue
        if current and frame.samples and last_t and frame.samples[0].t_us - last_t > 500_000:
            sessions.append(current)
            current = []
            last_t = 0
        if not current:
            current = []
        append_unique(current, frame.samples)
        if frame.samples:
            last_t = frame.samples[-1].t_us
    if current:
        sessions.append(current)
    return [session for session in sessions if len(session) >= 2]


def parse_evreader(path: Path, display_w: int = 2560) -> EvData:
    lines = path.read_text(encoding="utf-8").splitlines()
    columns: list[str] = []
    started = ""
    device = ""
    ranges: dict[str, tuple[int, int]] = {}
    data_lines: list[str] = []
    for line in lines:
        if line.startswith("# columns "):
            columns = line[len("# columns ") :].split(",")
        elif line.startswith("# started "):
            started = line[len("# started ") :]
        elif line.startswith("# device "):
            device = line[len("# device ") :]
        elif line.startswith("# range "):
            parts = line[len("# range ") :].split()
            if len(parts) >= 4:
                ranges[parts[1]] = (int(parts[2]), int(parts[3]))
        elif line.startswith("#") or not line.strip():
            continue
        else:
            data_lines.append(line)
    if not columns:
        raise SystemExit(f"{path}: 缺少 # columns 表头")
    raw_points: list[dict[str, int]] = []
    for row in csv.DictReader(data_lines, fieldnames=columns):
        try:
            tool = int(row["tool"])
            if tool not in (2, 3):
                continue
            raw_points.append(
                {
                    "t_us": int(row["t_us"]),
                    "mono_us": int(row["mono_us"]),
                    "x": int(row["x"]),
                    "y": int(row["y"]),
                    "pressure": int(row["pressure"]),
                    "btn_touch": int(row["btn_touch"]),
                    "tool": tool,
                }
            )
        except KeyError, TypeError, ValueError:
            continue
    ev = EvData(path, started, device, ranges, raw_points, [], [])
    raw_to_px = raw_scale_for_ev(ev, display_w)
    raw_pressure_max = pressure_max_for_ev(ev)
    strokes: list[list[Point]] = []
    hovers: list[list[Point]] = []
    cur_stroke: list[Point] = []
    cur_hover: list[Point] = []
    for raw in raw_points:
        point = Point(
            t_us=raw["t_us"],
            recv_us=raw["mono_us"],
            x=raw["x"] / raw_to_px,
            y=raw["y"] / raw_to_px,
            pressure=raw["pressure"] / raw_pressure_max,
            tool=raw["tool"],
        )
        if raw["btn_touch"]:
            if cur_hover:
                hovers.append(cur_hover)
                cur_hover = []
            cur_stroke.append(point)
        else:
            if cur_stroke:
                strokes.append(cur_stroke)
                cur_stroke = []
            if cur_hover and point.t_us - cur_hover[-1].t_us > 500_000:
                hovers.append(cur_hover)
                cur_hover = []
            cur_hover.append(point)
    if cur_stroke:
        strokes.append(cur_stroke)
    if cur_hover:
        hovers.append(cur_hover)
    ev.strokes = [stroke for stroke in strokes if len(stroke) >= 2]
    ev.hovers = [hover for hover in hovers if len(hover) >= 2]
    return ev


def raw_scale_for_ev(ev: EvData, display_w: int) -> float:
    if "ABS_X" in ev.ranges:
        low, high = ev.ranges["ABS_X"]
        if high > low and display_w > 0:
            return (high - low + 1) / display_w
    return 8.0


def pressure_max_for_ev(ev: EvData) -> float:
    if "ABS_PRESSURE" in ev.ranges:
        low, high = ev.ranges["ABS_PRESSURE"]
        if high > low:
            return float(high - low)
    return 4095.0


def interval_stats(times: list[int]) -> tuple[float, float, float, int]:
    diffs = [b - a for a, b in zip(times, times[1:], strict=False)]
    positive = [d for d in diffs if d > 0]
    nonpositive = len(diffs) - len(positive)
    if not positive:
        return 0.0, 0.0, 0.0, nonpositive
    return (
        quantile(positive, 0.5) / 1000.0,
        quantile(positive, 0.95) / 1000.0,
        max(positive) / 1000.0,
        nonpositive,
    )


def label_for_time(marks: list[tuple[int, int, str]], recv_us: int) -> str:
    label = ""
    for _, mark_us, name in marks:
        if mark_us <= recv_us:
            label = name
    return label


def aggregate_line(stats_list: list[MotionStats], pressure_max: float) -> str:
    valid = [s for s in stats_list if s.jitter_n > 0]
    all_rate = [s.rate_hz for s in stats_list if s.rate_hz > 0]
    all_rate_all = [s.rate_all_hz for s in stats_list if s.rate_all_hz > 0]
    all_jitter = [s.jitter_rms for s in valid]
    all_jitter_p95 = [s.jitter_p95 for s in valid]
    all_jitter_raw = [s.jitter_rms_raw for s in valid]
    all_line = [s.line_rms for s in stats_list]
    all_step = [s.step_p95 for s in stats_list]
    all_p_rms = [s.p_rms for s in valid]
    all_resampled = [s.n_resampled for s in stats_list]
    lines = []
    if all_rate:
        lines.append(
            f"   坐标更新率中位 {statistics.median(all_rate):.1f} Hz；"
            f"事件率中位 {statistics.median(all_rate_all) if all_rate_all else 0.0:.1f} Hz"
        )
    if all_resampled:
        lines.append(f"   重采样样本合计 {sum(all_resampled)}")
    if valid:
        lines.append(
            f"   抖动RMS(px) 中位 {statistics.median(all_jitter):.3f} "
            f"范围 {min(all_jitter):.3f}..{max(all_jitter):.3f}；"
            f"原始单位中位 {statistics.median(all_jitter_raw):.2f}"
        )
        p95_median = 0.0 if not all_jitter_p95 else statistics.median(all_jitter_p95)
        p_rms_median = 0.0 if not all_p_rms else statistics.median(all_p_rms)
        lines.append(
            f"   抖动p95(px) 中位 {p95_median:.3f}；"
            f"压力抖动RMS(原始) 中位 {p_rms_median:.2f} "
            f"(满量程 {p_rms_median / pressure_max * 100.0:.1f}%)"
        )
    if all_line:
        lines.append(f"   线偏离RMS(px) 中位 {statistics.median(all_line):.2f}")
    if all_step:
        lines.append(f"   步长p95(px) 中位 {statistics.median(all_step):.2f}")
    return "\n".join(lines)


def print_motion_table(
    title: str,
    stats_list: list[MotionStats],
    limit: int,
    pressure_max: float,
) -> None:
    print(f"\n## {title}")
    if not stats_list:
        print("无可用段落")
        return
    header = (
        "#  工具 时长s 样本 坐标 压力 重采样 坐标Hz 事件Hz 路径px 净位移 "
        "步长中位/95 抖动RMSpx(x/y/r) 原始r p95 max >1/3/8px 线偏离RMS "
        "压力min..max 压力抖动RMS 标记"
    )
    print(header)
    shown = stats_list if limit <= 0 else stats_list[:limit]
    for index, s in enumerate(shown, 1):
        print(
            f"{index:2d} {s.tools:>4} {s.duration_ms / 1000.0:5.2f} {s.n:5d} "
            f"{s.n_coord:5d} {s.n_pressure:5d} {s.n_resampled:5d} "
            f"{s.rate_hz:5.0f} {s.rate_all_hz:5.0f} "
            f"{s.path_px:6.0f} {s.net_px:6.0f} "
            f"{s.step_med:5.1f}/{s.step_p95:5.1f} "
            f"{s.jitter_rms_x:5.2f}/{s.jitter_rms_y:5.2f}/{s.jitter_rms:5.2f} "
            f"{s.jitter_rms_raw:5.1f} "
            f"{s.jitter_p95:6.2f} {s.jitter_max:6.2f} "
            f"{s.out1}/{s.out3}/{s.out8} {s.line_rms:6.2f} "
            f"{s.p_min:5.0f}..{s.p_max:.0f} {s.p_rms:6.1f} {s.mark}"
        )
    if limit > 0 and len(stats_list) > limit:
        print(f"... 省略 {len(stats_list) - limit} 段")
    print(aggregate_line(stats_list, pressure_max))
    holds = [
        (i, s)
        for i, s in enumerate(stats_list, 1)
        if s.bbox_diag <= 40.0 and s.duration_ms >= 400.0
    ]
    if holds:
        print("静止保持段（坐标包围盒 ≤ 40 px 且时长 ≥ 400 ms）：")
        for index, s in holds:
            print(
                f"  段{index} {s.duration_ms / 1000.0:.2f} 秒 样本{s.n} "
                f"包围盒{s.bbox_diag:.2f}px 坐标std "
                f"x={s.hold_std_x:.3f} y={s.hold_std_y:.3f}px "
                f"抖动RMS={s.jitter_rms:.3f}px 压力{s.p_min:.0f}..{s.p_max:.0f}"
            )


def segment_interval_stats(
    segments: list[list[Point]], real_only: bool
) -> tuple[float, float, float, int] | None:
    diffs: list[int] = []
    nonpositive = 0
    for segment in segments:
        points = [p for p in segment if not p.resampled or not real_only]
        for first, second in zip(points, points[1:], strict=False):
            delta = second.t_us - first.t_us
            if delta > 0:
                diffs.append(delta)
            else:
                nonpositive += 1
    if not diffs:
        return None
    return (
        quantile([float(d) for d in diffs], 0.5) / 1000.0,
        quantile([float(d) for d in diffs], 0.95) / 1000.0,
        max(diffs) / 1000.0,
        nonpositive,
    )


def report_samples(app: AppData, contact: list[list[Point]], hover: list[list[Point]]) -> None:
    contact_points = [p for stroke in contact for p in stroke]
    hover_points = [p for h in hover for p in h]
    contact_coord = [p for stroke in contact for p in coordinate_change_points(stroke)]
    hover_coord = [p for h in hover for p in coordinate_change_points(h)]
    contact_pressure = [p for stroke in contact for p in pressure_change_points(stroke)]
    hover_pressure = [p for h in hover for p in pressure_change_points(h)]
    print("\n## 采样与投递")
    if not app.frames:
        print("CSV 中没有手写笔事件")
        return
    hist = Counter(frame.history_size for frame in app.frames)
    count_current = sum(1 for frame in app.frames for s in frame.samples if s.is_current)
    count_hist = sum(1 for frame in app.frames for s in frame.samples if not s.is_current)
    print(
        f"帧 {len(app.frames)}  接触事件 {len(contact_points)}  "
        f"悬停事件 {len(hover_points)}  当前样本 {count_current}  "
        f"历史样本 {count_hist}"
    )
    print(
        f"接触坐标更新 {len(contact_coord)}  压力更新 {len(contact_pressure)}；"
        f"悬停坐标更新 {len(hover_coord)}  压力更新 {len(hover_pressure)}"
    )
    print(
        f"重采样样本(按 0.125 px 网格判定) 接触 {sum(1 for p in contact_points if p.resampled)} "
        f"悬停 {sum(1 for p in hover_points if p.resampled)}"
    )
    print("每帧历史样本数分布: " + ", ".join(f"{k}:{v}" for k, v in sorted(hist.items())))
    coord_contact_segments = [coordinate_change_points(s) for s in contact]
    coord_hover_segments = [coordinate_change_points(h) for h in hover]
    for label, segments, real_only in (
        ("接触坐标更新", coord_contact_segments, False),
        ("接触全部事件", contact, False),
        ("悬停坐标更新", coord_hover_segments, False),
        ("悬停全部事件", hover, False),
    ):
        stats = segment_interval_stats(segments, real_only)
        if stats is None:
            continue
        med, p95, mx, nonpos = stats
        print(f"{label}间隔 ms 中位 {med:.2f} p95 {p95:.2f} max {mx:.2f} 非正间隔 {nonpos}")
    frame_recv = [frame.recv_us for frame in app.frames]
    if len(frame_recv) >= 2:
        med, p95, mx, nonpos = interval_stats(frame_recv)
        print(f"帧投递间隔 ms 中位 {med:.2f} p95 {p95:.2f} max {mx:.2f} 非正间隔 {nonpos}")
    current = [p for p in contact_points + hover_points if p.is_current and not p.resampled]
    if current:
        latency = [(p.recv_us - p.t_us) / 1000.0 for p in current]
        print(
            f"当前原始样本 recv-t 延迟 ms 中位 {quantile(latency, 0.5):.2f} "
            f"p95 {quantile(latency, 0.95):.2f} "
            f"min {min(latency):.2f} max {max(latency):.2f}"
        )
    hist_points = [p for p in contact_points + hover_points if not p.is_current and not p.resampled]
    if hist_points:
        latency = [(p.recv_us - p.t_us) / 1000.0 for p in hist_points]
        print(
            f"历史原始样本 recv-t 延迟 ms 中位 {quantile(latency, 0.5):.2f} "
            f"p95 {quantile(latency, 0.95):.2f}"
        )
    resampled_current = sum(
        1 for p in contact_points + hover_points if p.is_current and p.resampled
    )
    total_current = len(current) + resampled_current
    print(f"当前样本中网格判定重采样 {resampled_current}/{total_current}")


def print_marks(app: AppData, first_t_us: int) -> None:
    if not app.marks:
        return
    print("\n## 阶段标记")
    for number, mono_us, label in app.marks:
        print(f"标记 {number} {label} 相对首事件 {(mono_us - first_t_us) / 1e6:.3f} s")


def report_evreader(ev: EvData, app: AppData | None, pressure_max: float, limit: int) -> None:
    print("\n## evreader 原始驱动流对照")
    print(f"文件 {ev.path}  设备 {ev.device}")
    print(f"量程: {ev.ranges}")
    raw_scale = 8.0
    if app is not None and app.display_w > 0:
        raw_scale = raw_scale_for_ev(ev, app.display_w)
    ev_stats = [motion_stats(stroke, raw_scale, pressure_max) for stroke in ev.strokes]
    ev_hover = [motion_stats(h, raw_scale, pressure_max) for h in ev.hovers]
    contact_n = sum(s.n for s in ev_stats)
    hover_n = sum(s.n for s in ev_hover)
    print(
        f"原始单位/px {raw_scale:.3f}；接触段 {len(ev_stats)} "
        f"悬停段 {len(ev_hover)} 样本 {len(ev.points)}"
        f"（接触 {contact_n} 悬停 {hover_n}）"
    )
    print_motion_table("evreader 接触段", ev_stats, limit, pressure_max)
    print_motion_table("evreader 悬停段", ev_hover, limit, pressure_max)


def main() -> int:
    parser = argparse.ArgumentParser(description="分析手写笔测试 CSV")
    parser.add_argument("csv", type=Path, help="pen-test 应用写出的 pen-*.csv")
    parser.add_argument("--evreader", type=Path, default=None, help="同时采集的 evreader CSV")
    parser.add_argument("--raw-scale", type=float, default=8.0, help="每像素对应的驱动原始单位")
    parser.add_argument("--pressure-max", type=float, default=4095.0, help="驱动压力满量程")
    parser.add_argument(
        "--max-strokes", type=int, default=40, help="每类最多打印的段数，0 表示全部"
    )
    args = parser.parse_args()

    app = parse_app(args.csv)
    pressure_max = args.pressure_max
    raw_scale = args.raw_scale
    ev = parse_evreader(args.evreader, app.display_w or 2560) if args.evreader else None
    if ev is not None:
        if "ABS_PRESSURE" in ev.ranges:
            low, high = ev.ranges["ABS_PRESSURE"]
            if high > low:
                pressure_max = float(high - low)
        if app.display_w > 0:
            raw_scale = raw_scale_for_ev(ev, app.display_w)
        print(f"由 evreader 量程换算: 原始单位/px={raw_scale:.3f}, 压力满量程={pressure_max:.0f}")

    contact = segment_contact(app.frames)
    hover = segment_hover(app.frames)
    stats_contact = []
    for stroke in contact:
        stats_contact.append(
            motion_stats(
                stroke,
                raw_scale,
                pressure_max,
                label_for_time(app.marks, stroke[0].recv_us),
            )
        )
    stats_hover = [motion_stats(h, raw_scale, pressure_max) for h in hover]

    print(f"应用 CSV: {args.csv}")
    print(f"开始时间: {app.started}  时钟: {app.clock}")
    print(f"屏幕: {app.display_w}x{app.display_h} density {app.density}  构建: {app.build}")
    print("设备:")
    for device in app.devices:
        print(f"  {device}")

    report_samples(app, contact, hover)

    # evreader 的量程来自驱动；应用压力按比例换算到同一满量程
    print_motion_table("应用接触笔画", stats_contact, args.max_strokes, pressure_max)
    print_motion_table("应用悬停轨迹", stats_hover, args.max_strokes, pressure_max)

    first_t = min(
        [p.t_us for stroke in contact for p in stroke] + [p.t_us for h in hover for p in h],
        default=0,
    )
    print_marks(app, first_t)

    if ev is not None:
        report_evreader(ev, app, pressure_max, args.max_strokes)

    print("\n## 判读提示")
    print("- 抖动RMS 取 7 点局部多项式残差，按实际时间戳拟合，衡量高频坐标抖动；")
    print("  应用流中的重采样样本按 0.125 px 网格剔除，指标基于原始样本。")
    print("- 线偏离RMS 衡量整段相对最佳直线的偏离，手绘曲线会显著大于直线。")
    print(f"- 原始单位/px 在本板为 {raw_scale:g}，0.5 px 相当于 {raw_scale * 0.5:g} 个驱动单位；")
    print("- 应用抖动与 evreader 抖动接近时，噪声在输入层之前；应用明显更大时，")
    print("  检查 InputReader 映射、事件合并与投递路径。")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
