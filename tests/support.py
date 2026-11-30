# SPDX-License-Identifier: GPL-3.0-or-later
"""测试的外部组件探测：集成用例调用宿主机上真实的 mkfs、mkimage、unshare 等命令。

缺组件时跳过用例并说明缺了什么，环境缺失与代码失败因此不会混在一起。
"""

from __future__ import annotations

import json
import shutil
from pathlib import Path

import pytest

from gloves import sandbox
from gloves.digest import sha256_bytes
from gloves.loaf import compute_loaf_id


def missing(*names: str) -> list[str]:
    return [name for name in names if shutil.which(name) is None]


def require(*names: str) -> None:
    lacking = missing(*names)
    if lacking:
        pytest.skip("缺少 " + "、".join(lacking))


def skip_without(*names: str) -> pytest.MarkDecorator:
    lacking = missing(*names)
    return pytest.mark.skipif(bool(lacking), reason="缺少 " + "、".join(lacking))


def sandbox_ready() -> tuple[bool, str]:
    """无特权沙箱是否可用：工具齐全且当前用户有 subuid/subgid 区间。"""
    lacking = missing(*sandbox.REQUIRED_TOOLS)
    if lacking:
        return False, "缺少 " + "、".join(lacking)
    try:
        sandbox.mapping()
    except Exception as exc:  # noqa: BLE001 - 缺少 subuid 时把原因带进跳过理由
        return False, str(exc)
    return True, ""


def require_sandbox() -> None:
    ready, reason = sandbox_ready()
    if not ready:
        pytest.skip(reason)


def make_loaf(root: Path, recipe: str, payloads: dict[str, bytes]) -> Path:
    """按交付包布局铺一份 loaf，供 serve 与 taste 用例复用。"""
    (root / "recipe").mkdir(exist_ok=True)
    device, _, system = recipe.partition("/")
    digests = {name: sha256_bytes(data) for name, data in payloads.items()}
    loaf_id = compute_loaf_id(digests)
    loaf_dir = root / "out" / "loaf" / f"{recipe.replace('/', '-')}-{loaf_id}"
    loaf_dir.mkdir(parents=True)

    for name, data in payloads.items():
        slice_dir = loaf_dir / name
        slice_dir.mkdir()
        payload = slice_dir / f"payload.{name}"
        payload.write_bytes(data)
        slice_crumb = {
            "schema": 1,
            "loaf_id": loaf_id,
            "recipe": recipe,
            "device": device,
            "system": system,
            "slice": name,
            "format": name,
            "payload": {"path": payload.name, "bytes": len(data), "sha256": digests[name]},
            "built_at": "2026-11-30 12:00 +08:00",
        }
        (slice_dir / "crumb.json").write_text(json.dumps(slice_crumb), encoding="utf-8")

    top = {
        "schema": 1,
        "loaf_id": loaf_id,
        "recipe": recipe,
        "device": device,
        "system": system,
        "built_at": "2026-11-30 12:00 +08:00",
        "payloads": [
            {"slice": name, "sha256": digests[name], "bytes": len(data)}
            for name, data in payloads.items()
        ],
    }
    (loaf_dir / "crumb.json").write_text(json.dumps(top), encoding="utf-8")
    return loaf_dir


def make_recipe(root: Path, recipe: str, body: str) -> Path:
    """最小配方，``body`` 追加在末尾。"""
    device, _, system = recipe.partition("/")
    path = root / "recipe" / device / system / "recipe.yaml"
    path.parent.mkdir(parents=True, exist_ok=True)
    head = f"""schema: 1
device: {device}
system: {system}
hardware:
  kernel_flavor: gki
  libc: bionic
  partitions:
    super: 16G
inputs:
  ingredient:
    kernel: {{version: android17-6.18, source: prebuilt}}
"""
    path.write_text(head + body, encoding="utf-8")
    return path
