# SPDX-License-Identifier: GPL-3.0-or-later
"""pantry 材料解析：分区镜像、归档、OTA 包与切片操作。"""

from __future__ import annotations

import gzip
import hashlib
import struct
import subprocess
import zipfile
from pathlib import Path

import pytest
from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection
from support import require

from gloves.cli import main


def write(root: Path, relative: str, content: str) -> Path:
    path = root / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def recipe(root: Path, entries: str, material: str = "") -> None:
    write(
        root,
        "recipe/demo/mainline/recipe.yaml",
        f"""schema: 1
device: demo
system: mainline
hardware: {{kernel_flavor: mainline, libc: glibc}}
inputs:
  ingredient: {{}}
{material}  pantry:
{entries}""",
    )


def make_ext4(root: Path, name: str, contents: dict[str, str]) -> Path:
    require("mkfs.ext4")
    tree = root / "trees" / name
    for relative, text in contents.items():
        write(tree, relative, text)
    image = root / "pantry/demo/images" / f"{name}.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(tree), str(image), "16M"], check=True)
    return image


def make_erofs(root: Path, name: str, contents: dict[str, str]) -> Path:
    require("mkfs.erofs")
    tree = root / "trees" / f"{name}-erofs"
    for relative, text in contents.items():
        write(tree, relative, text)
    image = root / "pantry/demo/images" / f"{name}-erofs.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["mkfs.erofs", str(image), str(tree)], check=True)
    return image


def make_bootimg(root: Path, name: str, contents: dict[str, str]) -> Path:
    """按 Android boot 镜像 v0 的布局造一个镜像：内核为空，ramdisk 紧随头部页。"""
    require("bsdtar")
    tree = root / "trees" / f"{name}-boot"
    for relative, text in contents.items():
        write(tree, relative, text)
    cpio = root / "trees" / f"{name}.cpio"
    subprocess.run(
        ["bsdtar", "--format=newc", "-cf", str(cpio), "-C", str(tree), "vendor"],
        check=True,
    )
    ramdisk = gzip.compress(cpio.read_bytes())
    page = 2048
    header = bytearray(page)
    header[0:8] = b"ANDROID!"
    struct.pack_into("<I", header, 8, 0)
    struct.pack_into("<I", header, 16, len(ramdisk))
    struct.pack_into("<I", header, 36, page)
    struct.pack_into("<I", header, 40, 0)
    image = root / "pantry/demo" / name
    image.parent.mkdir(parents=True, exist_ok=True)
    image.write_bytes(bytes(header) + ramdisk)
    return image


def make_fat(root: Path, name: str, contents: dict[str, str]) -> Path:
    """用 mkfs.vfat 建镜像，再由 mcopy 写入内容，模拟厂商的 FAT 分区。"""
    require("mkfs.vfat", "mmd", "mcopy")
    image = root / "pantry/demo/images" / f"{name}.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        ["mkfs.vfat", "--invariant", "-C", str(image), "16384"], check=True, capture_output=True
    )
    for relative, text in contents.items():
        source = write(root, f"trees/{name}-fat/{relative}", text)
        made = Path()
        for part in Path(relative).parent.parts:
            made /= part
            subprocess.run(["mmd", "-i", str(image), f"::/{made}"], check=True)
        subprocess.run(["mcopy", "-i", str(image), str(source), f"::/{relative}"], check=True)
    return image


def fetch(root: Path) -> int:
    require("cp")
    return main(["-r", str(root), "--color", "never", "fetch", "demo/mainline"])


def test_从_ext4_分区解出文件(tmp_path: Path) -> None:
    make_ext4(tmp_path, "vendor", {"lib64/libafehal_sensors.so": "hal-data\n"})
    recipe(
        tmp_path,
        """    - id: hal.so
      from: partition:vendor
      steps:
        - {op: extract, path: /lib64/libafehal_sensors.so}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/hal.so").read_text(encoding="utf-8") == "hal-data\n"


def test_从_file_定位的_ext4_镜像解出文件(tmp_path: Path) -> None:
    """解归档解出的 system.img 一类普通文件，按魔数当成镜像。"""
    make_ext4(tmp_path, "system", {"lib64/libapexsupport.so": "apex-data\n"})
    recipe(
        tmp_path,
        """    - id: apexsupport.so
      from: file:images/system.img
      steps:
        - {op: extract, path: /lib64/libapexsupport.so}
""",
    )
    assert fetch(tmp_path) == 0
    target = tmp_path / "pantry/demo/apexsupport.so"
    assert target.read_text(encoding="utf-8") == "apex-data\n"


def test_从_erofs_分区解出文件(tmp_path: Path) -> None:
    make_erofs(tmp_path, "odm", {"etc/wifi/bdwlan.bin": "erofs-data\n"})
    recipe(
        tmp_path,
        """    - id: bdwlan.bin
      from: partition:odm-erofs
      steps:
        - {op: extract, path: etc/wifi/bdwlan.bin}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/bdwlan.bin").read_text(encoding="utf-8") == "erofs-data\n"


def test_从_sparse_镜像解出文件(tmp_path: Path) -> None:
    require("img2simg")
    plain = make_ext4(tmp_path, "product", {"etc/build.prop": "sparse-data\n"})
    sparse = plain.with_name("product-sparse.img")
    subprocess.run(["img2simg", str(plain), str(sparse)], check=True)
    plain.unlink()
    recipe(
        tmp_path,
        """    - id: build.prop
      from: partition:product-sparse
      steps:
        - {op: extract, path: etc/build.prop}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/build.prop").read_text(encoding="utf-8") == "sparse-data\n"


def test_carve_从文件切出片段(tmp_path: Path) -> None:
    payload = b"header" + b"THP_BIN" + "固件本体".encode() + b"tail"
    image = tmp_path / "pantry/demo/images/modem.img"
    image.parent.mkdir(parents=True)
    image.write_bytes(payload)
    length = len("固件本体".encode())
    digest = hashlib.sha256("固件本体".encode()).hexdigest()
    recipe(
        tmp_path,
        f"""    - id: thp.bin
      from: partition:modem
      steps:
        - {{op: carve, magic: "THP_BIN", offset: 7, length: {length}}}
      hash: sha256:{digest}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/thp.bin").read_bytes() == "固件本体".encode()


def test_carve_标记跨块时仍能命中(tmp_path: Path) -> None:
    """标记落在两个搜索块的边界上，分块搜索靠块间重叠才能找到它。"""
    image = tmp_path / "pantry/demo/images/huge.img"
    image.parent.mkdir(parents=True)
    marker = b"THP_BIN"
    filler = b"\x00" * ((1 << 20) - 3)
    image.write_bytes(filler + marker + b"cross-block-data" + b"\x00" * 4096)
    recipe(
        tmp_path,
        """    - id: thp.bin
      from: partition:huge
      steps:
        - {op: carve, magic: "THP_BIN", offset: 7, length: 16}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/thp.bin").read_bytes() == b"cross-block-data"


def test_carve_标记在后续块(tmp_path: Path) -> None:
    """标记位于数 MB 之后，搜索不得把全部内容读进内存。"""
    image = tmp_path / "pantry/demo/images/late.img"
    image.parent.mkdir(parents=True)
    head = b"\x00" * (3 << 20)
    image.write_bytes(head + b"LATE_MARK" + b"late-data" + b"\x00" * 4096)
    recipe(
        tmp_path,
        """    - id: late.bin
      from: partition:late
      steps:
        - {op: carve, magic: "LATE_MARK", offset: 9, length: 9}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/late.bin").read_bytes() == b"late-data"


def test_carve_标记缺失时终止(tmp_path: Path) -> None:
    image = tmp_path / "pantry/demo/images/empty.img"
    image.parent.mkdir(parents=True)
    image.write_bytes(b"\x00" * 8192)
    recipe(
        tmp_path,
        """    - id: nope.bin
      from: partition:empty
      steps:
        - {op: carve, magic: "ABSENT", offset: 0, length: 4}
""",
    )
    assert fetch(tmp_path) == 1
    assert not (tmp_path / "pantry/demo/nope.bin").exists()


def test_raw_按偏移切片(tmp_path: Path) -> None:
    image = tmp_path / "pantry/demo/images/dtbo.img"
    image.parent.mkdir(parents=True)
    image.write_bytes(b"0123456789")
    recipe(
        tmp_path,
        """    - id: chunk.bin
      from: partition:dtbo
      steps:
        - {op: raw, offset: 4, length: 3}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/chunk.bin").read_bytes() == b"456"


def test_raw_区间越界时终止(tmp_path: Path, capsys) -> None:
    image = tmp_path / "pantry/demo/images/dtbo.img"
    image.parent.mkdir(parents=True)
    image.write_bytes(b"0123456789")
    recipe(
        tmp_path,
        """    - id: chunk.bin
      from: partition:dtbo
      steps:
        - {op: raw, offset: 8, length: 5}
""",
    )
    assert fetch(tmp_path) == 1
    assert "raw 区间越界" in capsys.readouterr().err
    assert not (tmp_path / "pantry/demo/chunk.bin").exists()


def test_从_ota_包解出分区再解出文件(tmp_path: Path) -> None:
    image = make_ext4(tmp_path, "vendor", {"etc/firmware.bin": "ota-data\n"})
    ota = tmp_path / "pantry/demo/ota/update.zip"
    ota.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(ota, "w") as bundle:
        bundle.write(image, arcname="vendor.img")
    image.unlink()
    recipe(
        tmp_path,
        """    - id: firmware.bin
      from: ota:update
      steps:
        - {op: extract, partition: vendor}
        - {op: extract, path: etc/firmware.bin}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/firmware.bin").read_text(encoding="utf-8") == "ota-data\n"


def test_elf_步骤按符号读数据(tmp_path: Path) -> None:
    require("cc")
    source = write(
        tmp_path,
        "trees/hal/fake.c",
        "const unsigned char NT36523_THP_BIN[8] = {1, 2, 3, 4, 5, 6, 7, 8};\n",
    )
    library = source.parent / "libfake.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-o", str(library), str(source)], check=True)

    tree = tmp_path / "trees/hal-tree/lib64"
    tree.mkdir(parents=True)
    (tree / "libfake.so").write_bytes(library.read_bytes())
    image = tmp_path / "pantry/demo/images/vendor.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(tree.parent), str(image), "16M"], check=True)

    digest = hashlib.sha256(bytes([1, 2, 3, 4, 5, 6, 7, 8])).hexdigest()
    recipe(
        tmp_path,
        f"""    - id: thp.bin
      from: partition:vendor
      steps:
        - {{op: extract, path: lib64/libfake.so}}
        - {{op: elf, symbol: NT36523_THP_BIN}}
      hash: sha256:{digest}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/thp.bin").read_bytes() == bytes([1, 2, 3, 4, 5, 6, 7, 8])


def test_elf_符号越过段边界时终止(tmp_path: Path, capsys) -> None:
    require("cc")
    source = write(
        tmp_path,
        "trees/hal/fake.c",
        "const unsigned char NT36523_THP_BIN[8] = {1, 2, 3, 4, 5, 6, 7, 8};\n",
    )
    library = source.parent / "libfake.so"
    subprocess.run(["cc", "-shared", "-fPIC", "-o", str(library), str(source)], check=True)
    grow_symbol(library, "NT36523_THP_BIN", 1 << 20)

    tree = tmp_path / "trees/hal-tree/lib64"
    tree.mkdir(parents=True)
    (tree / "libfake.so").write_bytes(library.read_bytes())
    image = tmp_path / "pantry/demo/images/vendor.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["mkfs.ext4", "-q", "-F", "-d", str(tree.parent), str(image), "16M"], check=True)

    recipe(
        tmp_path,
        """    - id: thp.bin
      from: partition:vendor
      steps:
        - {op: extract, path: lib64/libfake.so}
        - {op: elf, symbol: NT36523_THP_BIN}
""",
    )
    assert fetch(tmp_path) == 1
    assert "越过段边界" in capsys.readouterr().err
    assert not (tmp_path / "pantry/demo/thp.bin").exists()


def grow_symbol(library: Path, name: str, extra: int) -> None:
    """把符号的 st_size 改大，模拟指向段外的数据描述。"""
    with library.open("rb") as handle:
        elf = ELFFile(handle)
        if elf.elfclass != 64 or not elf.little_endian:
            pytest.skip("用例按 ELF64 小端编写")
        located = None
        for section in elf.iter_sections():
            if not isinstance(section, SymbolTableSection):
                continue
            for index, symbol in enumerate(section.iter_symbols()):
                if symbol.name == name:
                    offset = section.header.sh_offset + index * section.header.sh_entsize + 16
                    located = (offset, symbol["st_size"] + extra)
                    break
            if located:
                break
    if located is None:
        raise AssertionError(f"符号 {name} 不在符号表内")
    with library.open("r+b") as handle:
        handle.seek(located[0])
        handle.write(struct.pack("<Q", located[1]))


def test_从_fat_分区解出文件(tmp_path: Path) -> None:
    make_fat(tmp_path, "modem", {"image/qca6390/bdwlan.e25": "fat-data\n"})
    recipe(
        tmp_path,
        """    - id: bdwlan.e25
      from: partition:modem
      steps:
        - {op: extract, path: image/qca6390/bdwlan.e25}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/bdwlan.e25").read_text(encoding="utf-8") == "fat-data\n"


def test_material_选项补上材料目录(tmp_path: Path) -> None:
    image = make_fat(tmp_path, "modem", {"bdwlan.e25": "fat-data\n"})
    alternate = tmp_path / "dump"
    alternate.mkdir()
    image.rename(alternate / "modem.img")
    recipe(
        tmp_path,
        """    - id: bdwlan.e25
      from: partition:modem
      steps:
        - {op: extract, path: bdwlan.e25}
""",
    )
    code = main(
        [
            "-r",
            str(tmp_path),
            "--color",
            "never",
            "fetch",
            "demo/mainline",
            "--material",
            f"images={alternate}",
        ]
    )
    assert code == 0
    assert (tmp_path / "pantry/demo/bdwlan.e25").read_text(encoding="utf-8") == "fat-data\n"


def test_f2fs_镜像给出明确错误(tmp_path: Path) -> None:
    require("mkfs.f2fs")
    tree = tmp_path / "trees" / "f2fs-tree"
    write(tree, "etc/hostname", "x\n")
    image = tmp_path / "pantry/demo/images/f2fs.img"
    image.parent.mkdir(parents=True, exist_ok=True)
    image.touch()
    image.write_bytes(b"\x00" * (64 * 1024 * 1024))
    subprocess.run(["mkfs.f2fs", "-f", str(image)], check=True)
    recipe(
        tmp_path,
        """    - id: hostname
      from: partition:f2fs
      steps:
        - {op: extract, path: etc/hostname}
""",
    )
    code = fetch(tmp_path)
    assert code == 1


def test_材料缺失时说明查找位置(tmp_path: Path, capsys) -> None:
    recipe(
        tmp_path,
        """    - id: nope.bin
      from: partition:missing
      steps:
        - {op: extract, path: etc/x}
""",
    )
    assert fetch(tmp_path) == 1
    assert "材料缺失" in capsys.readouterr().err


def test_未声明步骤时提示补齐(tmp_path: Path, capsys) -> None:
    make_ext4(tmp_path, "vendor", {"etc/x": "x\n"})
    recipe(
        tmp_path,
        """    - id: x
      from: partition:vendor
""",
    )
    assert fetch(tmp_path) == 1
    assert "补一条 extract" in capsys.readouterr().err


def test_从_boot_镜像解出_ramdisk_成员(tmp_path: Path) -> None:
    make_bootimg(tmp_path, "recovery_vendor.img", {"vendor/etc/wifi/blob.bin": "bdf-data\n"})
    recipe(
        tmp_path,
        """    - id: blob.bin
      from: file:recovery_vendor.img
      steps:
        - {op: bootimg, member: vendor/etc/wifi/blob.bin}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/blob.bin").read_text(encoding="utf-8") == "bdf-data\n"


def test_bootimg_拆出_ramdisk_再_extract(tmp_path: Path) -> None:
    make_bootimg(
        tmp_path,
        "recovery_vendor.img",
        {"vendor/lib64/libhal.so": "hal-data\n", "vendor/etc/other.txt": "other\n"},
    )
    recipe(
        tmp_path,
        """    - id: libhal.so
      from: file:recovery_vendor.img
      steps:
        - {op: bootimg}
        - {op: extract, member: vendor/lib64/libhal.so}
""",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/libhal.so").read_text(encoding="utf-8") == "hal-data\n"


def test_bootimg_不带成员时产出整份_ramdisk(tmp_path: Path) -> None:
    """整份归档本身就是一份普通文件：启动链把它当 ramdisk 段的底座，叠上自己的模块与固件。"""
    make_bootimg(tmp_path, "recovery.img", {"vendor/fstab.qcom": "system /system ext4 ro wait\n"})
    recipe(
        tmp_path,
        """    - id: recovery-ramdisk
      from: file:recovery.img
      steps:
        - {op: bootimg}
""",
    )
    assert fetch(tmp_path) == 0
    data = (tmp_path / "pantry/demo/recovery-ramdisk").read_bytes()
    assert gzip.decompress(data).startswith(b"070701")


def test_解压_zst_主机固件(tmp_path: Path) -> None:
    require("zstd")
    raw = write(tmp_path, "trees/fw/amss.bin", "firmware-data\n")
    packed = raw.with_name("amss.bin.zst")
    subprocess.run(["zstd", "-q", "-f", "-o", str(packed), str(raw)], check=True)
    host = tmp_path / "host"
    host.mkdir()
    packed.rename(host / "amss.bin.zst")
    recipe(
        tmp_path,
        """    - id: amss.bin
      from: host:amss.bin.zst
      steps:
        - {op: inflate}
""",
    )
    code = main(
        [
            "-r",
            str(tmp_path),
            "--color",
            "never",
            "fetch",
            "demo/mainline",
            "--material",
            f"host={host}",
        ]
    )
    assert code == 0
    assert (tmp_path / "pantry/demo/amss.bin").read_bytes() == b"firmware-data\n"


def test_command_步骤调用主机脚本(tmp_path: Path) -> None:
    require("python3")
    write(tmp_path, "mats/template.bin", "template\n")
    write(tmp_path, "mats/payload.bin", "payload\n")
    write(
        tmp_path,
        "tools/make.py",
        """import sys

source, target, extra = sys.argv[1:4]
with open(source, "rb") as first, open(extra, "rb") as second, open(target, "wb") as out:
    out.write(first.read() + second.read())
""",
    )
    recipe(
        tmp_path,
        """    - id: template.bin
      from: file:template.bin
    - id: made.bin
      from: file:payload.bin
      steps:
        - op: command
          run: [python3, tools/make.py]
          args: ["{in}", "{out}", "{aux:template.bin}"]
""",
        material="  material:\n    files: mats\n",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/made.bin").read_text(encoding="utf-8") == "payload\ntemplate\n"


def test_command_引用文件改动后重建条目(tmp_path: Path, capsys) -> None:
    """改 tools/ 下的脚本输入之后，下一次 fetch 不带 --force 也要重建。"""
    require("python3")
    write(tmp_path, "mats/template.bin", "template\n")
    write(tmp_path, "tools/extra.txt", "one\n")
    write(
        tmp_path,
        "tools/make.py",
        """import sys

source, target, extra = sys.argv[1:4]
with open(source, "rb") as first, open(extra, "rb") as second, open(target, "wb") as out:
    out.write(first.read() + second.read())
""",
    )
    recipe(
        tmp_path,
        """    - id: made.bin
      from: file:template.bin
      steps:
        - op: command
          run: [python3, tools/make.py]
          args: ["{in}", "{out}", tools/extra.txt]
""",
        material="  material:\n    files: mats\n",
    )
    assert fetch(tmp_path) == 0
    target = tmp_path / "pantry/demo/made.bin"
    assert target.read_text(encoding="utf-8") == "template\none\n"
    assert (tmp_path / "pantry/demo/.state/mainline/made.bin.json").is_file()

    capsys.readouterr()
    assert fetch(tmp_path) == 0
    assert "就绪" in capsys.readouterr().out

    write(tmp_path, "tools/extra.txt", "two\n")
    assert fetch(tmp_path) == 0
    assert target.read_text(encoding="utf-8") == "template\ntwo\n"


def test_command_的_aux_按条目_target_定位(tmp_path: Path) -> None:
    require("python3")
    write(tmp_path, "mats/template.bin", "template\n")
    write(
        tmp_path,
        "tools/copy.py",
        """import sys

source, target = sys.argv[1:3]
with open(source, "rb") as first, open(target, "wb") as out:
    out.write(first.read())
""",
    )
    recipe(
        tmp_path,
        """    - id: template.bin
      from: file:template.bin
      target: config/template.bin
    - id: made.bin
      from: file:template.bin
      steps:
        - op: command
          run: [python3, tools/copy.py]
          args: ["{aux:template.bin}", "{out}"]
      target: config/made.bin
""",
        material="  material:\n    files: mats\n",
    )
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/config/made.bin").read_text(encoding="utf-8") == ("template\n")


def test_状态记录按系统分目录(tmp_path: Path) -> None:
    require("cp")
    write(tmp_path, "mats/one.bin", "one\n")
    recipe(
        tmp_path,
        """    - id: one.bin
      from: file:one.bin
""",
        material="  material:\n    files: mats\n",
    )
    assert fetch(tmp_path) == 0
    write(
        tmp_path,
        "recipe/demo/other/recipe.yaml",
        (tmp_path / "recipe/demo/mainline/recipe.yaml")
        .read_text(encoding="utf-8")
        .replace("system: mainline", "system: other"),
    )
    assert main(["-r", str(tmp_path), "--color", "never", "fetch", "demo/other"]) == 0
    assert (tmp_path / "pantry/demo/.state/mainline/one.bin.json").is_file()
    assert (tmp_path / "pantry/demo/.state/other/one.bin.json").is_file()


def test_command_引用条目改动后重建下游(tmp_path: Path) -> None:
    """``from: file:<条目>`` 换掉来源材料，引用它的命令条目随定义变化重建。"""
    require("python3")
    write(tmp_path, "mats/one.bin", "one\n")
    write(tmp_path, "mats/two.bin", "two\n")
    write(
        tmp_path,
        "tools/copy.py",
        """import sys

source, target = sys.argv[1:3]
with open(source, "rb") as first, open(target, "wb") as out:
    out.write(first.read())
""",
    )
    body = """    - id: source.bin
      from: file:{name}
    - id: copy.bin
      from: file:source.bin
      steps:
        - op: command
          run: [python3, tools/copy.py]
          args: ["{{in}}", "{{out}}"]
"""
    recipe(tmp_path, body.format(name="one.bin"), material="  material:\n    files: mats\n")
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/copy.bin").read_text(encoding="utf-8") == "one\n"

    recipe(tmp_path, body.format(name="two.bin"), material="  material:\n    files: mats\n")
    assert fetch(tmp_path) == 0
    assert (tmp_path / "pantry/demo/copy.bin").read_text(encoding="utf-8") == "two\n"
