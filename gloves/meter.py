# SPDX-License-Identifier: GPL-3.0-or-later
"""阶段度量：CPU 时间、进程树读写字节、内存峰值、排队等待与目录树的实占增量。

统计方式与取舍：

- CPU 时间读取 ``getrusage`` 的自身与全部已回收子进程，make、clang、mkfs 一类外部命令
  全算在内，这一项精确。
- 读写字节与按进程的 CPU 时间按固定间隔采样本进程的进程树，用来把用量分摊到具体的工具，
  也用来画出时间曲线。``/proc/<pid>/io`` 的计数器随进程退出消失，存活期短于采样间隔的
  进程因此漏记，数字偏小；看趋势合用，用作容量预算则过于乐观。单条外部命令的结算另经
  ``os.wait4`` 的 rusage，那一路是准确的。
- 排队等待读取本进程所在 cgroup 的 ``*.pressure``：``some`` 是至少有一个任务在等的累计
  时间，``full`` 是所有任务都在等的累计时间。IO 与内存的瓶颈最直接的证据就在这里。
- 不按 cgroup 统计 CPU 与 IO 用量：普通用户会话的 ``cgroup.controllers`` 里通常没有
  ``io``（实测本机的 scope 只有 ``cpu memory pids``），``systemd-run -p IOAccounting=yes``
  这条通路无法使用。
- ``read_bytes`` 与 ``write_bytes`` 是块层计数，经 iSCSI 或 NFS 挂载的原料树不会计入本地
  块层，这类路径只体现在 ``rchar`` 与 ``wchar``。
- 度量只用于观察：读不到的计数按 0 计，采样过程中的系统异常就地略过，构建照常进行。

采集常开。汇总数字写进阶段 crumb 的 ``metrics``；明细写到阶段目录的 ``profile/``，含
``samples.ndjson``（每行一次采样）、``processes.json``（按进程名归并的用量）与
``commands.ndjson``（每行一条外部命令的结算）。终端上的汇总表由 ``report`` 输出，只在
``-v`` 下出现。
"""

from __future__ import annotations

import json
import os
import resource
import threading
import time
from collections.abc import Iterator, Sequence
from contextlib import contextmanager
from contextvars import ContextVar
from dataclasses import dataclass
from pathlib import Path

import psutil

from .progress import human_duration, human_size
from .ui import Ui

# 采样间隔：百级进程一次遍历约数毫秒，半秒一次的代价可以忽略
SAMPLE_INTERVAL = 0.5
# 明细文件的落点与名字，相对阶段目录
PROFILE_DIR = "profile"
SAMPLES_NAME = "samples.ndjson"
PROCESSES_NAME = "processes.json"
COMMANDS_NAME = "commands.ndjson"
PROFILE_SCHEMA = 1
# 汇总表里每个阶段列出的进程名数
TOP_PROCESSES = 3
# 计入读写的计数器：psutil 的属性名与 crumb 里的字段名
# （read_chars 对应 /proc/<pid>/io 的 rchar，即逻辑字节；read_bytes 是块层字节）
IO_FIELDS = (
    ("read_chars", "rchar"),
    ("write_chars", "wchar"),
    ("read_bytes", "read_bytes"),
    ("write_bytes", "write_bytes"),
)
# 每个进程的读数：CPU 时间（秒）与四个 IO 计数器（字节）
COUNTERS = ("cpu", *(field for _, field in IO_FIELDS))
# 压力的三种来源，与 /proc/pressure 下的文件名一致
PRESSURE_KINDS = ("cpu", "io", "memory")


def _counters(proc: psutil.Process) -> dict[str, float]:
    """一个进程这一次的读数，调用前提是处于 ``proc.oneshot()`` 之内，借此省去重复读取 /proc。"""
    times = proc.cpu_times()
    io = proc.io_counters()
    return {
        "cpu": times.user + times.system,
        "rchar": float(io.read_chars),
        "wchar": float(io.write_chars),
        "read_bytes": float(io.read_bytes),
        "write_bytes": float(io.write_bytes),
    }


class _Proc:
    """一个进程实例的读数：首次见到的值、上一次采样的读数与常驻内存峰值。

    键为 ``(pid, create_time)``：pid 会被复用，只按 pid 归并会把两个进程的计数器加在
    一起，存活时间短的编译器进程尤其容易重合。计数器在进程内只增不减，阶段内的总量因此
    是末值与首次值之差，两次采样之差则是这一段的增量。
    """

    __slots__ = ("name", "first", "last", "rss_peak")

    def __init__(self, name: str, counters: dict[str, float], rss: int) -> None:
        self.name = name
        self.first = counters
        self.last = dict(counters)
        self.rss_peak = rss

    def advance(self, counters: dict[str, float]) -> dict[str, float]:
        """按这一次的读数更新，返回各计数器相对上一次采样的增量。"""
        step: dict[str, float] = {}
        for field, value in counters.items():
            step[field] = max(value - self.last[field], 0.0)
            self.last[field] = value
        return step

    def total(self, field: str) -> float:
        return max(self.last[field] - self.first[field], 0.0)


class Pressure:
    """排队等待的累计读数。

    本进程所在 cgroup 的 ``*.pressure`` 只覆盖这一个 scope，同一台机器上其他任务的读数
    不会计入，比系统级的 ``/proc/pressure`` 精确。内核没有 ``CONFIG_PSI`` 时两者都缺，
    读数为空。
    """

    def __init__(self) -> None:
        self.paths = _pressure_paths()

    def totals(self) -> dict[str, int]:
        """各来源的 ``some`` 与 ``full`` 累计微秒，形如 ``{"io_some": 123}``。"""
        totals: dict[str, int] = {}
        for kind, path in self.paths.items():
            try:
                text = path.read_text(encoding="utf-8")
            except OSError:
                continue
            for line in text.splitlines():
                name, _, rest = line.partition(" ")
                if name not in ("some", "full"):
                    continue
                for token in rest.split():
                    key, _, value = token.partition("=")
                    if key == "total":
                        totals[f"{kind}_{name}"] = int(value)
        return totals


def _pressure_paths() -> dict[str, Path]:
    """各压力的文件：先找本进程所在的 cgroup，缺该文件时退回系统级。"""
    paths: dict[str, Path] = {}
    try:
        line = Path("/proc/self/cgroup").read_text(encoding="utf-8").strip()
    except OSError:
        line = ""
    scope = line.partition("::")[2] if "::" in line else ""
    base = Path("/sys/fs/cgroup") / scope.lstrip("/") if scope else None
    for kind in PRESSURE_KINDS:
        scoped = base / f"{kind}.pressure" if base is not None else None
        if scoped is not None and scoped.is_file():
            paths[kind] = scoped
        elif (Path("/proc/pressure") / kind).is_file():
            paths[kind] = Path("/proc/pressure") / kind
    return paths


@dataclass(frozen=True)
class Command:
    """一条外部命令的结算，由 ``gloves/command.py`` 在命令收尾时交给度量器。"""

    label: str
    argv: tuple[str, ...]
    cwd: str
    # time.monotonic() 的开工时刻；相对阶段开工的偏移在写 profile 时换算
    started: float
    elapsed_s: float
    code: int
    cpu_s: float
    rss_peak_bytes: int


# 当前阶段的度量器。外部命令落在 oven 各模块的深处，逐层传递度量器会把同一参数带进沿途
# 所有签名；用 ContextVar 登记，与 threading.local 相比在跨线程派生时也不会混入别的阶段。
_CURRENT: ContextVar[Meter | None] = ContextVar("gloves.meter", default=None)


@contextmanager
def watching(gauge: Meter) -> Iterator[None]:
    """把这个度量器登记为当前阶段的采集者：其间结算的外部命令都记在它名下。"""
    token = _CURRENT.set(gauge)
    try:
        yield
    finally:
        _CURRENT.reset(token)


def record(item: Command) -> None:
    """记下一条外部命令的结算；没有阶段在采集时直接略过。"""
    gauge = _CURRENT.get()
    if gauge is not None:
        gauge.commands.append(item)


class Meter:
    """一个阶段的度量器，覆盖本进程与它派生出的全部子进程。

    构造即开工，``stop`` 收尾，两者之间的进程树活动都算在这个阶段上。``stop`` 幂等：
    复用路径没有 ``finish``，收尾由 ``stage_run`` 补一次，重复调用返回同一份结果。
    """

    def __init__(self, watched: Sequence[Path] = ()) -> None:
        self.watched = [path for path in watched]
        self.commands: list[Command] = []
        self._started = time.monotonic()
        self._self_before = _cpu_seconds(resource.getrusage(resource.RUSAGE_SELF))
        self._children_before = _cpu_seconds(resource.getrusage(resource.RUSAGE_CHILDREN))
        self._allocated_before = allocated_bytes(self.watched)
        # 每个进程实例记首次读数与上一次采样读数，进程退出后记录留存无害
        self._procs: dict[tuple[int, float], _Proc] = {}
        self._samples: list[dict] = []
        self._pressure = Pressure()
        self._pressure_before = self._pressure.totals()
        self._pressure_last = dict(self._pressure_before)
        self._rss_peak = 0
        self._halt = threading.Event()
        self._result: dict | None = None
        self._sample()
        # 守护线程：阶段异常终止时进程可能直接退出，采样线程不阻塞退出
        self._thread = threading.Thread(target=self._loop, name="gloves-meter", daemon=True)
        self._thread.start()

    def _loop(self) -> None:
        while not self._halt.wait(SAMPLE_INTERVAL):
            self._sample()

    def _sample(self) -> None:
        try:
            root = psutil.Process()
            tree = [root, *root.children(recursive=True)]
        except psutil.Error:
            return
        step = dict.fromkeys(COUNTERS, 0.0)
        resident = 0
        active = 0
        for proc in tree:
            try:
                with proc.oneshot():
                    name = proc.name()
                    identity = (proc.pid, proc.create_time())
                    counters = _counters(proc)
                    rss = proc.memory_info().rss
            except psutil.Error:
                # 采样期间退出的进程读不到计数，跳过
                continue
            active += 1
            entry = self._procs.get(identity)
            if entry is None:
                # 首次见到的进程以当前读数作为初始值，短命进程因此不进时序与归并
                self._procs[identity] = _Proc(name, counters, rss)
            else:
                for field, value in entry.advance(counters).items():
                    step[field] += value
                entry.rss_peak = max(entry.rss_peak, rss)
            resident += rss
        self._rss_peak = max(self._rss_peak, resident)
        self._samples.append(self._line(step, active, resident))

    def _line(self, step: dict[str, float], procs: int, resident: int) -> dict:
        """一行采样：时刻、进程数、常驻内存合计、相对上次采样的增量与等待增量。"""
        totals = self._pressure.totals()
        waits = {
            f"wait_{kind}": round(max(value - self._pressure_last.get(kind, 0), 0) / 1e6, 3)
            for kind, value in totals.items()
        }
        self._pressure_last = totals
        return {
            "t": round(time.monotonic() - self._started, 2),
            "procs": procs,
            "rss": resident,
            "cpu": round(step["cpu"], 3),
            "rchar": int(step["rchar"]),
            "wchar": int(step["wchar"]),
            "read_bytes": int(step["read_bytes"]),
            "write_bytes": int(step["write_bytes"]),
            **waits,
        }

    def stop(self) -> dict:
        """收尾并返回度量；重复调用返回同一份结果。"""
        if self._result is not None:
            return self._result
        self._halt.set()
        self._thread.join(timeout=SAMPLE_INTERVAL * 4)
        # 最后一段增量只有这次采样看得到
        self._sample()
        pressure = self._pressure.totals()
        self._result = {
            "cpu_self_s": round(
                max(
                    _cpu_seconds(resource.getrusage(resource.RUSAGE_SELF)) - self._self_before, 0.0
                ),
                2,
            ),
            "cpu_children_s": round(
                max(
                    _cpu_seconds(resource.getrusage(resource.RUSAGE_CHILDREN))
                    - self._children_before,
                    0.0,
                ),
                2,
            ),
            # 按进程采样得到的 CPU 时间：存活期短于采样间隔的进程漏记，比上面两项偏小
            "cpu_sampled_s": round(sum(entry.total("cpu") for entry in self._procs.values()), 2),
            "rss_peak_bytes": self._rss_peak,
            "out_bytes": allocated_bytes(self.watched) - self._allocated_before,
            **{
                field: int(sum(entry.total(field) for entry in self._procs.values()))
                for field in COUNTERS
                if field != "cpu"
            },
            "pressure": {
                f"{key}_s": round(max(value - self._pressure_before.get(key, 0), 0) / 1e6, 2)
                for key, value in pressure.items()
            },
            "samples": len(self._samples),
            "top": self.summaries()[:TOP_PROCESSES],
        }
        return self._result

    def summaries(self) -> list[dict]:
        """按进程名归并的用量，按 CPU 时间降序。

        同一名字的多个实例合并：``clang`` 一轮编译几千次，逐次列出难以阅读。内存记各实例
        峰值的最大者，各次编译的峰值不同时出现，求和会夸大。
        """
        rows: dict[str, dict] = {}
        for entry in self._procs.values():
            row = rows.setdefault(
                entry.name,
                {
                    "name": entry.name,
                    "instances": 0,
                    "cpu_s": 0.0,
                    "rchar": 0,
                    "wchar": 0,
                    "read_bytes": 0,
                    "write_bytes": 0,
                    "rss_peak_bytes": 0,
                },
            )
            row["instances"] += 1
            row["cpu_s"] += entry.total("cpu")
            for field in ("rchar", "wchar", "read_bytes", "write_bytes"):
                row[field] += int(entry.total(field))
            row["rss_peak_bytes"] = max(row["rss_peak_bytes"], entry.rss_peak)
        result = sorted(rows.values(), key=lambda row: (row["cpu_s"], row["wchar"]), reverse=True)
        for row in result:
            row["cpu_s"] = round(row["cpu_s"], 2)
        return result

    def write_profile(self, directory: Path, *, stage: str) -> dict:
        """把明细写进 ``<阶段目录>/profile/``，返回 crumb 里的引用。

        调用方先收尾度量再调这里：``out_bytes`` 统计的是阶段目录的实占增量，明细写在自己
        统计的目录里，写完再统计会把它自己算成产物。复用路径不调这里，上一轮的明细因此留着。
        采样行与命令清单在阶段内留在内存里，收尾时一次性写出：一轮几小时的阶段在内存里
        留到十 MB 量级，换来文件与 crumb 同时落盘。
        """
        profile = directory / PROFILE_DIR
        profile.mkdir(parents=True, exist_ok=True)
        (profile / SAMPLES_NAME).write_text(
            "".join(json.dumps(line, ensure_ascii=False) + "\n" for line in self._samples),
            encoding="utf-8",
        )
        (profile / COMMANDS_NAME).write_text(
            "".join(
                json.dumps(self._command_line(item), ensure_ascii=False) + "\n"
                for item in self.commands
            ),
            encoding="utf-8",
        )
        summary = {
            "schema": PROFILE_SCHEMA,
            "stage": stage,
            "interval_s": SAMPLE_INTERVAL,
            "elapsed_s": round(time.monotonic() - self._started, 1),
            "samples": len(self._samples),
            "commands": len(self.commands),
            "processes": self.summaries(),
        }
        (profile / PROCESSES_NAME).write_text(
            json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
        return {
            "dir": PROFILE_DIR,
            "samples": f"{PROFILE_DIR}/{SAMPLES_NAME}",
            "processes": f"{PROFILE_DIR}/{PROCESSES_NAME}",
            "commands": f"{PROFILE_DIR}/{COMMANDS_NAME}",
        }

    def _command_line(self, item: Command) -> dict:
        return {
            "at": round(max(item.started - self._started, 0.0), 2),
            "elapsed_s": round(item.elapsed_s, 3),
            "cpu_s": round(item.cpu_s, 3),
            "rss_peak_bytes": item.rss_peak_bytes,
            "code": item.code,
            "label": item.label,
            "cwd": item.cwd,
            "argv": list(item.argv),
        }


def allocated_bytes(paths: Sequence[Path]) -> int:
    """若干目录树的实占字节合计，``st_blocks`` 以 512 字节为单位，稀疏文件的空洞不计入。

    读不到的条目按 0 计：prepare 的基础归档里有属主无读权限的目录，度量让位于构建。
    """
    total = 0
    for root in paths:
        total += _tree_allocated(root)
    return total


def _tree_allocated(root: Path) -> int:
    total = 0
    pending = [root]
    while pending:
        current = pending.pop()
        try:
            with os.scandir(current) as entries:
                for entry in entries:
                    try:
                        if entry.is_dir(follow_symlinks=False):
                            pending.append(Path(entry.path))
                            continue
                        total += entry.stat(follow_symlinks=False).st_blocks * 512
                    except OSError:
                        continue
        except OSError:
            continue
    return total


def _cpu_seconds(usage: resource.struct_rusage) -> float:
    return usage.ru_utime + usage.ru_stime


def report(ui: Ui, stages: Sequence[dict]) -> list[dict]:
    """打印阶段度量汇总表，返回表行便于用例断言。

    ``stages`` 每项含 ``stage``、``reused``、``elapsed_s`` 与 crumb 里的 ``metrics``。
    复用阶段沿用上一轮的 crumb，本轮没有度量可言，表里只标复用。
    """
    if not stages:
        return []
    width = max(len(str(item.get("stage", ""))) for item in stages)
    rows: list[dict] = []
    lines = ["阶段度量"]
    # 复用阶段不计入合计：它的数字属于上一轮
    busy = [item for item in stages if not item.get("reused") and item.get("metrics")]
    for item in stages:
        stage = str(item.get("stage", ""))
        if item.get("reused"):
            rows.append({"stage": stage, "text": f"  {stage.ljust(width)}  复用"})
            continue
        metrics = item.get("metrics") or {}
        if not metrics:
            # 早于度量字段写进 crumb 的那几轮烘烤没有这项记录
            rows.append({"stage": stage, "text": f"  {stage.ljust(width)}  无度量"})
            continue
        wall = float(item.get("elapsed_s") or 0.0)
        cpu = float(metrics.get("cpu_self_s") or 0.0) + float(metrics.get("cpu_children_s") or 0.0)
        text = "  ".join(
            (
                f"  {stage.ljust(width)}",
                human_duration(wall).rjust(7),
                f"CPU {_cores(cpu, wall)}",
                f"内存 {human_size(metrics.get('rss_peak_bytes') or 0)}",
                f"读 {human_size(metrics.get('rchar') or 0)}",
                f"写 {human_size(metrics.get('wchar') or 0)}",
                f"等待 {_wait(metrics)}",
                f"产物 {_signed_size(metrics.get('out_bytes') or 0)}",
            )
        )
        rows.append({"stage": stage, "text": text})
        top = metrics.get("top") or []
        if top:
            names = "、".join(
                f"{entry.get('name')} {_cpu_time(float(entry.get('cpu_s') or 0.0))}"
                for entry in top
            )
            rows.append({"stage": stage, "text": f"  {''.ljust(width)}  CPU 前三 {names}"})
    lines.extend(row["text"] for row in rows)
    total_wall = sum(float(item.get("elapsed_s") or 0.0) for item in busy)
    # 表行在前，合计在后：合计只含本轮执行过的阶段
    if busy:
        total_cpu = sum(
            float(item["metrics"].get("cpu_self_s") or 0.0)
            + float(item["metrics"].get("cpu_children_s") or 0.0)
            for item in busy
        )
        lines.append(f"  合计 {human_duration(total_wall)}，CPU {_cores(total_cpu, total_wall)}")
    else:
        lines.append("  各阶段均复用，本轮没有执行")
    # 明细的位置放在最后：分析瓶颈时先看表，再按路径读取时间曲线与命令清单
    for item in stages:
        profile = item.get("profile") or {}
        if not profile or not item.get("dir"):
            continue
        location = f"{item['dir']}/{profile.get('dir', 'profile')}"
        text = f"  {str(item.get('stage', '')).ljust(width)}  明细 {location}"
        rows.append({"stage": str(item.get("stage", "")), "text": text})
        lines.append(text)
    for line in lines:
        ui.debug(line)
    return rows


def _cores(cpu: float, wall: float) -> str:
    """CPU 时间与挂钟的比值，读数超过 1 说明并行度大于单核。"""
    if wall <= 0:
        return "0.0 核"
    return f"{cpu / wall:.1f} 核"


def _cpu_time(seconds: float) -> str:
    """单个进程的 CPU 时间：不足一分钟写秒数，长任务的时长更便于阅读。"""
    if seconds < 60:
        return f"{seconds:.1f}s"
    return human_duration(seconds)


def _wait(metrics: dict) -> str:
    """IO 与内存的排队等待；内核没有 PSI 时注明缺记录。

    IO 的 ``some`` 与内存的 ``full`` 是两条最要紧的读数：前者说明有任务在等待磁盘，后者
    说明整个进程树都因内存压力而等待；CPU 的 ``some`` 在编译里几乎总是满值，不列入表内。
    """
    pressure = metrics.get("pressure") or {}
    if not pressure:
        return "—"
    parts = []
    if "io_some_s" in pressure:
        parts.append(f"IO {human_duration(float(pressure['io_some_s']))}")
    if pressure.get("memory_full_s"):
        parts.append(f"内存 {human_duration(float(pressure['memory_full_s']))}")
    return "，".join(parts) or "0"


def _signed_size(value: int) -> str:
    """实占增量为负时保留符号：prepare 会清掉上一轮更大的源码树。"""
    if value < 0:
        return "-" + human_size(-value)
    return human_size(value)
