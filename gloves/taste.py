# SPDX-License-Identifier: GPL-3.0-or-later
"""taste 段：按配方检查项在设备上执行验收。

检查项声明在配方里，通道为 adb 或 USB 网口上的 ssh。命令非零退出或超时记为失败，退出码
按有无失败给出。
"""

from __future__ import annotations

import time
from dataclasses import dataclass

from . import channel
from .errors import GlovesError, RecipeError
from .recipe import Recipe
from .ui import Ui

TRANSPORTS = ("adb", "ssh-usb-ecm")
DEFAULT_TIMEOUT = 30
EXPECTATIONS = ("expect", "expect_contains", "expect_nonempty")
CHECK_KEYS = {"name", "run", "timeout", *EXPECTATIONS}
# 失败提示里保留的输出尾部行数
TAIL_LINES = 6


@dataclass(frozen=True)
class Plan:
    transport: str
    checks: tuple[dict, ...]
    tools: tuple[str, ...]


def section(recipe: Recipe) -> dict:
    taste = recipe.data.get("taste")
    if not isinstance(taste, dict):
        raise RecipeError(f"配方 {recipe.name} 没有 taste 段，无法在设备上验证")
    return taste


def build(recipe: Recipe, selected: list[str] | None = None) -> Plan:
    declared = section(recipe)
    transport = str(declared.get("transport", ""))
    if transport not in TRANSPORTS:
        raise RecipeError(
            f"配方 {recipe.name} 的 taste.transport 未知: {transport!r}，"
            f"可选 {'、'.join(TRANSPORTS)}"
        )
    checks = declared.get("checks")
    if not isinstance(checks, list) or not checks:
        raise RecipeError(f"配方 {recipe.name} 的 taste.checks 须为非空列表")

    normalized: list[dict] = []
    seen: set[str] = set()
    for index, raw in enumerate(checks):
        check = _check(index, raw)
        if check["name"] in seen:
            raise RecipeError(f"taste.checks 里的 name 重复: {check['name']}")
        seen.add(check["name"])
        normalized.append(check)

    if selected:
        missing = set(selected) - seen
        if missing:
            raise RecipeError(
                f"配方 {recipe.name} 没有检查项 {'、'.join(sorted(missing))}，"
                f"现有 {'、'.join(sorted(seen))}"
            )
        normalized = [check for check in normalized if check["name"] in set(selected)]

    tools = ("adb",) if transport == "adb" else ("ssh",)
    return Plan(transport=transport, checks=tuple(normalized), tools=tools)


def _check(index: int, raw: dict) -> dict:
    where = f"taste.checks[{index}]"
    if not isinstance(raw, dict):
        raise RecipeError(f"{where} 须为映射")
    name = raw.get("name")
    if not isinstance(name, str) or not name:
        raise RecipeError(f"{where} 缺少 name")
    run = raw.get("run")
    if not isinstance(run, str) or not run.strip():
        raise RecipeError(f"{where} 的 run 须为非空命令")
    unknown = set(raw) - CHECK_KEYS
    if unknown:
        raise RecipeError(f"{where} 含未知字段: {'、'.join(sorted(unknown))}")
    declared = [key for key in EXPECTATIONS if key in raw]
    if len(declared) != 1:
        raise RecipeError(f"{where} 须恰好声明一项期望（{'、'.join(EXPECTATIONS)}）")
    if declared[0] == "expect_nonempty" and raw["expect_nonempty"] is not True:
        raise RecipeError(f"{where} 的 expect_nonempty 只接受 true")
    timeout = raw.get("timeout", DEFAULT_TIMEOUT)
    if isinstance(timeout, bool) or not isinstance(timeout, int) or timeout <= 0:
        raise RecipeError(f"{where} 的 timeout 须为正整数: {timeout!r}")
    return {**raw, "name": name, "run": run, "timeout": timeout}


def evaluate(check: dict, output: str) -> str | None:
    text = output.strip()
    if "expect" in check:
        expected = str(check["expect"]).strip()
        return None if text == expected else f"输出与期望不符: {text!r}，期望 {expected!r}"
    if "expect_contains" in check:
        needle = str(check["expect_contains"])
        return None if needle in output else f"输出中不含 {needle!r}"
    if text:
        return None
    return "输出为空"


def _tail(output: str) -> str:
    lines = [line for line in output.splitlines() if line.strip()]
    return " / ".join(line.strip() for line in lines[-TAIL_LINES:])


def connect(
    recipe: Recipe, plan: Plan, ui: Ui, serial: str | None = None
) -> channel.Adb | channel.Ssh:
    declared = section(recipe)
    if plan.transport == "adb":
        transport = channel.Adb(ui, serial=serial)
        chosen = transport.require()
        ui.task(f"adb 设备 {chosen}")
        return transport
    transport = channel.Ssh(
        ui,
        host=str(declared.get("host", "10.0.0.2")),
        user=str(declared.get("user", "root")),
    )
    transport.require()
    ui.task(f"ssh {transport.user}@{transport.host}")
    return transport


def execute(plan: Plan, transport: channel.Adb | channel.Ssh, ui: Ui) -> int:
    failed = 0
    for check in plan.checks:
        name = check["name"]
        started = time.monotonic()
        ui.task(f"{name}: {check['run']}")
        try:
            output = transport.run(check["run"], timeout=check["timeout"])
        except GlovesError as exc:
            failed += 1
            ui.error(f"{name}: {exc}")
            continue
        problem = evaluate(check, output)
        elapsed = time.monotonic() - started
        if problem is not None:
            failed += 1
            ui.error(f"{name}: {problem}（{elapsed:.1f} 秒）")
            detail = _tail(output)
            if detail:
                ui.info(f"输出 {detail}")
            continue
        ui.info(f"通过（{elapsed:.1f} 秒）")
    return failed
