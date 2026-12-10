# SPDX-License-Identifier: GPL-3.0-or-later
"""用户命名空间沙箱：以假 root 身份在目标 rootfs 里执行命令。

uid 0 映射当前用户，其余 id 为 ``/etc/subuid``、``/etc/subgid`` 登记的区间；伪文件系统
由 ``sandbox.sh`` 挂载并卸载。
"""

from __future__ import annotations

import os
import pwd
from dataclasses import dataclass
from pathlib import Path

from . import command as command_mod
from . import place, toolchain
from .errors import GlovesError
from .ui import Ui

SCRIPT = Path(__file__).with_name("sandbox.sh")
# 沙箱需要的可执行文件由 toolchain 的清单维护，这里只引用名字，供测试与跳过判定使用
REQUIRED_TOOLS = toolchain.SANDBOX


@dataclass(frozen=True)
class IdRange:
    start: int
    count: int


@dataclass(frozen=True)
class Mapping:
    user: str
    uid: int
    gid: int
    subuid: IdRange
    subgid: IdRange

    def argv(self) -> list[str]:
        return [
            f"--map-users=0:{self.uid}:1",
            f"--map-users=1:{self.subuid.start}:{self.subuid.count}",
            f"--map-groups=0:{self.gid}:1",
            f"--map-groups=1:{self.subgid.start}:{self.subgid.count}",
        ]


def _subid(path: Path, user: str) -> IdRange:
    if not path.is_file():
        raise GlovesError(f"缺少 {path}，无法建立无特权沙箱；或改用有 root 权限的构建环境")
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, _, rest = line.partition(":")
        start, _, count = rest.partition(":")
        if name != user:
            continue
        try:
            return IdRange(int(start), int(count))
        except ValueError as exc:
            raise GlovesError(f"{path} 中 {user} 的映射区间格式错误: {line}") from exc
    raise GlovesError(f"{path} 未为 {user} 分配区间，执行 sudo usermod --add-subuids ... 后再试")


def mapping() -> Mapping:
    """当前用户的 id 与 subid 区间；区间截到 65535，0 号留给当前用户。"""
    entry = pwd.getpwuid(os.getuid())
    subuid = _subid(Path("/etc/subuid"), entry.pw_name)
    subgid = _subid(Path("/etc/subgid"), entry.pw_name)
    return Mapping(
        user=entry.pw_name,
        uid=os.getuid(),
        gid=os.getgid(),
        subuid=IdRange(subuid.start, min(subuid.count, 65535)),
        subgid=IdRange(subgid.start, min(subgid.count, 65535)),
    )


def preflight(ui: Ui | None = None) -> Mapping:
    toolchain.require(toolchain.named(REQUIRED_TOOLS), "沙箱")
    ids = mapping()
    if ui:
        ui.debug(
            f"沙箱映射 {ids.user}: uid 0→{ids.uid}，1..{ids.subuid.count}→{ids.subuid.start}.."
        )
    return ids


def clone_tree(source: Path, target: Path, ui: Ui | None = None, label: str | None = None) -> None:
    """在沙箱内复制目录，属性与模式原样保留。

    发行版 rootfs 里有 ``---s--x---`` 这类属主无读权限的文件，宿主身份复制会失败，
    命名空间内的 root 对映射范围内的文件持有 CAP_DAC_READ_SEARCH。
    """
    target.mkdir(parents=True, exist_ok=True)
    run(
        place.tree_argv(source, target),
        ui=ui,
        label=label or f"复制 {source.name}",
    )


def run(
    argv: list[str],
    *,
    rootfs: Path | None = None,
    mounts: bool = False,
    keyrings: Path | None = None,
    stdin_text: str | None = None,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    ui: Ui | None = None,
    label: str | None = None,
) -> str:
    """在沙箱内执行命令并返回标准输出。

    ``mounts`` 为真时要求给出 ``rootfs``，proc、dev、run、tmp 挂在该目录下，供 pacman
    的安装脚本与事务钩子使用。
    """
    if mounts and rootfs is None:
        raise GlovesError("沙箱挂载模式需要 rootfs")
    command = [
        "unshare",
        "--fork",
        "--pid",
        "--mount",
        "--propagation",
        "private",
        *mapping().argv(),
        "--setuid",
        "0",
        "--setgid",
        "0",
        "bash",
        str(SCRIPT),
    ]
    if not mounts:
        command.append("--no-mounts")
    if keyrings is not None:
        command += ["--keyrings", str(keyrings)]
    if mounts:
        command += ["--rootfs", str(rootfs)]
    command += list(argv)

    if ui:
        ui.debug(f"沙箱: {' '.join(command)}")
    # 走 command 的结算通道：沙箱里的 pacman、tree 复制、chroot 执行同样进阶段明细
    result = command_mod.execute(
        command,
        cwd=cwd,
        env={**os.environ, **(env or {})},
        stdin_text=stdin_text,
        label=label or f"沙箱 {Path(argv[0]).name}",
    )
    if not result.ok:
        detail = (result.stderr or result.stdout).strip()
        tail = "\n".join(detail.splitlines()[-12:])
        name = label or " ".join(argv[:2])
        raise GlovesError(f"沙箱内执行失败: {name}（退出码 {result.code}）\n{tail}")
    return result.stdout
