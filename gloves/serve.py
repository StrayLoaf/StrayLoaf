# SPDX-License-Identifier: GPL-3.0-or-later
"""serve 段：把 loaf 写进设备。

serve 段按通道分节，每次只执行其中一节：写 super 经 EDL，启动 FIT 经 fastboot。步骤类型
有 ``flash``、``erase``、``set_active``、``reboot``、``boot`` 与 ``sync``；``erase`` 在 EDL 上
用于清空分区，例如复位前抹掉 ``misc`` 里的 BCB。``sync`` 只用于多套系统共用的 ESP：读回
设备上的分区，按本配方的条目补齐文件，只回写变更段。
"""

from __future__ import annotations

import copy
from collections.abc import Sequence
from dataclasses import dataclass, replace
from pathlib import Path

import yaml

from . import channel, superpart, uboot
from . import esp as esp_mod
from . import recipe as recipe_mod
from .errors import RecipeError, UsageError
from .layout import Layout
from .loaf import Loaf
from .recipe import Recipe, parse_size
from .ui import Ui

CHANNELS = ("fastboot", "edl")
STEP_ACTIONS = {
    "fastboot": ("flash", "erase", "set_active", "reboot", "boot"),
    "edl": ("flash", "erase", "sync", "reboot"),
}
REBOOT_TARGETS = {
    "fastboot": ("system", "bootloader", "recovery", "fastbootd"),
    "edl": ("system",),
}
SECTION_KEYS = ("loader",)
TOKEN = set("abcdefghijklmnopqrstuvwxyz0123456789_-.")


@dataclass(frozen=True)
class Plan:
    channel: str
    steps: tuple[dict, ...]
    loader: Path | None
    tools: tuple[str, ...]


Override = tuple[tuple[str, ...], object]


def parse_overrides(pairs: Sequence[str] | None) -> tuple[Override, ...]:
    """解析 ``--override <路径>=<值>``：路径相对 serve 段，值按 YAML 解析。

    路径按点分段，数字段落在列表上是序号。值接受标量、流式映射与流式列表，因此
    整个步骤可以一次换掉，例如 ``edl.0={flash: super, partition: super}``。
    """
    items: list[Override] = []
    for pair in pairs or []:
        path, sep, raw = pair.partition("=")
        parts = tuple(part.strip() for part in path.strip().split("."))
        if not sep or not path.strip() or not all(parts):
            raise UsageError(f"--override 需要 <路径>=<值> 形式，路径相对 serve 段，收到 {pair!r}")
        try:
            value = yaml.safe_load(raw)
        except yaml.YAMLError as exc:
            raise UsageError(f"--override {path.strip()} 的值不是合法 YAML: {exc}") from exc
        if value is None:
            raise UsageError(f"--override {path.strip()} 的值为空")
        items.append((parts, value))
    return tuple(items)


def overridden(recipe: Recipe, overrides: tuple[Override, ...]) -> Recipe:
    """按覆写项换一份 serve 段，返回新配方；配方文件本身不改动。

    只允许改写已有的键，列表上序号等于现有长度时追加一项。这样拼错的路径当场暴露，
    不会悄悄多出一节来。
    """
    if not overrides:
        return recipe
    data = copy.deepcopy(recipe.data)
    serve_data = data.get("serve")
    if not isinstance(serve_data, dict):
        raise RecipeError(f"配方 {recipe.name} 没有 serve 段，无法覆写")
    for parts, value in overrides:
        _assign(serve_data, parts, value)
    return replace(recipe, data=data)


def _assign(node, parts: tuple[str, ...], value: object) -> None:
    """顺着路径定位落点并写入值；中途任一段缺失即终止。"""
    for depth, key in enumerate(parts[:-1]):
        where = "serve." + ".".join(parts[: depth + 1])
        if isinstance(node, list):
            index = _index(where, key)
            if index >= len(node):
                raise RecipeError(f"覆写路径 {where} 越界: 该列表共 {len(node)} 项")
            node = node[index]
        elif isinstance(node, dict):
            if key not in node:
                raise RecipeError(f"覆写路径 {where} 不存在")
            node = node[key]
        else:
            raise RecipeError(f"覆写路径 {where} 落在标量上，无法继续")

    last = parts[-1]
    where = "serve." + ".".join(parts)
    if isinstance(node, list):
        index = _index(where, last)
        if index > len(node):
            raise RecipeError(f"覆写路径 {where} 越界: 该列表共 {len(node)} 项，只能追加末位")
        if index == len(node):
            node.append(value)
        else:
            node[index] = value
    elif isinstance(node, dict):
        if last not in node:
            raise RecipeError(f"覆写路径 {where} 不存在")
        node[last] = value
    else:
        raise RecipeError(f"覆写路径 {where} 落在标量上，无法写入")


def _index(where: str, key: str) -> int:
    try:
        number = int(key)
    except ValueError as exc:
        raise RecipeError(f"覆写路径 {where} 需要列表序号，收到 {key!r}") from exc
    if number < 0:
        raise RecipeError(f"覆写路径 {where} 的序号须为非负整数: {key!r}")
    return number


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


def build(
    layout: Layout,
    recipe: Recipe,
    loaf: Loaf,
    name: str,
    *,
    init_esp: bool = False,
    replace_files: bool = False,
) -> Plan:
    """校验通道声明并展开成可执行的计划，payload 与文件在这里一次确定。

    ``init_esp`` 与 ``replace_files`` 是本次调用的开关，只作用于 ``sync`` 步骤：前者抹掉
    整块 ESP 重建成 FAT32，后者让 keep 条目覆盖设备上已有的文件。
    """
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
        if step["action"] == "sync":
            step["init"] = init_esp
            step["replace"] = replace_files
        partial = partial or bool(step.get("logical"))
        normalized.append(step)

    loader = None
    if name == "edl":
        loader = _loader(layout, recipe, declared)

    tools = ["fastboot"] if name == "fastboot" else ["edl"]
    if partial:
        tools.append("lpdump")
    syncing = any(step["action"] == "sync" for step in normalized)
    if syncing:
        tools += ["mcopy", "mmd", "mdir"]
    elif init_esp or replace_files:
        raise RecipeError(
            f"配方 {recipe.name} 的 serve.{name} 没有 sync 步骤，--init-esp 与 --replace 用不上"
        )
    if any(step.get("env_part") for step in normalized):
        tools.append("mkenvimage")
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
        "sync": set(),
        "set_active": set(),
        "reboot": set(),
        "boot": {
            "addr",
            "staging",
            "staging_size",
            "env_part",
            "env_size",
            "cmdline",
            "bootconfig",
            "block_size",
            "chunk_blocks",
        },
    }[action]


def _payload(
    layout: Layout, recipe: Recipe, where: str, payloads: dict[str, Path], declared: str
) -> Path:
    """flash 与 boot 的来源：先核对 loaf 里的切片名，再按配方目录与 pantry 解析固件件。

    原厂 ``ramdisk`` 分区的镜像由 ABL 执行 AVB 校验，写回时保持原样，这类厂商固件按约定
    留在 pantry，不随搬运进 loaf。解析顺序与材料的 ``files`` 一致，切片名仍然优先，因此
    同名时以本次烤出的产物为准。
    """
    if declared in payloads:
        return payloads[declared]
    try:
        return recipe_mod.resolve_file(layout, recipe, declared)
    except RecipeError as exc:
        raise RecipeError(
            f"{where} 引用的切片不在 loaf 里: {declared}"
            f"（切片现有 {'、'.join(sorted(payloads))}；"
            f"固件件按配方目录与 pantry/{recipe.device}/ 解析）"
        ) from exc


def _sync(
    layout: Layout,
    recipe: Recipe,
    channel_name: str,
    where: str,
    raw: dict,
    payloads: dict[str, Path],
) -> dict:
    """ESP 的差异写：分区名取自表，条目逐条解析成本次可用的来源文件。"""
    table = esp_mod.load_table(layout, recipe)
    declared = str(raw["sync"])
    if declared != table.partition:
        raise RecipeError(
            f"{where} 的 sync 指向 {declared!r}，而 {table.path.name} 声明的分区是 "
            f"{table.partition!r}"
        )
    items = esp_mod.shared_entries(layout, recipe, table)
    files: list[superpart.SyncFile] = []
    for source_recipe, entry in items:
        source = _esp_source(layout, recipe, source_recipe, where, entry, payloads)
        files.append(superpart.SyncFile(to=entry.to, source=source, mode=entry.mode))
    return {
        "action": "sync",
        "partition": table.partition,
        "volume": table.volume,
        "capacity": table.capacity,
        "table": table.path,
        "files": tuple(files),
    }


def _esp_source(
    layout: Layout,
    current: Recipe,
    source_recipe: Recipe,
    where: str,
    entry: esp_mod.Entry,
    payloads: dict[str, Path],
) -> Path:
    """条目来源：本次 loaf 的切片、pantry 里的对象，或来源配方目录内的文件。"""
    name = entry.slice
    if name is not None:
        if source_recipe.name != current.name:
            raise RecipeError(
                f"{where} 的共享条目 {entry.to} 来自 {source_recipe.name} 的切片 {name}，"
                f"当前 loaf 只含 {current.name} 的切片；改由该配方下发或把条目换成静态文件"
            )
        if name not in payloads:
            raise RecipeError(
                f"{where} 的条目 {entry.to} 引用的切片 {name} 不在 loaf 里；"
                f"现有切片 {'、'.join(sorted(payloads))}"
            )
        return payloads[name]
    if entry.source.startswith("pantry:"):
        path = layout.pantry_dir(source_recipe.device) / entry.source[len("pantry:") :]
    else:
        path = recipe_mod.resolve_file(layout, source_recipe, entry.source)
    if not path.is_file():
        raise RecipeError(f"{where} 的条目 {entry.to} 的来源是目录或缺失: {path}")
    return path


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
    payload = _payload(layout, recipe, where, payloads, str(raw["flash"]))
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
    fit = _payload(layout, recipe, where, payloads, str(raw["boot"]))
    addr = uboot.parse_addr(raw["addr"], f"{where} 的 addr") if "addr" in raw else None
    if addr is None:
        raise RecipeError(f"{where} 的 boot 需要 addr（FIT 的读入点）")
    staging = _check_partition(where, str(raw["staging"]))
    if ":" in staging:
        raise RecipeError(f"{where} 的 staging 须为物理分区名: {staging!r}")
    staging_size = parse_size(str(raw["staging_size"])) if "staging_size" in raw else None
    env_part = str(raw["env_part"]) if "env_part" in raw else None
    if env_part is not None:
        if ":" in env_part:
            raise RecipeError(f"{where} 的 env_part 须为物理分区名: {env_part!r}")
        if "env_size" not in raw:
            raise RecipeError(f"{where} 的 env_part 需要一并给出 env_size（环境分区大小）")
    env_size = _env_size(where, raw["env_size"]) if "env_size" in raw else None
    if env_size is not None and env_part is None:
        raise RecipeError(f"{where} 的 env_size 需要一并给出 env_part（环境分区名）")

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
        "env_part": env_part,
        "env_size": env_size,
        "cmdline": uboot.merge_cmdline(files),
        "block_size": block_size,
        "chunk_blocks": chunk_blocks,
    }


def _env_size(where: str, value) -> int:
    """环境分区的大小。配方里写作 ``0x1f000`` 与 U-Boot 的 env_load_size 对得上；
    写成 ``124K`` 这类尺寸也接受，两者一致时板上的 CRC 校验才能通过。"""
    text = str(value).strip()
    if text[:2].lower() == "0x":
        try:
            return int(text, 16)
        except ValueError as exc:
            raise RecipeError(f"{where} 的 env_size 无法解析: {value!r}") from exc
    return parse_size(text)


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
    "sync": _sync,
    "set_active": _set_active,
    "reboot": _reboot,
    "boot": _boot,
}


def _as_list(value) -> list[str]:
    if value is None:
        return []
    if isinstance(value, list):
        return [str(item) for item in value]
    return [str(value)]


def _loader(layout: Layout, recipe: Recipe, declared: dict) -> Path:
    """programmer 的落点：按设备目录、材料目录、仓库根的顺序用第一个存在的。

    缺件时不在这里终止，``--dry-run`` 要能给出计划，文件是否存在由执行前的通道核对报告。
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
            if step.get("logical") == "metadata":
                size = superpart.METADATA_BYTES
            lines.append(f"flash  {step['slice']:12} → {target:16} {size} 字节")
        elif action == "erase":
            lines.append(f"erase  {step['partition']}")
        elif action == "sync":
            total = sum(item.source.stat().st_size for item in step["files"])
            marks = []
            if step.get("init"):
                marks.append("整片重建")
            if step.get("replace"):
                marks.append("覆盖 keep")
            suffix = f"，{'，'.join(marks)}" if marks else ""
            lines.append(
                f"sync   {step['partition']:12} → 设备上的 FAT32 卷，{len(step['files'])} 项 "
                f"{total} 字节，卷标 {step['volume']}{suffix}"
            )
        elif action == "set_active":
            lines.append(f"active 槽位 {step['slot']}")
        elif action == "reboot":
            lines.append(f"reboot {step['target']}")
        elif action == "boot":
            size = step["payload"].stat().st_size
            saved = f"，并写 {step['env_part']} 环境镜像" if step["env_part"] else ""
            lines.append(
                f"boot   {step['slice']:12} → 0x{step['addr']:x}，经 {step['staging']} 中转，"
                f"{size} 字节{saved}"
            )
    return lines


def execute(layout: Layout, recipe: Recipe, plan: Plan, ui: Ui, serial: str | None = None) -> None:
    """按计划执行：先核对通道上的设备，再逐步下发。"""
    if plan.channel == "fastboot":
        _execute_fastboot(layout, plan, ui, serial)
    else:
        _execute_edl(layout, plan, ui)


def _execute_fastboot(layout: Layout, plan: Plan, ui: Ui, serial: str | None) -> None:
    fastboot = channel.Fastboot(ui, serial=serial)
    target = fastboot.require()
    ui.task(f"fastboot 设备 {target or '未编号（U-Boot 不提供 serialno）'}")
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
                env_part=step["env_part"],
                env_size=step["env_size"],
                workdir=layout.tmp,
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
        if action == "flash" and step.get("logical") == "metadata":
            ui.task(f"写入 super 元数据: {step['slice']}")
            superpart.write_super_metadata(edl, step["payload"], ui, tmp=layout.tmp)
        elif action == "flash" and step.get("logical"):
            ui.task(f"写入 super 的 {step['logical']}: {step['slice']}")
            superpart.write_super_partition(
                edl, step["logical"], step["payload"], ui, tmp=layout.tmp
            )
        elif action == "flash":
            ui.task(f"写入分区 {step['partition']}: {step['slice']}")
            superpart.write_partition(edl, step["partition"], step["payload"], ui, tmp=layout.tmp)
        elif action == "sync":
            ui.task(f"同步 {step['partition']} 的 {len(step['files'])} 项")
            superpart.sync_partition(
                edl,
                step["partition"],
                step["files"],
                ui,
                volume=step["volume"],
                capacity=step["capacity"],
                tmp=layout.tmp,
                init=step["init"],
                replace=step["replace"],
            )
        elif action == "erase":
            ui.task(f"抹除分区 {step['partition']}")
            edl.erase(step["partition"])
        elif action == "reboot":
            ui.task("EDL 复位")
            edl.reset()
