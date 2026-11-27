# SPDX-License-Identifier: GPL-3.0-or-later
"""serve 段：把 loaf 写进设备。

serve 段按通道分节，每次只执行其中一节：写 super 经 EDL，启动 FIT 经 fastboot。步骤类型
有 ``flash``、``erase``、``set_active``、``reboot`` 与 ``boot``。
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

from . import channel, superpart, uboot
from . import recipe as recipe_mod
from .errors import RecipeError
from .layout import Layout
from .loaf import Loaf
from .recipe import Recipe, parse_size
from .ui import Ui

# 通道允许的步骤：EDL 只认写与复位，fastboot 全认
CHANNELS = ("fastboot", "edl")
STEP_ACTIONS = {
    "fastboot": ("flash", "erase", "set_active", "reboot", "boot"),
    "edl": ("flash", "reboot"),
}
REBOOT_TARGETS = {
    "fastboot": ("system", "bootloader", "recovery", "fastbootd"),
    "edl": ("system",),
}
# 分节之外的键：programmer 路径属于整份 serve 段
SECTION_KEYS = ("loader",)
TOKEN = set("abcdefghijklmnopqrstuvwxyz0123456789_-.")


@dataclass(frozen=True)
class Plan:
    channel: str
    steps: tuple[dict, ...]
    loader: Path | None
    tools: tuple[str, ...]


def section(recipe: Recipe) -> dict:
    serve = recipe.data.get("serve")
    if not isinstance(serve, dict):
        raise RecipeError(f"配方 {recipe.name} 没有 serve 段，无法下发到设备")
    return serve


def channels(recipe: Recipe) -> list[str]:
    """serve 段声明的通道，顺序固定，便于提示里稳定列出。"""
    declared = section(recipe)
    return [name for name in CHANNELS if name in declared]


def select(recipe: Recipe, wanted: str | None) -> str:
    available = channels(recipe)
    if not available:
        raise RecipeError(
            f"配方 {recipe.name} 的 serve 段没有声明任何通道（{'、'.join(CHANNELS)}）"
        )
    if wanted is not None:
        if wanted not in available:
            raise RecipeError(
                f"配方 {recipe.name} 没有声明通道 {wanted}，现有: {'、'.join(available)}"
            )
        return wanted
    if len(available) > 1:
        raise RecipeError(
            f"配方 {recipe.name} 声明了多个通道（{'、'.join(available)}），用 --channel 选一个"
        )
    return available[0]


def build(layout: Layout, recipe: Recipe, loaf: Loaf, name: str) -> Plan:
    """校验通道声明并展开成可执行的计划，payload 与文件在这里一次确定。"""
    declared = section(recipe)
    unknown = set(declared) - set(SECTION_KEYS) - set(CHANNELS)
    if unknown:
        raise RecipeError(f"serve 段含未知键: {'、'.join(sorted(unknown))}")
    steps = declared.get(name)
    if not isinstance(steps, list) or not steps:
        raise RecipeError(f"serve.{name} 须为非空步骤列表")

    payloads = {entry.name: entry.payload for entry in loaf.slices}
    normalized: list[dict] = []
    partial = False
    for index, raw in enumerate(steps):
        step = _step(layout, recipe, name, index, raw, payloads)
        partial = partial or bool(step.get("logical"))
        normalized.append(step)

    loader = None
    if name == "edl":
        loader = _loader(layout, recipe, declared)

    tools = ["fastboot"] if name == "fastboot" else ["edl"]
    if partial:
        tools.append("lpdump")
    return Plan(channel=name, steps=tuple(normalized), loader=loader, tools=tuple(tools))


def _step(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    index: int,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    where = f"serve.{channel_name}[{index}]"
    if not isinstance(raw, dict):
        raise RecipeError(f"{where} 须为映射")
    allowed = STEP_ACTIONS[channel_name]
    actions = [key for key in raw if key in allowed]
    if len(actions) != 1:
        raise RecipeError(
            f"{where} 须恰好声明一项动作（{'、'.join(allowed)}），收到: "
            f"{'、'.join(sorted(str(key) for key in raw))}"
        )
    action = actions[0]
    extra = set(raw) - {action} - _extra_keys(action)
    if extra:
        raise RecipeError(f"{where} 含未知字段: {'、'.join(sorted(extra))}")
    if channel_name == "edl" and action == "flash" and "disable_verification" in raw:
        raise RecipeError(f"{where} 的 disable_verification 只适用于 fastboot 通道")
    builder = _BUILDERS[action]
    return builder(layout, recipe, channel_name, where, raw, payloads)


def _extra_keys(action: str) -> set[str]:
    return {
        "flash": {"partition", "disable_verification"},
        "erase": set(),
        "set_active": set(),
        "reboot": set(),
        "boot": {
            "addr",
            "staging",
            "staging_size",
            "cmdline",
            "bootconfig",
            "block_size",
            "chunk_blocks",
        },
    }[action]


def _payload(where: str, payloads: dict[str, Path], declared: str) -> Path:
    if declared not in payloads:
        raise RecipeError(
            f"{where} 引用的切片不在 loaf 里: {declared}（现有 {'、'.join(sorted(payloads))}）"
        )
    return payloads[declared]


def _check_partition(where: str, value: str) -> str:
    parts = value.split(":")
    if len(parts) > 2 or not all(part and set(part) <= TOKEN for part in parts):
        raise RecipeError(f"{where} 的 partition 须为分区名或 super:<逻辑分区>: {value!r}")
    return value


def _flash(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    payload = _payload(where, payloads, str(raw["flash"]))
    partition = _check_partition(where, str(raw["partition"]))
    if channel_name == "fastboot" and ":" in partition:
        raise RecipeError(f"{where} 的 super:<逻辑分区> 只在 edl 通道可用")
    step = {
        "action": "flash",
        "slice": str(raw["flash"]),
        "payload": payload,
        "partition": partition,
    }
    if ":" in partition:
        step["partition"], _, step["logical"] = partition.partition(":")
    disabled = raw.get("disable_verification", False)
    if not isinstance(disabled, bool):
        raise RecipeError(f"{where} 的 disable_verification 须为布尔值")
    step["disable_verification"] = disabled
    return step


def _erase(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    target = _check_partition(where, str(raw["erase"]))
    if ":" in target:
        raise RecipeError(f"{where} 的 erase 只能指向物理分区: {target!r}")
    return {"action": "erase", "partition": target}


def _set_active(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    slot = str(raw["set_active"])
    if slot not in ("a", "b"):
        raise RecipeError(f"{where} 的 set_active 只接受 a 或 b: {slot!r}")
    return {"action": "set_active", "slot": slot}


def _reboot(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    target = str(raw["reboot"])
    if target not in REBOOT_TARGETS[channel_name]:
        raise RecipeError(
            f"{where} 的 reboot 只接受 {'、'.join(REBOOT_TARGETS[channel_name])}: {target!r}"
        )
    return {"action": "reboot", "target": target}


def _boot(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    fit = _payload(where, payloads, str(raw["boot"]))
    addr = uboot.parse_addr(raw["addr"], f"{where} 的 addr") if "addr" in raw else None
    if addr is None:
        raise RecipeError(f"{where} 的 boot 需要 addr（FIT 的读入点）")
    staging = _check_partition(where, str(raw["staging"]))
    if ":" in staging:
        raise RecipeError(f"{where} 的 staging 须为物理分区名: {staging!r}")
    staging_size = parse_size(str(raw["staging_size"])) if "staging_size" in raw else None

    files = [recipe_mod.resolve_file(layout, recipe, item) for item in _as_list(raw.get("cmdline"))]
    files += [
        recipe_mod.resolve_file(layout, recipe, item) for item in _as_list(raw.get("bootconfig"))
    ]
    if not files:
        raise RecipeError(f"{where} 的 boot 需要 cmdline 或 bootconfig，否则内核没有命令行")

    block_size = _positive_int(raw.get("block_size", uboot.BLOCK_SIZE), f"{where} 的 block_size")
    chunk_blocks = _positive_int(
        raw.get("chunk_blocks", uboot.CHUNK_BLOCKS), f"{where} 的 chunk_blocks"
    )
    return {
        "action": "boot",
        "slice": str(raw["boot"]),
        "payload": fit,
        "addr": addr,
        "staging": staging,
        "staging_size": staging_size,
        "cmdline": uboot.merge_cmdline(files),
        "block_size": block_size,
        "chunk_blocks": chunk_blocks,
    }


def _positive_int(value, what: str) -> int:
    try:
        number = int(value)
    except (TypeError, ValueError) as exc:
        raise RecipeError(f"{what} 须为整数: {value!r}") from exc
    if number <= 0:
        raise RecipeError(f"{what} 须为正整数: {value!r}")
    return number


_BUILDERS = {
    "flash": _flash,
    "erase": _erase,
    "set_active": _set_active,
    "reboot": _reboot,
    "boot": _boot,
}
# 每个 builder 的签名统一为 (layout, recipe, channel, where, 原始步骤, 切片表)，
# 各自只用到其中需要的几项：签名一致才能共用 _BUILDERS 这一张表。


def _as_list(value) -> list[str]:
    if value is None:
        return []
    if isinstance(value, list):
        return [str(item) for item in value]
    return [str(value)]


def _loader(layout: Layout, recipe: Recipe, declared: dict) -> Path:
    """programmer 的落点：按设备目录、材料目录、仓库根的顺序用第一个存在的。

    缺件时不在这里终止，``--dry-run`` 要能打出计划，文件是否存在由执行前的通道核对报告。
    """
    relative = str(declared.get("loader") or "")
    if not relative:
        raise RecipeError(f"配方 {recipe.name} 的 serve.edl 需要 loader（Firehose programmer）")
    candidates = [layout.pantry_dir(recipe.device) / relative]
    images = (recipe.inputs.get("material") or {}).get("images")
    if images:
        candidates.append(layout.root / str(images) / relative)
    candidates.append(layout.root / relative)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return candidates[0]


def describe(plan: Plan) -> list[str]:
    """计划行：人读一遍就能判断这次要动哪些分区、写多大。"""
    lines: list[str] = []
    for step in plan.steps:
        action = step["action"]
        if action == "flash":
            target = step["partition"]
            if step.get("logical"):
                target = f"super:{step['logical']}"
            size = step["payload"].stat().st_size
            lines.append(f"flash  {step['slice']:12} → {target:16} {size} 字节")
        elif action == "erase":
            lines.append(f"erase  {step['partition']}")
        elif action == "set_active":
            lines.append(f"active 槽位 {step['slot']}")
        elif action == "reboot":
            lines.append(f"reboot {step['target']}")
        elif action == "boot":
            size = step["payload"].stat().st_size
            lines.append(
                f"boot   {step['slice']:12} → 0x{step['addr']:x}，经 {step['staging']} 中转，"
                f"{size} 字节"
            )
    return lines


def execute(layout: Layout, recipe: Recipe, plan: Plan, ui: Ui) -> None:
    """按计划执行：先核对通道上的设备，再逐步下发。"""
    if plan.channel == "fastboot":
        _execute_fastboot(layout, plan, ui)
    else:
        _execute_edl(layout, plan, ui)


def _execute_fastboot(layout: Layout, plan: Plan, ui: Ui) -> None:
    fastboot = channel.Fastboot(ui)
    ui.task(f"fastboot 设备 {fastboot.require()}")
    for step in plan.steps:
        action = step["action"]
        if action == "flash":
            ui.task(f"烧写 {step['partition']}: {step['slice']}")
            fastboot.flash(
                step["partition"],
                step["payload"],
                disable_verification=step["disable_verification"],
            )
        elif action == "erase":
            ui.task(f"擦除 {step['partition']}")
            fastboot.erase(step["partition"])
        elif action == "set_active":
            ui.task(f"切换活动槽位 {step['slot']}")
            fastboot.set_active(step["slot"])
        elif action == "reboot":
            ui.task(f"复位到 {step['target']}")
            fastboot.reboot(step["target"])
        elif action == "boot":
            spec = uboot.BootSpec(
                fit=step["payload"],
                cmdline=step["cmdline"],
                addr=step["addr"],
                staging=step["staging"],
                staging_size=step["staging_size"],
                block_size=step["block_size"],
                chunk_blocks=step["chunk_blocks"],
            )
            ui.task(f"经 U-Boot 启动 {step['slice']}")
            uboot.boot(fastboot, spec, ui)


def _execute_edl(layout: Layout, plan: Plan, ui: Ui) -> None:
    if plan.loader is None:
        raise RecipeError("EDL 通道缺少 Firehose programmer")
    edl = channel.Edl(ui, plan.loader)
    edl.require()
    for step in plan.steps:
        action = step["action"]
        if action == "flash" and step.get("logical"):
            ui.task(f"写入 super 的 {step['logical']}: {step['slice']}")
            superpart.write_super_partition(
                edl, step["logical"], step["payload"], ui, tmp=layout.tmp
            )
        elif action == "flash":
            ui.task(f"写入分区 {step['partition']}: {step['slice']}")
            superpart.write_partition(edl, step["partition"], step["payload"], ui, tmp=layout.tmp)
        elif action == "reboot":
            ui.task("EDL 复位")
            edl.reset()
