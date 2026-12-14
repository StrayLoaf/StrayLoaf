#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""修改 PI 依赖表达式（DXE_DEPEX）：删去或追加协议项。

厂商 EDK2 驱动带着别的平台家族沿袭下来的依赖。``UsbfnDwc3Dxe`` 的 depex 要求
``76B95DAD-1E66-4D98-9CE7-B294D9596895``（``gQcomPmicSmbbProtocolGuid``，充电器协议），
而它的 PE32 里没有这个 GUID 的任何引用，实现从不打开该协议；本机 XBL 的 ``PmicDxe``
也不产出它，驱动因此停在待派发状态。EDK2 的 FDF 用 ``SECTION DXE_DEPEX`` 把 .depex 文件
直接打进 FFS，删掉这一项即可让驱动派发。

反方向的需求同样存在：``UsbConfigDxe`` 在入口处 ``LocateProtocol`` 查
``gChargerExProtocolGuid``（``ChargerExDxe`` 提供），但厂商 depex 里没有这一项。缺了提供者时
驱动会先装上 ``USB_CONFIG``、再因查询失败被卸载，协议条目留给一条悬空指针。追加 GUID 到
``AND`` 链末尾，派发条件因此包含提供者，缺位时驱动停在待派发状态，也不会留下悬空指针。

表达式按 PI 规范的操作码解析成树：``PUSH`` 压入 GUID，``AND``/``OR``/``NOT`` 就近取操作数，
``END`` 收尾，其后的填充字节忽略。改造后重新序列化为后缀形式；删到只剩一项的 ``AND``
节点化简为该子项，追加项则与原表达式组成新的 ``AND``。GUID 缺项、缺少 ``END``、操作数栈
失衡、遇到未建模的操作码时终止，改造结果与人工核对过的字节一致。

用法：

    python3 tools/host/qcom/depex-drop.py <depex 路径> <GUID> [<GUID> ...]
    python3 tools/host/qcom/depex-drop.py <depex 路径> --add <GUID> [--add <GUID> ...]
"""

from __future__ import annotations

import argparse
import sys
import uuid
from dataclasses import dataclass
from pathlib import Path
from typing import Never

# PI 规范卷 3 定义的 EFI_DEPEX 操作码
OP_BEFORE = 0x00
OP_AFTER = 0x01
OP_PUSH = 0x02
OP_AND = 0x03
OP_OR = 0x04
OP_NOT = 0x05
OP_TRUE = 0x06
OP_FALSE = 0x07
OP_END = 0x08
OP_SOR = 0x09

# 只有一个操作数的操作码；两个以上操作数的按二元处理
UNARY = {OP_NOT: 1}
BINARY = {OP_AND: 2, OP_OR: 2}


@dataclass(frozen=True)
class Node:
    """表达式树的一个节点。``guid`` 只对 ``push`` 有效。"""

    kind: str
    children: tuple[Node, ...] = ()
    guid: uuid.UUID | None = None


def fail(message: str) -> Never:
    sys.exit(f"depex-drop: {message}")


def parse(payload: bytes) -> Node:
    """把后缀形式的操作码流解析成表达式树。"""
    stack: list[Node] = []
    offset = 0
    while True:
        if offset >= len(payload):
            fail("缺少 END 操作码")
        opcode = payload[offset]
        offset += 1
        if opcode == OP_PUSH:
            if offset + 16 > len(payload):
                fail("PUSH 的 GUID 越过文件末尾")
            stack.append(Node("push", guid=uuid.UUID(bytes_le=payload[offset : offset + 16])))
            offset += 16
        elif opcode == OP_TRUE:
            stack.append(Node("true"))
        elif opcode == OP_FALSE:
            stack.append(Node("false"))
        elif opcode in UNARY or opcode in BINARY:
            count = UNARY.get(opcode) or BINARY[opcode]
            if len(stack) < count:
                fail(f"操作码 0x{opcode:02X} 的操作数不足")
            children = tuple(stack[-count:])
            del stack[-count:]
            kind = {OP_NOT: "not", OP_AND: "and", OP_OR: "or"}[opcode]
            stack.append(Node(kind, children))
        elif opcode == OP_END:
            break
        else:
            fail(f"未建模的操作码 0x{opcode:02X}（位置 0x{offset - 1:X}）")

    # END 之后允许 0 填充，其它字节说明布局与预期不同
    if any(payload[offset:]):
        fail("END 之后出现非零字节")
    if len(stack) != 1:
        fail(f"表达式不完整，栈里剩 {len(stack)} 项")
    return stack[0]


def serialize(node: Node) -> bytes:
    """把表达式树写回后缀形式的操作码流。"""
    if node.kind == "push":
        if node.guid is None:
            fail("push 节点缺少 GUID")
        return bytes([OP_PUSH]) + node.guid.bytes_le
    if node.kind == "true":
        return bytes([OP_TRUE])
    if node.kind == "false":
        return bytes([OP_FALSE])
    opcode = {"not": OP_NOT, "and": OP_AND, "or": OP_OR}[node.kind]
    return b"".join(serialize(child) for child in node.children) + bytes([opcode])


def drop(node: Node, guids: set[uuid.UUID], removed: list[uuid.UUID]) -> Node | None:
    """删去命中 ``guids`` 的叶子，返回新树；整棵树被删空时返回 ``None``。"""
    if node.kind == "push":
        if node.guid is None:
            fail("push 节点缺少 GUID")
        if node.guid in guids:
            removed.append(node.guid)
            return None
        return node
    if node.kind in ("true", "false"):
        return node
    kept: list[Node] = []
    for child in node.children:
        trimmed = drop(child, guids, removed)
        if trimmed is None:
            if node.kind == "not":
                fail("NOT 的唯一操作数被删去")
            continue
        kept.append(trimmed)
    if not kept:
        return None
    # 二元节点只剩一项时化简为子项，表达式因此保持可解析
    if node.kind in ("and", "or") and len(kept) == 1:
        return kept[0]
    return Node(node.kind, tuple(kept))


def append(tree: Node, guid: uuid.UUID) -> Node:
    """把 GUID 接到表达式末尾：``<原表达式> AND PUSH <GUID>``。"""
    return Node("and", (tree, Node("push", guid=guid)))


def guids_in(node: Node) -> set[uuid.UUID]:
    """收集表达式里出现的 GUID。"""
    found: set[uuid.UUID] = set()
    pending = [node]
    while pending:
        current = pending.pop()
        if current.guid is not None:
            found.add(current.guid)
        pending.extend(current.children)
    return found


def main() -> int:
    parser = argparse.ArgumentParser(
        description="修改 DXE_DEPEX：删去或追加协议项",
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("depex", type=Path, help="待修正的 .depex 文件，原地改写")
    parser.add_argument("guid", nargs="*", help="要删去的协议 GUID，可写多份")
    parser.add_argument(
        "--add",
        action="append",
        default=[],
        metavar="GUID",
        help="要追加的协议 GUID，可重复；与原表达式按 AND 组合",
    )
    args = parser.parse_args()

    if not args.guid and not args.add:
        fail("没有给出要删去或追加的 GUID")
    try:
        dropped = set(uuid.UUID(text) for text in args.guid)
        added = [uuid.UUID(text) for text in args.add]
    except ValueError as exc:
        fail(f"不是合法 GUID：{exc}")
    if not args.depex.is_file():
        fail(f"{args.depex} 不存在")

    payload = args.depex.read_bytes()
    tree = parse(payload)
    removed: list[uuid.UUID] = []
    if dropped:
        trimmed = drop(tree, dropped, removed)
        if trimmed is None:
            fail("删项后表达式为空")
        missing = dropped - set(removed)
        if missing:
            fail("表达式里没有这些 GUID：" + "、".join(str(g) for g in sorted(missing)))
        tree = trimmed
    present = guids_in(tree)
    for guid in added:
        if guid in present:
            fail(f"表达式里已有 {guid}")
        tree = append(tree, guid)

    result = serialize(tree) + bytes([OP_END])
    args.depex.write_bytes(result)
    changes = []
    if removed:
        changes.append("删去 " + "、".join(str(g) for g in removed))
    if added:
        changes.append("追加 " + "、".join(str(g) for g in added))
    print(
        f"== {args.depex}: {len(payload)} → {len(result)} 字节，" + "；".join(changes),
        file=sys.stderr,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
