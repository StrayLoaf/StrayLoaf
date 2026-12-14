# SPDX-License-Identifier: GPL-3.0-or-later
"""沙箱：映射计算与真实执行。"""

from __future__ import annotations

import os
from pathlib import Path

import pytest
from support import sandbox_ready

from gloves import sandbox
from gloves.errors import GlovesError
from gloves.ui import Ui

UI = Ui(color="never", quiet=True)

READY, REASON = sandbox_ready()
pytestmark = pytest.mark.skipif(not READY, reason=REASON)


def test_映射覆盖_uid_0_与_subid_区间() -> None:
    ids = sandbox.mapping()
    assert ids.uid == os.getuid()
    assert ids.subuid.count > 0
    argv = ids.argv()
    assert f"--map-users=0:{ids.uid}:1" in argv
    assert f"--map-users=1:{ids.subuid.start}:{ids.subuid.count}" in argv


def test_沙箱内是_root(tmp_path: Path) -> None:
    output = sandbox.run(["/usr/bin/id", "-u"], mounts=False)
    assert output.strip() == "0"


def test_chown_落到宿主_subid(tmp_path: Path) -> None:
    ids = sandbox.mapping()
    target = tmp_path / "owned"
    sandbox.run(["/usr/bin/touch", str(target)], mounts=False)
    sandbox.run(["/usr/bin/chown", "977:977", str(target)], mounts=False)
    stat = os.stat(target)
    assert stat.st_uid == ids.subuid.start + 976
    assert stat.st_gid == ids.subgid.start + 976
    # 沙箱内查回的属主仍是 977，镜像打包依赖这一点
    seen = sandbox.run(["/usr/bin/stat", "-c", "%u:%g", str(target)], mounts=False)
    assert seen.strip() == "977:977"


def test_挂载模式提供_proc(tmp_path: Path) -> None:
    root = tmp_path / "root"
    root.mkdir()
    output = sandbox.run(["/usr/bin/ls", str(root / "proc")], rootfs=root, mounts=True)
    assert "self" in output.split()
    # 命名空间退出后应当已经卸载
    assert list((root / "proc").iterdir()) == []


def test_挂载模式缺少_rootfs_时终止() -> None:
    with pytest.raises(GlovesError, match="挂载模式需要 rootfs"):
        sandbox.run(["/usr/bin/id"], mounts=True)
