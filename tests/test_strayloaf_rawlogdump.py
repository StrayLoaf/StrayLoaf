# SPDX-License-Identifier: GPL-3.0-or-later
"""strayloaf_rawlogdump.py 的用例：头校验、正文截取与输出方式。"""

from __future__ import annotations

import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "host" / "qcom" / "strayloaf_rawlogdump.py"
HEADER = struct.Struct("<8sII")
LIMIT = 2 * 1024 * 1024


def run(image: Path, *args: str) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        [sys.executable, str(TOOL), str(image), *args],
        capture_output=True,
        check=False,
    )


def make_image(
    text: bytes,
    seq: int = 7,
    length: int | None = None,
    magic: bytes = b"STRAYLOG",
) -> bytes:
    body_len = len(text) if length is None else length
    return HEADER.pack(magic, body_len, seq) + text


def test_输出日志正文与快照序号(tmp_path: Path) -> None:
    image = tmp_path / "reserved3.img"
    image.write_bytes(make_image(b"[0.000] hello\n", seq=3))
    done = run(image)
    assert done.returncode == 0, done.stderr.decode()
    assert done.stdout == b"[0.000] hello\n"
    assert "快照序号 3" in done.stderr.decode()


def test_日志正文写入输出文件(tmp_path: Path) -> None:
    image = tmp_path / "reserved3.img"
    output = tmp_path / "boot.log"
    image.write_bytes(make_image(b"line one\nline two\n"))
    done = run(image, "--output", str(output))
    assert done.returncode == 0, done.stderr.decode()
    assert output.read_bytes() == b"line one\nline two\n"
    assert done.stdout == b""


def test_魔数错误时终止(tmp_path: Path) -> None:
    image = tmp_path / "reserved3.img"
    image.write_bytes(make_image(b"text", magic=b"BADMAGIC"))
    done = run(image)
    assert done.returncode == 1
    assert "魔数校验失败" in done.stderr.decode()


def test_正文长度超限时终止(tmp_path: Path) -> None:
    image = tmp_path / "reserved3.img"
    image.write_bytes(make_image(b"", length=LIMIT + 1))
    done = run(image)
    assert done.returncode == 1
    assert "超过上限" in done.stderr.decode()


def test_镜像截断时终止(tmp_path: Path) -> None:
    image = tmp_path / "reserved3.img"
    image.write_bytes(make_image(b"short", length=32))
    done = run(image)
    assert done.returncode == 1
    assert "镜像长度低于所需值" in done.stderr.decode()
