#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""改写 Android ext4 system 镜像内的 build.prop 属性。

属性文件按 init 的装载顺序扫描，后装载的 /system/product/etc/build.prop 覆盖先前的
/system/build.prop 与 /system_ext/etc/build.prop，目标键因此落在最后一个定义它的文件。
替换保留原 inode 属主、权限与 security.selinux 标签，写入后执行 e2fsck 校验。

用法：

    android-system-prop.py --image <system.img> --output <输出镜像> \\
        --set ro.build.characteristics=tablet
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

PROP_FILES = (
    "/system/build.prop",
    "/system_ext/etc/build.prop",
    "/system/product/etc/build.prop",
)
KEY = re.compile(r"^[A-Za-z0-9._-]+$")


@dataclass(frozen=True)
class InodeMeta:
    mode: int
    uid: int
    gid: int
    selinux: bytes | None


def fail(message: str) -> None:
    raise SystemExit(f"android-system-prop: {message}")


def debugfs(image: Path, request: str, *, write: bool = False) -> str:
    argv = ["debugfs"] + (["-w"] if write else []) + ["-R", request, str(image)]
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    output = (result.stdout + result.stderr).strip()
    if result.returncode != 0:
        fail(f"debugfs 失败：{request}: {output}")
    return output


def has_member(image: Path, member: str) -> bool:
    return "Inode:" in debugfs(image, f"stat {member}")


def dump_member(image: Path, member: str, target: Path) -> bytes:
    debugfs(image, f"dump {member} {target}")
    if not target.is_file():
        fail(f"{image} 缺少成员 {member}")
    return target.read_bytes()


def read_prop_files(image: Path, workdir: Path) -> dict[str, str | None]:
    files: dict[str, str | None] = {}
    for index, member in enumerate(PROP_FILES):
        if not has_member(image, member):
            files[member] = None
            continue
        payload = dump_member(image, member, workdir / f"prop-{index}")
        files[member] = payload.decode("utf-8")
    return files


def assign(text: str, key: str, value: str) -> str:
    pattern = re.compile(rf"(?m)^{re.escape(key)}=.*$")
    replaced = pattern.sub(f"{key}={value}", text)
    if replaced != text:
        return replaced
    if text and not text.endswith("\n"):
        text += "\n"
    return f"{text}{key}={value}\n"


def parse_assignments(entries: list[str]) -> list[tuple[str, str]]:
    assignments: list[tuple[str, str]] = []
    for entry in entries:
        key, separator, value = entry.partition("=")
        if not separator or not KEY.match(key) or not value:
            fail(f"--set 须为 键=值：{entry!r}")
        if any(char in value for char in "\r\n\x00"):
            fail(f"--set 的值禁止包含换行或空字节：{entry!r}")
        assignments.append((key, value))
    return assignments


def inode_metadata(image: Path, member: str, workdir: Path) -> InodeMeta:
    output = debugfs(image, f"stat {member}")
    mode_match = re.search(r"Mode:\s+([0-7]+)", output)
    uid_match = re.search(r"User:\s+(\d+)", output)
    gid_match = re.search(r"Group:\s+(\d+)", output)
    if not mode_match or not uid_match or not gid_match:
        fail(f"无法解析 {member} 的属主与权限")
    selinux: bytes | None = None
    if "security.selinux" in debugfs(image, f"ea_list {member}"):
        xattr = workdir / "selinux.ea"
        debugfs(image, f"ea_get -f {xattr} {member} security.selinux")
        if xattr.is_file() and xattr.stat().st_size > 0:
            selinux = xattr.read_bytes()
    return InodeMeta(
        mode=int(mode_match.group(1), 8),
        uid=int(uid_match.group(1)),
        gid=int(gid_match.group(1)),
        selinux=selinux,
    )


def replace_member(
    image: Path,
    member: str,
    content: str,
    workdir: Path,
    index: int,
) -> None:
    meta = inode_metadata(image, member, workdir)
    payload = workdir / f"payload-{index}"
    payload.write_text(content, encoding="utf-8")
    mode = 0o100000 | meta.mode
    debugfs(image, f"rm {member}", write=True)
    debugfs(image, f"write {payload} {member}", write=True)
    debugfs(image, f"sif {member} mode 0{mode:o}", write=True)
    debugfs(image, f"sif {member} uid {meta.uid}", write=True)
    debugfs(image, f"sif {member} gid {meta.gid}", write=True)
    if meta.selinux is not None:
        xattr = workdir / f"selinux-{index}.ea"
        xattr.write_bytes(meta.selinux)
        debugfs(image, f"ea_set -f {xattr} {member} security.selinux", write=True)
    if not has_member(image, member):
        fail(f"写入后未找到 {member}")


def copy_image(source: Path, output: Path) -> None:
    output.parent.mkdir(parents=True, exist_ok=True)
    result = subprocess.run(
        ["cp", "--reflink=auto", "--sparse=always", str(source), str(output)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip()
        fail(f"复制镜像失败：{detail}")


def check_image(image: Path) -> None:
    result = subprocess.run(
        ["e2fsck", "-fn", str(image)],
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        detail = (result.stderr or result.stdout).strip().splitlines()
        fail(f"e2fsck 校验失败：{' '.join(detail[-5:])}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, type=Path, help="输入 ext4 system 镜像")
    parser.add_argument("--output", required=True, type=Path, help="输出镜像")
    parser.add_argument(
        "--set",
        dest="assignments",
        action="append",
        required=True,
        metavar="KEY=VALUE",
        help="要写入的属性，可重复",
    )
    args = parser.parse_args()
    if args.image.resolve() == args.output.resolve():
        fail("--output 禁止与 --image 指向同一文件")

    assignments = parse_assignments(args.assignments)
    with tempfile.TemporaryDirectory(prefix="android-system-prop.") as tmp:
        workdir = Path(tmp)
        files = read_prop_files(args.image, workdir)
        pending: dict[str, str] = {}
        updates: dict[str, dict[str, str]] = {}
        for key, value in assignments:
            owner = "/system/build.prop"
            for member in PROP_FILES:
                text = files[member]
                if text is not None and re.search(rf"(?m)^{re.escape(key)}=", text):
                    owner = member
            if files[owner] is None:
                fail(f"镜像缺少属性文件 {owner}")
            pending[owner] = assign(pending.get(owner, files[owner]), key, value)
            updates.setdefault(owner, {})[key] = value
        changed = {member: text for member, text in pending.items() if text != files[member]}

        copy_image(args.image, args.output)
        for index, (member, text) in enumerate(sorted(changed.items())):
            replace_member(args.output, member, text, workdir, index)
        check_image(args.output)
        for member in sorted(changed):
            for key, value in updates[member].items():
                print(f"{member}: {key}={value}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
