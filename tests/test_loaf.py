# SPDX-License-Identifier: GPL-3.0-or-later
"""loaf 标识、crumb 校验与 CLI 行为。"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gloves.cli import main
from gloves.loaf import compute_loaf_id, load_loaf, sha256_bytes, verify_loaf

RECIPE_NAME = "dby-w09/archlinux"


def build_loaf(root: Path, recipe: str, payloads: dict[str, bytes]) -> Path:
    """按交付包布局写出一份 loaf。"""
    (root / "recipe").mkdir(exist_ok=True)
    device, _, system = recipe.partition("/")
    digests = {name: sha256_bytes(data) for name, data in payloads.items()}
    loaf_id = compute_loaf_id(digests)
    loaf_dir = root / "out" / "loaf" / f"{recipe.replace('/', '-')}-{loaf_id}"
    loaf_dir.mkdir(parents=True)

    for name, data in payloads.items():
        slice_dir = loaf_dir / name
        slice_dir.mkdir()
        (slice_dir / f"payload.{name}").write_bytes(data)
        slice_crumb = {
            "schema": 1,
            "loaf_id": loaf_id,
            "recipe": recipe,
            "device": device,
            "system": system,
            "slice": name,
            "format": name,
            "payload": {"path": f"payload.{name}", "bytes": len(data), "sha256": digests[name]},
            "built_at": "2026-11-23 02:16 +08:00",
        }
        (slice_dir / "crumb.json").write_text(json.dumps(slice_crumb), encoding="utf-8")

    top = {
        "schema": 1,
        "loaf_id": loaf_id,
        "recipe": recipe,
        "device": device,
        "system": system,
        "built_at": "2026-11-23 02:16 +08:00",
        "payloads": [{"slice": name, "sha256": digests[name]} for name in payloads],
    }
    (loaf_dir / "crumb.json").write_text(json.dumps(top), encoding="utf-8")
    return loaf_dir


def test_loaf_id_按名称排序与输入顺序无关() -> None:
    a = compute_loaf_id({"fit": "aa", "rootfs": "bb"})
    b = compute_loaf_id({"rootfs": "bb", "fit": "aa"})
    assert a == b
    assert len(a) == 8


def test_校验通过的_loaf_无问题(tmp_path: Path) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data", "rootfs": b"rootfs-data"})
    loaf = load_loaf(loaf_dir)
    assert loaf.recipe == RECIPE_NAME
    assert loaf.device == "dby-w09"
    assert verify_loaf(loaf) == []


def test_payload_被替换时校验报错(tmp_path: Path) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data"})
    (loaf_dir / "fit" / "payload.fit").write_bytes(b"tampered")
    issues = verify_loaf(load_loaf(loaf_dir))
    assert any("payload 哈希" in issue for issue in issues)


def test_目录被改名时校验报错(tmp_path: Path) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data"})
    renamed = loaf_dir.with_name("dby-w09-archlinux-deadbeef")
    loaf_dir.rename(renamed)
    issues = verify_loaf(load_loaf(renamed))
    assert any("目录名与 crumb" in issue for issue in issues)


def test_list_列出产出的_loaf(tmp_path: Path, capsys) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data"})
    loaf_id = loaf_dir.name.rsplit("-", 1)[-1]
    assert main(["-r", str(tmp_path), "list"]) == 0
    out = capsys.readouterr().out
    assert loaf_id in out
    assert RECIPE_NAME in out
    assert "SIZE" in out
    assert "DISK" in out


def test_稀疏_payload_区分标称与实占(tmp_path: Path) -> None:
    """8 MiB 的空洞不占盘：标称尺寸照实报，实占字节按块分配算。"""
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"rootfs": b"data"})
    payload = loaf_dir / "rootfs" / "payload.rootfs"
    with payload.open("r+b") as handle:
        handle.truncate(8 << 20)

    loaf = load_loaf(loaf_dir)
    assert loaf.size == 8 << 20
    assert 0 < loaf.allocated < loaf.size


def test_verify_命令对篡改返回非零(tmp_path: Path, capsys) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data"})
    (loaf_dir / "fit" / "payload.fit").write_bytes(b"tampered")
    code = main(["-r", str(tmp_path), "--color", "never", "verify", loaf_dir.name])
    assert code == 1
    assert "error:" in capsys.readouterr().err


def write_recipe(root: Path, recipe: str, taste_checks: str) -> None:
    device, _, system = recipe.partition("/")
    recipe_dir = root / "recipe" / device / system
    recipe_dir.mkdir(parents=True)
    (recipe_dir / "recipe.yaml").write_text(
        f"""schema: 1
device: {device}
system: {system}
hardware:
  kernel_flavor: mainline
  libc: glibc
inputs:
  ingredient:
    kernel:
      version: "7.3.4"
      source: git
      ref: v7.3.4
taste:
  transport: ssh-usb-ecm
  checks:
{taste_checks}""",
        encoding="utf-8",
    )


def test_taste_的_dry_run_展开检查项(tmp_path: Path, capsys) -> None:
    loaf_dir = build_loaf(tmp_path, RECIPE_NAME, {"fit": b"kernel-data"})
    write_recipe(
        tmp_path,
        RECIPE_NAME,
        "    - name: boot-complete\n      run: systemctl is-system-running\n"
        "      expect_contains: running\n      timeout: 60\n",
    )
    args = ["-r", str(tmp_path), "--color", "never", "taste", loaf_dir.name, "--dry-run"]
    assert main(args) == 0
    out = capsys.readouterr().out
    assert "boot-complete" in out
    assert "ssh-usb-ecm" in out


def test_缺少配方卡时_fetch_报错退出(tmp_path: Path, capsys) -> None:
    (tmp_path / "recipe").mkdir()
    code = main(["-r", str(tmp_path), "--color", "never", "fetch", RECIPE_NAME])
    assert code == 1
    assert "配方卡缺失" in capsys.readouterr().err


def test_帮助输出包含操作列表(capsys) -> None:
    with pytest.raises(SystemExit) as info:
        main(["--help"])
    assert info.value.code == 0
    out = capsys.readouterr().out
    for operation in ("fetch", "bake", "list", "verify", "taste", "serve"):
        assert operation in out


def test_帮助示例里不再有未接入标记(capsys) -> None:
    """taste 与 serve 已接入，帮助里不再出现未接入的说明。"""
    with pytest.raises(SystemExit):
        main(["--help"])
    out = capsys.readouterr().out
    assert "尚未接入" not in out
    assert "gloves serve" in out and "gloves taste" in out
