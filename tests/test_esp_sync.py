# SPDX-License-Identifier: GPL-3.0-or-later
"""esp 的差异写：在真实的 FAT32 上只回写变更段，别的系统的文件原样保留。

设备一侧用一个字节数组代替：``read`` 与 ``write`` 按分区的偏移换算成数组下标，写入区间
照实录下来。断言的对象因此是实际改动的扇区，与工具自己的汇报无关。
"""

from __future__ import annotations

import subprocess
from pathlib import Path

import pytest
from support import require

from gloves import superpart
from gloves.errors import GlovesError
from gloves.ui import Ui

PARTITION = "esp"
CAPACITY = 8 << 20
OFFSET = 0x10000000
UNIT = 4096

GPT = f"""
Parsing Lun 0:
esp:                 Offset 0x{OFFSET:016x}, Length 0x{CAPACITY:016x}, \
Flags 0x0000000000000000, Type EFI_SYSTEM
"""


class FakeEdl:
    """一块字节数组当作分区：给出 printgpt 的文本，读与写都落到数组上。"""

    def __init__(self, backing: bytearray) -> None:
        self.backing = backing
        self.writes: list[tuple[int, int]] = []
        self.reads: list[tuple[int, int]] = []

    def printgpt(self) -> str:
        return GPT

    def read(self, lba: int, sectors: int, out: Path, *, lun: int = 0) -> None:
        start = lba * UNIT - OFFSET
        assert start >= 0, f"读到分区之外: LBA {lba}"
        out.write_bytes(bytes(self.backing[start : start + sectors * UNIT]))
        self.reads.append((lba - OFFSET // UNIT, sectors))

    def write(self, lba: int, image: Path, *, lun: int = 0) -> None:
        data = image.read_bytes()
        start = lba * UNIT - OFFSET
        assert start >= 0, f"写到分区之外: LBA {lba}"
        self.backing[start : start + len(data)] = data
        self.writes.append((lba - OFFSET // UNIT, len(data) // UNIT))

    @property
    def written_bytes(self) -> int:
        return sum(sectors for _, sectors in self.writes) * UNIT


def ui_quiet() -> Ui:
    return Ui(color="never", quiet=True)


def run(argv: list[str]) -> None:
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    assert result.returncode == 0, f"{' '.join(argv)} 失败: {result.stderr}"


def build_image(path: Path, volume: str = "ESP") -> None:
    run(
        [
            "mkfs.vfat",
            "-F",
            "32",
            "-n",
            volume,
            "--invariant",
            "-C",
            str(path),
            str(CAPACITY // 1024),
        ]
    )


def put(image: Path, relative: str, content: bytes) -> None:
    """往镜像里放一份文件，父目录按级建出来。"""
    source = image.parent / f"put-{relative.replace('/', '-')}"
    source.write_bytes(content)
    current = ""
    for part in Path(relative).parts[:-1]:
        current += f"/{part}"
        subprocess.run(["mmd", "-i", str(image), f"::{current}"], capture_output=True, check=False)
    run(["mcopy", "-o", "-i", str(image), str(source), f"::{relative}"])


def take(image: Path, relative: str) -> bytes:
    result = subprocess.run(
        ["mtype", "-i", str(image), f"::{relative}"], capture_output=True, check=False
    )
    assert result.returncode == 0, f"镜像里没有 {relative}"
    return result.stdout


OLD_CFG = b'boot {\n    default = "serial-shell"\n}\n'


@pytest.fixture()
def device(tmp_path: Path) -> tuple[FakeEdl, Path]:
    """设备上的 esp：一块 FAT32，里面已经有两套系统的文件。"""
    require("mkfs.vfat", "mcopy", "mmd", "mdir", "mtype")
    image = tmp_path / "device.img"
    build_image(image)
    put(image, "EFI/Boot/bootaa64.efi", b"WINPE-BOOTMGR" * 512)
    put(image, "simpleinit.uefi.cfg", OLD_CFG)
    put(image, "aosp/boot.img", b"OLD-ANDROID-BOOT" * 4096)
    return FakeEdl(bytearray(image.read_bytes())), image


def sync(
    fake: FakeEdl,
    tmp_path: Path,
    files: list[superpart.SyncFile],
    *,
    init: bool = False,
    replace: bool = False,
    volume: str = "ESP",
) -> None:
    superpart.sync_partition(
        fake,  # pyright: ignore[reportArgumentType]
        PARTITION,
        files,
        ui_quiet(),
        volume=volume,
        capacity=CAPACITY,
        tmp=tmp_path / ".tmp",
        init=init,
        replace=replace,
    )


def extract(fake: FakeEdl, tmp_path: Path) -> Path:
    """把设备上的整块分区取出来，便于用 mtools 检查内容。"""
    image = tmp_path / "after.img"
    image.write_bytes(bytes(fake.backing))
    return image


def test_只回写_aosp_的段且别的系统的文件完好(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    before = extract(fake, tmp_path)
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    sync(fake, tmp_path, [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")])

    after = extract(fake, tmp_path)
    assert take(after, "aosp/boot.img") == boot.read_bytes()
    assert take(after, "EFI/Boot/bootaa64.efi") == b"WINPE-BOOTMGR" * 512
    assert take(after, "simpleinit.uefi.cfg") == OLD_CFG
    assert fake.written_bytes < CAPACITY // 2
    changed = sum(sectors for _, sectors in fake.writes)
    assert 0 < changed < CAPACITY // UNIT
    assert before.stat().st_size == after.stat().st_size


def test_keep_保留设备上已有的文件(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    cfg = tmp_path / "simpleinit.uefi.cfg"
    cfg.write_bytes(b'boot { default = "android" }\n')

    sync(fake, tmp_path, [superpart.SyncFile(to="/simpleinit.uefi.cfg", source=cfg, mode="keep")])

    after = extract(fake, tmp_path)
    assert take(after, "simpleinit.uefi.cfg") == OLD_CFG


def test_merge_保留设备取值并补齐仓库新增项(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    cfg = tmp_path / "simpleinit.uefi.cfg"
    cfg.write_bytes(
        b"boot {\n"
        b'    default = "android"\n'
        b"    configs {\n"
        b"        android17 {\n"
        b'            mode = "linux"\n'
        b"        }\n"
        b"    }\n"
        b"}\n"
    )

    sync(
        fake,
        tmp_path,
        [superpart.SyncFile(to="/simpleinit.uefi.cfg", source=cfg, mode="merge")],
    )

    after = extract(fake, tmp_path)
    merged = take(after, "simpleinit.uefi.cfg").decode()
    assert 'default = "serial-shell"' in merged
    assert 'boot.configs.android17.mode = "linux"' in merged
    assert take(after, "EFI/Boot/bootaa64.efi") == b"WINPE-BOOTMGR" * 512


def test_merge_的_replace_直接覆盖设备文件(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    content = b'boot {\n    default = "android"\n}\n'
    cfg = tmp_path / "simpleinit.uefi.cfg"
    cfg.write_bytes(content)

    sync(
        fake,
        tmp_path,
        [superpart.SyncFile(to="/simpleinit.uefi.cfg", source=cfg, mode="merge")],
        replace=True,
    )

    after = extract(fake, tmp_path)
    assert take(after, "simpleinit.uefi.cfg") == content


def test_replace_覆盖_keep_条目(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    cfg = tmp_path / "simpleinit.uefi.cfg"
    cfg.write_bytes(b'boot { default = "android" }\n')

    sync(
        fake,
        tmp_path,
        [superpart.SyncFile(to="/simpleinit.uefi.cfg", source=cfg, mode="keep")],
        replace=True,
    )

    after = extract(fake, tmp_path)
    assert take(after, "simpleinit.uefi.cfg") == b'boot { default = "android" }\n'


def test_内容一致时不写(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"OLD-ANDROID-BOOT" * 4096)

    sync(fake, tmp_path, [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")])

    after = extract(fake, tmp_path)
    assert take(after, "aosp/boot.img") == boot.read_bytes()


def test_整片重建用于还没有文件系统的分区(tmp_path: Path) -> None:
    require("mkfs.vfat", "mcopy", "mmd", "mdir", "mtype")
    fake = FakeEdl(bytearray(CAPACITY))
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    sync(
        fake,
        tmp_path,
        [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")],
        init=True,
    )

    after = extract(fake, tmp_path)
    assert take(after, "aosp/boot.img") == boot.read_bytes()
    assert fake.written_bytes == CAPACITY


def test_没有文件系统时给出重建提示(tmp_path: Path) -> None:
    require("mkfs.vfat", "mcopy", "mmd", "mdir", "mtype")
    fake = FakeEdl(bytearray(CAPACITY))
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    with pytest.raises(GlovesError, match="--init-esp"):
        sync(fake, tmp_path, [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")])


def test_卷标不符时终止(device: tuple[FakeEdl, Path], tmp_path: Path) -> None:
    fake, _ = device
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    with pytest.raises(GlovesError, match="卷标"):
        sync(
            fake,
            tmp_path,
            [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")],
            volume="SYSTEM",
        )


def test_段数超过上限时整片写入(
    device: tuple[FakeEdl, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake, _ = device
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    monkeypatch.setattr(superpart, "SYNC_SEGMENTS", 0)
    sync(fake, tmp_path, [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")])

    after = extract(fake, tmp_path)
    assert take(after, "aosp/boot.img") == boot.read_bytes()
    assert fake.written_bytes == CAPACITY


def test_写入量超过上限时整片写入(
    device: tuple[FakeEdl, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    fake, _ = device
    boot = tmp_path / "boot.img"
    boot.write_bytes(b"NEW-ANDROID-BOOT" * 4096)

    monkeypatch.setattr(superpart, "SYNC_FULL_RATIO", 0.0001)
    sync(fake, tmp_path, [superpart.SyncFile(to="/aosp/boot.img", source=boot, mode="replace")])

    assert fake.written_bytes == CAPACITY


def test_相邻变更段合并成一段() -> None:
    assert superpart.plan_segments([10, 11, 12]) == [(10, 3)]
    assert superpart.plan_segments([0, 100]) == [(0, 101)]
    assert superpart.plan_segments([0, 4096]) == [(0, 1), (4096, 1)]
    assert superpart.plan_segments([0, 4096], gap=0) == [(0, 1), (4096, 1)]


def test_写序为数据区_FAT_引导区() -> None:
    geometry = superpart.FatGeometry(
        label="ESP",
        bytes_per_sector=512,
        sectors_per_cluster=8,
        reserved=32,
        fats=2,
        fat_sectors=64,
    )
    segments = [(1, 1), (5, 1), (30, 1)]
    ordered = superpart.order_segments(segments, geometry)
    assert [item[0] for item in ordered] == [30, 5, 1]
