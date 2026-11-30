# SPDX-License-Identifier: GPL-3.0-or-later
"""serve：按通道展开下发计划、静态校验与下发前的成色核对。"""

from __future__ import annotations

from pathlib import Path

import pytest
from support import make_loaf, make_recipe

from gloves import channel, uboot
from gloves import serve as serve_mod
from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.loaf import find_loaf
from gloves.recipe import load_recipe

RECIPE = "dby-w09/aosp16"
LOADER = "Huawei865870_devprg.elf"

EDL_BODY = f"""
serve:
  loader: {LOADER}
  edl:
    - {{flash: vendor, partition: "super:vendor"}}
    - {{reboot: system}}
"""

FASTBOOT_BODY = """
serve:
  fastboot:
    - {boot: fit, addr: "0xa6000000", staging: staging, staging_size: "255M",
       cmdline: cmdline, bootconfig: [bootconfig, bootconfig-debug]}
"""

BOOTCONFIG = """# 注释不进命令行
androidboot.hardware=qcom
"""

BOOTCONFIG_DEBUG = """androidboot.verifiedbootstate=orange
"""

CMDLINE = """# 内核命令行
console=dbyfb panic=0
"""


def setup(root: Path, body: str, payloads: dict[str, bytes] | None = None) -> Path:
    make_recipe(root, RECIPE, body)
    recipe_dir = root / "recipe/dby-w09/aosp16"
    (recipe_dir / "cmdline").write_text(CMDLINE, encoding="utf-8")
    (recipe_dir / "bootconfig").write_text(BOOTCONFIG, encoding="utf-8")
    (recipe_dir / "bootconfig-debug").write_text(BOOTCONFIG_DEBUG, encoding="utf-8")
    loader = root / "pantry/dby-w09" / LOADER
    loader.parent.mkdir(parents=True, exist_ok=True)
    loader.write_bytes(b"programmer")
    return make_loaf(root, RECIPE, payloads or {"fit": b"fit-data", "vendor": b"\0" * 8192})


def plan_for(root: Path, channel: str | None = None) -> serve_mod.Plan:
    layout = Layout.discover(str(root))
    loaf = find_loaf(layout, "dby-w09-aosp16")
    recipe = load_recipe(layout, RECIPE)
    name = serve_mod.select(recipe, channel)
    return serve_mod.build(layout, recipe, loaf, name)


def serve(root: Path, *extra: str) -> int:
    return main(["-r", str(root), "--color", "never", "serve", "dby-w09-aosp16", *extra])


def test_edl_通道展开成局部写与复位(tmp_path: Path) -> None:
    setup(tmp_path, EDL_BODY)
    plan = plan_for(tmp_path)
    assert plan.channel == "edl"
    assert plan.tools == ("edl", "lpdump")
    assert plan.loader == tmp_path / "pantry/dby-w09" / LOADER
    flash, reboot = plan.steps
    assert flash["action"] == "flash"
    assert flash["partition"] == "super"
    assert flash["logical"] == "vendor"
    assert flash["payload"].name == "payload.vendor"
    assert reboot == {"action": "reboot", "target": "system"}


def test_整分区写入不需要_lpdump(tmp_path: Path) -> None:
    setup(tmp_path, EDL_BODY.replace('"super:vendor"', "super"))
    plan = plan_for(tmp_path)
    assert plan.tools == ("edl",)


def test_多通道时要求指定_channel(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY + FASTBOOT_BODY.replace("serve:\n", ""))
    assert serve(tmp_path) == 1
    err = capsys.readouterr().err
    assert "多个通道" in err and "fastboot" in err and "edl" in err


def test_通道名拼错时列出已有的(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--channel", "sdcard") == 1
    assert "没有声明通道 sdcard" in capsys.readouterr().err


def test_fastboot_启动计划合并命令行(tmp_path: Path) -> None:
    setup(tmp_path, FASTBOOT_BODY)
    plan = plan_for(tmp_path, "fastboot")
    assert plan.tools == ("fastboot",)
    step = plan.steps[0]
    assert step["action"] == "boot"
    assert step["addr"] == 0xA6000000
    assert step["staging"] == "staging"
    assert step["staging_size"] == 255 << 20
    # 两个 bootconfig 与 cmdline 合成一条，注释行被去掉
    assert "console=dbyfb" in step["cmdline"]
    assert "androidboot.verifiedbootstate=orange" in step["cmdline"]
    assert "#" not in step["cmdline"]


def test_局部写只在_edl_通道可用(tmp_path: Path, capsys) -> None:
    body = FASTBOOT_BODY.replace(
        "{boot: fit,", '{flash: vendor, partition: "super:vendor"}\n    - {boot: fit,'
    )
    setup(tmp_path, body)
    assert serve(tmp_path, "--channel", "fastboot") == 1
    assert "只在 edl 通道可用" in capsys.readouterr().err


def test_步骤字段拼错时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY.replace("partition:", "partiton:"))
    assert serve(tmp_path) == 1
    assert "未知字段" in capsys.readouterr().err


def test_切片不在_loaf_里时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY.replace("flash: vendor", "flash: vendor_dlkm"))
    assert serve(tmp_path) == 1
    assert "不在 loaf 里" in capsys.readouterr().err


def test_缺少_loader_时下发终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    (tmp_path / "pantry/dby-w09" / LOADER).unlink()
    # 计划能打出来，执行前才拦
    assert serve(tmp_path, "--dry-run") == 0
    capsys.readouterr()
    assert serve(tmp_path) == 1
    assert "Firehose programmer 缺失" in capsys.readouterr().err


def test_没有_serve_段时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, "")
    assert serve(tmp_path) == 1
    assert "没有 serve 段" in capsys.readouterr().err


def test_dry_run_打印计划(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--dry-run") == 0
    out = capsys.readouterr().out
    assert "flash  vendor" in out
    assert "super:vendor" in out
    assert "reboot system" in out


def test_payload_被篡改时拒绝下发(tmp_path: Path, capsys) -> None:
    loaf_dir = setup(tmp_path, FASTBOOT_BODY)
    (loaf_dir / "fit" / "payload.fit").write_bytes(b"tampered")
    assert serve(tmp_path, "--channel", "fastboot") == 1
    err = capsys.readouterr().err
    assert "未触碰设备" in err


def test_启动步骤按_32_mib_分段(tmp_path: Path) -> None:
    fit = tmp_path / "fit.bin"
    fit.write_bytes(b"")
    spec = uboot.BootSpec(
        fit=fit,
        cmdline="console=dbyfb",
        addr=0xA6000000,
        staging="staging",
        staging_size=None,
        chunk_blocks=4,
    )
    # 10 个块、每段 4 块 → 4 + 4 + 2
    with fit.open("r+b") as handle:
        handle.truncate(10 * uboot.BLOCK_SIZE)
    assert spec.chunks() == [(0, 4), (4, 4), (8, 2)]


def test_地址写法解析() -> None:
    assert uboot.parse_addr("0xa6000000") == 0xA6000000
    assert uboot.parse_addr("4096") == 4096
    with pytest.raises(RecipeError):
        uboot.parse_addr("0xZZ")


def test_命令行合并去掉注释与空行(tmp_path: Path) -> None:
    first = tmp_path / "a"
    second = tmp_path / "b"
    first.write_text("# 注释\nconsole=dbyfb\n\n", encoding="utf-8")
    second.write_text("androidboot.hardware=qcom\n", encoding="utf-8")
    assert uboot.merge_cmdline([first, second]) == "console=dbyfb androidboot.hardware=qcom"


def test_传输超时按体积放宽() -> None:
    """16 GiB 的 super 不能撞上 60 秒的单条命令上限。"""
    assert channel.transfer_timeout(4 << 20) >= channel.DEFAULT_TIMEOUT
    assert channel.transfer_timeout(16 << 30) > 600
