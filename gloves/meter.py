# SPDX-License-Identifier: GPL-3.0-or-later
"""阶段度量：CPU 时间、进程树读写字节、内存峰值与目录树的实占增量。

口径与取舍：

- CPU 时间取 ``getrusage`` 的自身与全部已回收子进程，make、clang、mkfs 一类外部命令
  全算在内，这一项精确。
- 读写字节按固定间隔采样本进程的进程树。``/proc/<pid>/io`` 的计数器随进程退出消失，
  存活期短于采样间隔的进程因此漏记，数字偏小；看趋势合用，当容量预算用则过于乐观。
- 不按 cgroup 统计：普通用户会话的 ``cgroup.controllers`` 里通常没有 ``io``（实测本机
  的 scope 只有 ``cpu memory pids``），``systemd-run -p IOAccounting=yes`` 这条通路走不通。
- ``read_bytes`` 与 ``write_bytes`` 是块层计数，经 iSCSI 或 NFS 挂载的原料树不进本地块层，
  这类路径只体现在 ``rchar`` 与 ``wchar``。
- 度量只用于观察：读不到的计数按 0 计，采样过程中的系统异常就地略过，构建照常进行。

采集常开，数字写进阶段 crumb 的 ``metrics`` 字段；终端上的汇总表由 ``report`` 输出，
只在 ``-v`` 下出现。
"""

from __future__ import annotations

import os
import resource
import threading
import time
from collections.abc import Sequence
from pathlib import Path

import psutil

from .progress import human_duration, human_size
from .ui import Ui

# 采样间隔：百级进程一次遍历约数毫秒，半秒一次的代价可以忽略
SAMPLE_INTERVAL = 0.5
# 计入读写的计数器：psutil 的属性名与 crumb 里的字段名
# （read_chars 对应 /proc/<pid>/io 的 rchar，即逻辑字节；read_bytes 是块层字节）
IO_FIELDS = (
    ("read_chars", "rchar"),
    ("write_chars", "wchar"),
    ("read_bytes", "read_bytes"),
    ("write_bytes", "write_bytes"),
)


class _Counters:
    """单个进程的计数器：首次见到的读数为基线，本阶段的量是峰值与基线之差。

    ``/proc/<pid>/io`` 在进程内只增不减，gloves 自己跨阶段存活，直接取末值会把前面几个
    阶段的字节算到当前阶段上。
    """

    def __init__(self) -> None:
        self.base: dict[str, int] = {}
        self.peak: dict[str, int] = {}

    def observe(self, counters: object) -> None:
        for attribute, _ in IO_FIELDS:
            value = int(getattr(counters, attribute))
            base = self.base.get(attribute)
            peak = self.peak.get(attribute, 0)
            if base is None or value < base:
                # 首次见到，或 pid 被复用：计数器从 0 重新起算，基线与峰值跟着重置
                base = value
                peak = value
            self.base[attribute] = base
            self.peak[attribute] = max(peak, value)

    def total(self, attribute: str) -> int:
        return max(self.peak.get(attribute, 0) - self.base.get(attribute, 0), 0)


class Meter:
    """一个阶段的度量器，覆盖本进程与它派生出的全部子进程。

    构造即开工，``stop`` 收尾，两者之间的进程树活动都算在这个阶段上。``stop`` 幂等：
    复用路径没有 ``finish``，收尾由 ``stage_run`` 补一次，重复调用返回同一份结果。
    """

    def __init__(self, watched: Sequence[Path] = ()) -> None:
        self.watched = [path for path in watched]
        self._started = time.monotonic()
        self._self_before = _cpu_seconds(resource.getrusage(resource.RUSAGE_SELF))
        self._children_before = _cpu_seconds(resource.getrusage(resource.RUSAGE_CHILDREN))
        self._allocated_before = allocated_bytes(self.watched)
        # 每个 pid 记基线与峰值：进程退出后计数不再增长，记录留存无害
        self._per_pid: dict[int, _Counters] = {}
        self._rss_peak = 0
        self._halt = threading.Event()
        self._result: dict | None = None
        self._sample()
        # 守护线程：阶段异常终止时进程可能直接退出，采样线程不拦路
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
        resident = 0
        for proc in tree:
            try:
                counters = proc.io_counters()
                resident += proc.memory_info().rss
            except psutil.Error:
                continue
            entry = self._per_pid.setdefault(proc.pid, _Counters())
            entry.observe(counters)
        self._rss_peak = max(self._rss_peak, resident)

    def stop(self) -> dict:
        """收尾并返回度量；重复调用返回同一份结果。"""
        if self._result is not None:
            return self._result
        self._halt.set()
        self._thread.join(timeout=SAMPLE_INTERVAL * 4)
        # 最后一段增量只有这次采样看得到
        self._sample()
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
            "rss_peak_bytes": self._rss_peak,
            "out_bytes": allocated_bytes(self.watched) - self._allocated_before,
            **{
                key: sum(entry.total(attribute) for entry in self._per_pid.values())
                for attribute, key in IO_FIELDS
            },
        }
        return self._result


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
    # 复用阶段不计入合计：它的数字属于上一轮
    busy = [item for item in stages if not item.get("reused") and item.get("metrics")]
    for item in stages:
        stage = str(item.get("stage", "")).ljust(width)
        if item.get("reused"):
            rows.append({"stage": str(item.get("stage", "")), "text": f"  {stage}  复用"})
            continue
        metrics = item.get("metrics") or {}
        if not metrics:
            # 早于度量字段写进 crumb 的那几轮烘烤没有这项记录
            rows.append({"stage": str(item.get("stage", "")), "text": f"  {stage}  无度量"})
            continue
        wall = float(item.get("elapsed_s") or 0.0)
        cpu = float(metrics.get("cpu_self_s") or 0.0) + float(metrics.get("cpu_children_s") or 0.0)
        text = "  ".join(
            (
                f"  {stage}",
                human_duration(wall).rjust(7),
                f"CPU {_cores(cpu, wall)}",
                f"读 {human_size(metrics.get('rchar') or 0)}",
                f"写 {human_size(metrics.get('wchar') or 0)}",
                f"产物 {_signed_size(metrics.get('out_bytes') or 0)}",
            )
        )
        rows.append({"stage": str(item.get("stage", "")), "text": text})
    total_wall = sum(float(item.get("elapsed_s") or 0.0) for item in busy)
    # 表行在前，合计在后：合计只含本轮执行过的阶段
    lines = ["阶段度量", *(row["text"] for row in rows)]
    if busy:
        total_cpu = sum(
            float(item["metrics"].get("cpu_self_s") or 0.0)
            + float(item["metrics"].get("cpu_children_s") or 0.0)
            for item in busy
        )
        lines.append(f"  合计 {human_duration(total_wall)}，CPU {_cores(total_cpu, total_wall)}")
    else:
        lines.append("  各阶段均复用，本轮没有执行")
    for line in lines:
        ui.debug(line)
    return rows


def _cores(cpu: float, wall: float) -> str:
    """CPU 时间与挂钟的比值，读数超过 1 说明并行度大于单核。"""
    if wall <= 0:
        return "0.0 核"
    return f"{cpu / wall:.1f} 核"


def _signed_size(value: int) -> str:
    """实占增量为负时保留符号：prepare 会清掉上一轮更大的源码树。"""
    if value < 0:
        return "-" + human_size(-value)
    return human_size(value)
