# SPDX-License-Identifier: GPL-3.0-or-later
"""serve：按通道展开下发计划、静态校验与下发前的成色核对。"""

from __future__ import annotations

import zlib
from dataclasses import replace
from pathlib import Path
from typing import cast

import pytest
from support import make_loaf, make_recipe

from gloves import channel, uboot
from gloves import serve as serve_mod
from gloves.cli import main
from gloves.errors import RecipeError
from gloves.layout import Layout
from gloves.loaf import find_loaf
from gloves.recipe import load_recipe
from gloves.ui import Ui

RECIPE = "dby-w09/aosp16"
EDK2_RECIPE = "dby-w09/edk2"
EDK2_PAYLOAD = b"EDK2-FD\n" * 64
LOADER = "Huawei865870_devprg.elf"

EDL_BODY = f"""
serve:
  loader: {LOADER}
  edl:
    - {{flash: vendor, partition: "super:vendor"}}
    - {{reboot: system}}
"""

ESP_TABLE = """schema: 1
partition: esp
volume: ESP
capacity: 512M
owners:
  - {prefix: /aosp/, system: aosp16}
  - {prefix: /simpleinit.uefi.cfg, system: edk2}
"""

ESP_RECIPE = """
depends: [dby-w09/edk2]
esp:
  entries:
    - {to: /aosp/boot.img, from: "@slice:android_boot"}
"""

ESP_BODY = f"""
serve:
  loader: {LOADER}
  edl:
    - {{sync: esp}}
    - {{reboot: system}}
"""

FASTBOOT_BODY = """
serve:
  fastboot:
    - {boot: fit, addr: "0xa6000000", staging: staging, staging_size: "255M",
       cmdline: cmdline, bootconfig: [bootconfig, bootconfig-debug]}
"""

EDK2_BODY = """
serve:
  fastboot:
    - {flash: edk2, partition: recovery}
    - {reboot: system}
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


def plan_for(
    root: Path, channel: str | None = None, *overrides: str, recipe: str = RECIPE
) -> serve_mod.Plan:
    layout = Layout.discover(str(root))
    loaf = find_loaf(layout, recipe.replace("/", "-"))
    card = serve_mod.overridden(load_recipe(layout, recipe), serve_mod.parse_overrides(overrides))
    name = serve_mod.select(card, channel)
    return serve_mod.build(layout, card, loaf, name)


def serve(root: Path, *extra: str, recipe: str = RECIPE) -> int:
    selector = recipe.replace("/", "-")
    return main(["-r", str(root), "--color", "never", "serve", selector, *extra])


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


def test_edl_支持抹除分区(tmp_path: Path) -> None:
    body = EDL_BODY.replace("- {reboot: system}", "- {erase: misc}\n    - {reboot: system}")
    setup(tmp_path, body)
    plan = plan_for(tmp_path)
    assert [step["action"] for step in plan.steps] == ["flash", "erase", "reboot"]
    assert plan.steps[1] == {"action": "erase", "partition": "misc"}


def test_抹除只能指向物理分区(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY.replace("{reboot: system}", '{erase: "super:vendor"}'))
    assert serve(tmp_path) == 1
    assert "物理分区" in capsys.readouterr().err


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
    assert "console=dbyfb" in step["cmdline"]
    assert "androidboot.verifiedbootstate=orange" in step["cmdline"]
    assert "#" not in step["cmdline"]
    assert step["env_part"] is None
    assert step["env_size"] is None


def test_fastboot_启动可写环境分区(tmp_path: Path) -> None:
    setup(
        tmp_path,
        FASTBOOT_BODY.replace(
            'staging_size: "255M",',
            'staging_size: "255M", env_part: reserved1, env_size: "0x1f000",',
        ),
    )
    plan = plan_for(tmp_path, "fastboot")
    step = plan.steps[0]
    assert step["env_part"] == "reserved1"
    assert step["env_size"] == 0x1F000
    assert "mkenvimage" in plan.tools


def test_fastboot_环境分区缺大小或分区名时终止(tmp_path: Path, capsys) -> None:
    missing_size = tmp_path / "缺大小"
    setup(
        missing_size,
        FASTBOOT_BODY.replace(
            'staging_size: "255M",', 'staging_size: "255M", env_part: reserved1,'
        ),
    )
    assert serve(missing_size, "--channel", "fastboot", "--dry-run") == 1
    assert "env_size" in capsys.readouterr().err

    missing_part = tmp_path / "缺分区名"
    setup(
        missing_part,
        FASTBOOT_BODY.replace(
            'staging_size: "255M",', 'staging_size: "255M", env_size: "0x1f000",'
        ),
    )
    assert serve(missing_part, "--channel", "fastboot", "--dry-run") == 1
    assert "env_part" in capsys.readouterr().err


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


def test_flash_可以用_pantry_里的固件件(tmp_path: Path) -> None:
    """原厂 ramdisk 分区镜像按约定留在 pantry，flash 直接写它的名字，不经过 loaf。"""
    body = EDL_BODY.replace(
        '- {flash: vendor, partition: "super:vendor"}',
        "- {flash: ramdisk.img, partition: ramdisk}",
    )
    setup(tmp_path, body)
    firmware = tmp_path / "pantry/dby-w09/ramdisk.img"
    firmware.write_bytes(b"ANDROID!" + bytes(8184))

    plan = plan_for(tmp_path)
    step = plan.steps[0]
    assert step["payload"] == firmware
    assert step["partition"] == "ramdisk"
    assert "flash  ramdisk.img" in serve_mod.describe(plan)[0]


def test_flash_切片优先于_pantry_同名文件(tmp_path: Path) -> None:
    """同名时用本次烤出的切片，厂商固件只在切片缺位时参与。"""
    setup(tmp_path, EDL_BODY.replace("flash: vendor", "flash: fit"))
    (tmp_path / "pantry/dby-w09/fit").write_bytes(b"stale")

    plan = plan_for(tmp_path)
    assert plan.steps[0]["payload"].name == "payload.fit"


def setup_esp(root: Path, *, body: str = ESP_BODY, recipe_text: str = ESP_RECIPE) -> Path:
    """esp 的最小现场：表在 edk2 配方目录，本配方经 depends 引用。"""
    make_recipe(root, RECIPE, recipe_text + body)
    table = root / "recipe/dby-w09/edk2/esp.yaml"
    table.parent.mkdir(parents=True, exist_ok=True)
    table.write_text(ESP_TABLE, encoding="utf-8")
    loader = root / "pantry/dby-w09" / LOADER
    loader.parent.mkdir(parents=True, exist_ok=True)
    loader.write_bytes(b"programmer")
    return make_loaf(root, RECIPE, {"android_boot": b"ANDROID!" + bytes(8192)})


def test_sync_把切片写进_esp(tmp_path: Path) -> None:
    setup_esp(tmp_path)
    plan = plan_for(tmp_path)

    assert plan.channel == "edl"
    assert plan.tools == ("edl", "mcopy", "mmd", "mdir")
    sync, reboot = plan.steps
    assert sync["action"] == "sync"
    assert sync["partition"] == "esp"
    assert sync["volume"] == "ESP"
    assert sync["capacity"] == 512 << 20
    assert sync["init"] is False and sync["replace"] is False
    files = sync["files"]
    assert len(files) == 1
    assert files[0].to == "/aosp/boot.img"
    assert files[0].mode == "replace"
    assert files[0].source.read_bytes() == b"ANDROID!" + bytes(8192)
    assert reboot == {"action": "reboot", "target": "system"}
    assert "sync   esp" in serve_mod.describe(plan)[0]


def test_sync_指向别的分区时终止(tmp_path: Path, capsys) -> None:
    setup_esp(tmp_path, body=ESP_BODY.replace("{sync: esp}", "{sync: system}"))
    assert serve(tmp_path, "--dry-run") == 1
    assert "声明的分区是 'esp'" in capsys.readouterr().err


def test_没有_esp_段时终止(tmp_path: Path, capsys) -> None:
    setup_esp(tmp_path, recipe_text="")
    assert serve(tmp_path, "--dry-run") == 1
    assert "找不到 esp.yaml" in capsys.readouterr().err


def test_init_esp_与_replace_写进计划行(tmp_path: Path) -> None:
    setup_esp(tmp_path)
    layout = Layout.discover(str(tmp_path))
    loaf = find_loaf(layout, RECIPE.replace("/", "-"))
    card = load_recipe(layout, RECIPE)
    plan = serve_mod.build(layout, card, loaf, "edl", init_esp=True, replace_files=True)
    line = serve_mod.describe(plan)[0]
    assert "整片重建" in line and "覆盖 keep" in line
    assert plan.steps[0]["init"] is True and plan.steps[0]["replace"] is True


def test_sync_纳入表所在配方的显式条目(tmp_path: Path) -> None:
    setup_esp(tmp_path)
    make_recipe(
        tmp_path,
        EDK2_RECIPE,
        "esp:\n  entries:\n"
        "    - {to: /simpleinit.uefi.cfg, from: files/simpleinit.uefi.cfg, mode: merge}\n",
    )
    cfg = tmp_path / "recipe/dby-w09/edk2/files/simpleinit.uefi.cfg"
    cfg.parent.mkdir(parents=True)
    cfg.write_text('boot {\n    default = "android"\n}\n', encoding="utf-8")

    plan = plan_for(tmp_path)
    files = plan.steps[0]["files"]
    assert [item.to for item in files] == ["/aosp/boot.img", "/simpleinit.uefi.cfg"]
    assert files[1].mode == "merge"
    assert files[1].source == cfg


def test_共享条目的切片来自其他配方时终止(tmp_path: Path, capsys) -> None:
    setup_esp(tmp_path)
    make_recipe(
        tmp_path,
        EDK2_RECIPE,
        'esp:\n  entries:\n    - {to: /simpleinit.uefi.cfg, from: "@slice:cfg"}\n',
    )
    assert serve(tmp_path, "--dry-run") == 1
    assert "当前 loaf 只含" in capsys.readouterr().err


def test_缺少_loader_时下发终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    (tmp_path / "pantry/dby-w09" / LOADER).unlink()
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


def setup_edk2(root: Path) -> Path:
    """edk2 配方的最小现场：一个 edk2 切片，serve 段只有写与复位。"""
    make_recipe(root, EDK2_RECIPE, EDK2_BODY)
    return make_loaf(root, EDK2_RECIPE, {"edk2": EDK2_PAYLOAD})


def test_edk2_配方的计划是写_recovery_后复位(tmp_path: Path) -> None:
    """固件写入 recovery：ABL 读到 misc 的 boot-recovery 后加载它，烧写步骤只有这两项。"""
    setup_edk2(tmp_path)
    plan = plan_for(tmp_path, recipe=EDK2_RECIPE)

    assert plan.channel == "fastboot"
    assert plan.loader is None
    assert plan.tools == ("fastboot",)
    flash, reboot = plan.steps
    assert flash["action"] == "flash"
    assert flash["slice"] == "edk2"
    assert flash["partition"] == "recovery"
    assert flash["payload"].read_bytes() == EDK2_PAYLOAD
    assert flash["disable_verification"] is False
    assert reboot == {"action": "reboot", "target": "system"}


def test_edk2_配方的_dry_run_打印两行(tmp_path: Path, capsys) -> None:
    setup_edk2(tmp_path)
    assert serve(tmp_path, "--dry-run", recipe=EDK2_RECIPE) == 0
    out = capsys.readouterr().out
    assert "flash  edk2" in out
    assert f"{len(EDK2_PAYLOAD)} 字节" in out
    assert "reboot system" in out


def test_payload_被篡改时拒绝下发(tmp_path: Path, capsys) -> None:
    loaf_dir = setup(tmp_path, FASTBOOT_BODY)
    (loaf_dir / "fit" / "payload.fit").write_bytes(b"tampered")
    assert serve(tmp_path, "--channel", "fastboot") == 1
    err = capsys.readouterr().err
    assert "未触碰设备" in err


def test_覆写把局部写换成整片写入(tmp_path: Path) -> None:
    setup(
        tmp_path,
        EDL_BODY,
        {"fit": b"fit-data", "vendor": b"\0" * 8192, "super": b"\0" * 16384},
    )
    card = tmp_path / "recipe/dby-w09/aosp16/recipe.yaml"
    before = card.read_text(encoding="utf-8")
    plan = plan_for(tmp_path, "edl", "edl.0={flash: super, partition: super}")
    flash, reboot = plan.steps
    assert flash["action"] == "flash"
    assert flash["partition"] == "super"
    assert "logical" not in flash
    assert plan.tools == ("edl",)
    assert reboot == {"action": "reboot", "target": "system"}
    assert card.read_text(encoding="utf-8") == before


def test_覆写单个字段(tmp_path: Path) -> None:
    setup(tmp_path, FASTBOOT_BODY)
    plan = plan_for(tmp_path, "fastboot", "fastboot.0.staging_size=128M")
    step = plan.steps[0]
    assert step["staging_size"] == 128 << 20
    assert step["addr"] == 0xA6000000
    assert step["action"] == "boot"


def test_覆写序号等于长度时追加(tmp_path: Path) -> None:
    setup(
        tmp_path,
        EDL_BODY,
        {"fit": b"fit-data", "vendor": b"\0" * 8192, "super": b"\0" * 16384},
    )
    plan = plan_for(tmp_path, "edl", "edl.2={flash: super, partition: super}")
    assert len(plan.steps) == 3
    assert plan.steps[-1]["partition"] == "super"


def test_覆写路径拼错时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--override", "edl.0.partiton=super") == 1
    assert "不存在" in capsys.readouterr().err

    assert serve(tmp_path, "--override", "adl.0=super") == 1
    assert "不存在" in capsys.readouterr().err


def test_覆写序号越界时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--override", "edl.9={reboot: system}") == 1
    assert "越界" in capsys.readouterr().err


def test_覆写序号不是整数时终止(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--override", "edl.first={reboot: system}") == 1
    assert "需要列表序号" in capsys.readouterr().err


def test_覆写写法不对时退出码为_2(tmp_path: Path, capsys) -> None:
    setup(tmp_path, EDL_BODY)
    assert serve(tmp_path, "--override", "edl.0") == 2
    assert "<路径>=<值>" in capsys.readouterr().err

    assert serve(tmp_path, "--override", "edl.0={flash: super") == 2
    assert "合法 YAML" in capsys.readouterr().err


def test_覆写后的计划写进_dry_run(tmp_path: Path, capsys) -> None:
    setup(
        tmp_path,
        EDL_BODY,
        {"fit": b"fit-data", "vendor": b"\0" * 8192, "super": b"\0" * 16384},
    )
    args = ("--dry-run", "--override", "edl.0={flash: super, partition: super}")
    assert serve(tmp_path, *args) == 0
    out = capsys.readouterr().out
    assert "覆写 serve.edl.0" in out
    assert "→ super " in out
    assert "super:vendor" not in out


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
    with fit.open("r+b") as handle:
        handle.truncate(10 * uboot.BLOCK_SIZE)
    assert spec.chunks() == [(0, 4), (4, 4), (8, 2)]


def test_启动时写环境镜像供自启动使用(tmp_path: Path) -> None:
    """镜像要与 preboot 的 ``env import -c`` 对应：CRC32 打头、正文补到分区大小。"""
    fit = tmp_path / "fit.bin"
    fit.write_bytes(b"\0" * uboot.BLOCK_SIZE)
    cmdline = "console=dbyfb console=drm_log drm_client_lib.log_drivers=msm"
    spec = uboot.BootSpec(
        fit=fit,
        cmdline=cmdline,
        addr=0xA6000000,
        staging="staging",
        staging_size=None,
        env_part="reserved1",
        env_size=0x1F000,
        workdir=tmp_path,
    )
    fake = _RecordingFastboot()
    uboot.boot(cast(channel.Fastboot, fake), spec, Ui(color="never", quiet=True))

    assert "flash reserved1 uboot.env" in fake.calls
    assert fake.calls.index("flash reserved1 uboot.env") < len(fake.calls) - 1
    assert fake.calls[-1].startswith("run:bootm")

    blob = fake.flashed["reserved1"]
    assert len(blob) == 0x1F000
    assert zlib.crc32(blob[4:]) == int.from_bytes(blob[:4], "little")
    body = blob[4:].split(b"\0", 1)[0].decode()
    assert body == f"bootargs={cmdline}"
    assert set(blob[4 + len(body) + 1 :]) <= {0xFF, 0x00}

    plain = replace(spec, env_part=None, env_size=None)
    quiet = _RecordingFastboot()
    uboot.boot(cast(channel.Fastboot, quiet), plain, Ui(color="never", quiet=True))
    assert not any(call.startswith("flash reserved1") for call in quiet.calls)


class _RecordingFastboot:
    """记录收到的 fastboot 命令与写入内容，回一个假的暂存分区起始块号。"""

    timeout = 5

    def __init__(self) -> None:
        self.calls: list[str] = []
        self.flashed: dict[str, bytes] = {}

    def oem(self, command: str, timeout: int | None = None, check: bool = True) -> str:
        self.calls.append(command)
        return ""

    def flash(self, partition: str, image: Path, timeout: int | None = None) -> None:
        self.calls.append(f"flash {partition} {image.name}")
        self.flashed[partition] = image.read_bytes()

    def getvar(self, name: str, timeout: int | None = None) -> str:
        return "435900"


def test_地址写法解析() -> None:
    assert uboot.parse_addr("0xa6000000") == 0xA6000000
    assert uboot.parse_addr("4096") == 4096
    with pytest.raises(RecipeError):
        uboot.parse_addr("0xZZ")


def test_块号按十六进制解析() -> None:
    assert uboot.parse_block("435900") == 0x435900
    assert uboot.parse_block("0x10") == 0x10
    with pytest.raises(RecipeError):
        uboot.parse_block("xyz")


def test_命令行合并去掉注释与空行(tmp_path: Path) -> None:
    first = tmp_path / "a"
    second = tmp_path / "b"
    first.write_text("# 注释\nconsole=dbyfb\n\n", encoding="utf-8")
    second.write_text("androidboot.hardware=qcom\n", encoding="utf-8")
    assert uboot.merge_cmdline([first, second]) == "console=dbyfb androidboot.hardware=qcom"


def test_传输超时按体积放宽() -> None:
    """16 GiB 的 super 传输时间超出 60 秒的单条命令上限，需要放宽。"""
    assert channel.transfer_timeout(4 << 20) >= channel.DEFAULT_TIMEOUT
    assert channel.transfer_timeout(16 << 30) > 600
