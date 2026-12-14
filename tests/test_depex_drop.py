# SPDX-License-Identifier: GPL-3.0-or-later
"""depex-drop.py 的用例：删项、追加、节点化简与异常输入。

合成表达式的用例覆盖树形改造与字节布局；真机 xbl.img 的用例核对厂商
``UsbfnDwc3Dxe`` 的删项与 ``UsbConfigDxe`` 的追加，缺失 ``dump/loaf/xbl.img`` 时跳过。
"""

from __future__ import annotations

import subprocess
import sys
import uuid
from pathlib import Path

import pytest

ROOT = Path(__file__).parents[1]
TOOL = ROOT / "tools/host/qcom/depex-drop.py"
EXTRACT = ROOT / "tools/host/qcom/xbl-fv.py"
XBL = ROOT / "dump/loaf/xbl.img"

# 合成表达式里使用的协议 GUID
GUID_A = "11111111-2222-3333-4444-555555555555"
GUID_B = "66666666-7777-8888-9999-aaaaaaaaaaaa"
GUID_C = "bbbbbbbb-cccc-dddd-eeee-ffffffffffff"
SMBB = "76b95dad-1e66-4d98-9ce7-b294d9596895"
CHARGER_EX = "6edc8a6d-2663-43cd-90ff-4621ffd10df5"

# 操作码
PUSH = b"\x02"
AND = b"\x03"
END = b"\x08"


def push(guid: str) -> bytes:
    return PUSH + uuid.UUID(guid).bytes_le


def run(depex: Path, *guids: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(TOOL), str(depex), *guids],
        capture_output=True,
        text=True,
    )


def run_add(depex: Path, *guids: str) -> subprocess.CompletedProcess[str]:
    options = [item for guid in guids for item in ("--add", guid)]
    return subprocess.run(
        [sys.executable, str(TOOL), str(depex), *options],
        capture_output=True,
        text=True,
    )


def test_删去中间项后保留其余顺序(tmp_path: Path) -> None:
    depex = tmp_path / "chain.depex"
    depex.write_bytes(push(GUID_A) + push(GUID_B) + push(GUID_C) + AND + AND + END)

    result = run(depex, GUID_B)

    assert result.returncode == 0, result.stderr
    assert depex.read_bytes() == push(GUID_A) + push(GUID_C) + AND + END


def test_只剩一项的与非节点收敛成子项(tmp_path: Path) -> None:
    depex = tmp_path / "pair.depex"
    depex.write_bytes(push(GUID_A) + push(GUID_B) + AND + END)

    result = run(depex, GUID_B)

    assert result.returncode == 0, result.stderr
    assert depex.read_bytes() == push(GUID_A) + END


def test_一次删去多项(tmp_path: Path) -> None:
    depex = tmp_path / "multi.depex"
    depex.write_bytes(push(GUID_A) + push(GUID_B) + push(GUID_C) + AND + AND + END)

    result = run(depex, GUID_A, GUID_C)

    assert result.returncode == 0, result.stderr
    assert depex.read_bytes() == push(GUID_B) + END


def test_表达式里没有该_GUID_时终止(tmp_path: Path) -> None:
    payload = push(GUID_A) + push(GUID_B) + AND + END
    depex = tmp_path / "absent.depex"
    depex.write_bytes(payload)

    result = run(depex, GUID_C)

    assert result.returncode != 0
    assert "没有这些 GUID" in result.stderr
    # 失败时保留原文件，构建可以对着原件复核
    assert depex.read_bytes() == payload


def test_追加后与原表达式按_AND_组合(tmp_path: Path) -> None:
    depex = tmp_path / "single.depex"
    depex.write_bytes(push(GUID_A) + END)

    result = run_add(depex, GUID_B)

    assert result.returncode == 0, result.stderr
    assert depex.read_bytes() == push(GUID_A) + push(GUID_B) + AND + END


def test_一次追加多项(tmp_path: Path) -> None:
    depex = tmp_path / "multi.depex"
    depex.write_bytes(push(GUID_A) + END)

    result = run_add(depex, GUID_B, GUID_C)

    assert result.returncode == 0, result.stderr
    assert depex.read_bytes() == push(GUID_A) + push(GUID_B) + AND + push(GUID_C) + AND + END


def test_追加已存在的_GUID_时终止(tmp_path: Path) -> None:
    payload = push(GUID_A) + push(GUID_B) + AND + END
    depex = tmp_path / "present.depex"
    depex.write_bytes(payload)

    result = run_add(depex, GUID_B)

    assert result.returncode != 0
    assert "已有" in result.stderr
    assert depex.read_bytes() == payload


def test_没有给出_GUID_时终止(tmp_path: Path) -> None:
    payload = push(GUID_A) + END
    depex = tmp_path / "untouched.depex"
    depex.write_bytes(payload)

    result = run(depex)

    assert result.returncode != 0
    assert "没有给出" in result.stderr
    assert depex.read_bytes() == payload


def test_缺少_END_时终止(tmp_path: Path) -> None:
    depex = tmp_path / "broken.depex"
    depex.write_bytes(push(GUID_A) + push(GUID_B) + AND)

    result = run(depex, GUID_A)

    assert result.returncode != 0
    assert "缺少 END" in result.stderr


def test_操作数不足时终止(tmp_path: Path) -> None:
    depex = tmp_path / "short.depex"
    depex.write_bytes(push(GUID_A) + AND + END)

    result = run(depex, GUID_A)

    assert result.returncode != 0
    assert "操作数不足" in result.stderr


def tokens(payload: bytes) -> list[object]:
    """按操作码遍历表达式，返回项序列；用例核对布局时避开 GUID 字节里的偶然命中。"""
    items: list[object] = []
    offset = 0
    while offset < len(payload):
        opcode = payload[offset]
        offset += 1
        if opcode == 0x02:
            items.append(uuid.UUID(bytes_le=payload[offset : offset + 16]))
            offset += 16
        elif opcode == 0x08:
            items.append("END")
            break
        else:
            items.append(opcode)
    return items


@pytest.fixture(scope="module")
def extracted(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """从 xbl.img 提取一份驱动目录，两个厂商 depex 用例共用。"""
    if not XBL.is_file():
        pytest.skip(f"缺少 {XBL}，无法核对厂商 depex")
    out = tmp_path_factory.mktemp("drivers")
    extract = subprocess.run(
        [
            sys.executable,
            str(EXTRACT),
            str(XBL),
            "--out-dir",
            str(out),
            # 配置档的输出位置一并给全：工具的三个缺省值都相对当前目录，漏一项就会
            # 在 pytest 的工作目录里建出 Platform/，而那棵树不属于仓库
            "--config-dir",
            str(out / "configs"),
            "--meta-dir",
            str(out / "meta"),
        ],
        capture_output=True,
        text=True,
    )
    assert extract.returncode == 0, extract.stderr
    return out


def test_厂商_UsbfnDwc3Dxe_删去充电器依赖(extracted: Path) -> None:
    depex = extracted / "UsbfnDwc3Dxe/UsbfnDwc3Dxe.depex"
    before = tokens(depex.read_bytes())
    assert before[-1] == "END"
    assert len(before) == 16 + 15 + 1

    result = run(depex, SMBB)

    assert result.returncode == 0, result.stderr
    after_text = depex.read_bytes()
    after = tokens(after_text)
    operands = [item for item in after if isinstance(item, uuid.UUID)]
    assert uuid.UUID(SMBB) not in operands
    expected = [item for item in before if isinstance(item, uuid.UUID) and item != uuid.UUID(SMBB)]
    assert operands == expected
    assert after == operands + [0x03] * (len(operands) - 1) + ["END"]
    assert len(after_text) == 15 * 17 + 14 + 1


def test_厂商_UsbConfigDxe_追加充电器协议(extracted: Path) -> None:
    depex = extracted / "UsbConfigDxe/UsbConfigDxe.depex"
    original = depex.read_bytes()
    before = tokens(original)
    assert before[-1] == "END"
    assert uuid.UUID(CHARGER_EX) not in before
    assert len(before) == 4 + 3 + 1

    result = run_add(depex, CHARGER_EX)

    assert result.returncode == 0, result.stderr
    after_text = depex.read_bytes()
    after = tokens(after_text)
    operands = [item for item in after if isinstance(item, uuid.UUID)]
    previous = [item for item in before if isinstance(item, uuid.UUID)]
    assert operands == previous + [uuid.UUID(CHARGER_EX)]
    # 追加项接在原表达式的 AND 链之后，原字节（除末尾 END）保持不变
    assert after_text == original[:-1] + push(CHARGER_EX) + AND + END
    assert len(after_text) == 5 * 17 + 4 + 1
