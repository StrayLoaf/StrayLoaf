# SPDX-License-Identifier: GPL-3.0-or-later
"""SimpleInit 运行时配置的结构化合并。

配置正文由花括号块与键值赋值组成。合并以设备文件为底，保留设备侧的取值、
注释与新增块，仅追加仓库文件中设备缺少的键路径；仓库文件缺失的键由顶层点分路径写入。
"""

from __future__ import annotations

from dataclasses import dataclass

from .errors import GlovesError


@dataclass(frozen=True)
class MergeResult:
    """合并结果与本次追加的键路径。"""

    text: str
    added: tuple[str, ...]


def merge(
    device_text: str,
    source_text: str,
    *,
    device_label: str,
    source_label: str,
) -> MergeResult:
    """保留设备侧已有键值，追加仓库文件中设备缺少的键。"""
    device = _parse(device_text, device_label)
    source = _parse(source_text, source_label)
    additions: list[tuple[str, str]] = []
    for path, value in source.items():
        if path in device:
            continue
        conflict = _prefix_conflict(device, path)
        if conflict is not None:
            raise GlovesError(
                f"{device_label} 的 {conflict} 与 {source_label} 的 {path} 存在标量与块冲突；"
                "用 --replace 以仓库文件覆盖"
            )
        additions.append((path, value))
    if not additions:
        return MergeResult(text=device_text, added=())
    newline = "\r\n" if "\r\n" in device_text else "\n"
    base = device_text
    if base and not base.endswith("\n"):
        base += newline
    appended = newline.join(f"{path} = {value}" for path, value in additions) + newline
    return MergeResult(text=base + appended, added=tuple(path for path, _ in additions))


def _prefix_conflict(existing: dict[str, str], path: str) -> str | None:
    for other in existing:
        if path.startswith(f"{other}.") or other.startswith(f"{path}."):
            return other
    return None


def _parse(text: str, label: str) -> dict[str, str]:
    """把嵌套块与点分键统一成完整键路径到原始取值的映射。"""
    assignments: dict[str, str] = {}
    stack: list[str] = []
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("//"):
            continue
        if line.startswith("!"):
            continue
        if line.endswith("{"):
            key = line[:-1].strip()
            if not key or "=" in key or "}" in key:
                raise GlovesError(f"{label}:{number}: 配置块头无法解析: {line}")
            stack.append(key)
            continue
        if line == "}":
            if not stack:
                raise GlovesError(f"{label}:{number}: 多余的配置块结束符")
            stack.pop()
            continue
        if "=" not in line:
            raise GlovesError(f"{label}:{number}: 配置行无法解析: {line}")
        key, value = line.split("=", 1)
        key = key.strip()
        value = value.strip()
        if not key or not value:
            raise GlovesError(f"{label}:{number}: 键或取值缺失: {line}")
        path = ".".join((*stack, key))
        assignments[path] = value
    if stack:
        raise GlovesError(f"{label}: 配置块未闭合: {'.'.join(stack)}")
    return assignments
