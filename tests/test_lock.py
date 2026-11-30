# SPDX-License-Identifier: GPL-3.0-or-later
"""构建锁与设备锁：flock 互斥、锁文件里的持有者信息、fetch 与 bake 共用构建锁。"""

from __future__ import annotations

import re
import threading
import time
from pathlib import Path

import pytest

from gloves.cli import main
from gloves.errors import LockError
from gloves.layout import Layout
from gloves.lock import build_lock, device_lock
from gloves.ui import Ui

RECIPE = """schema: 1
device: demo
system: mainline
hardware: {kernel_flavor: mainline, libc: glibc}
inputs:
  ingredient: {}
  pantry: []
"""


def make_layout(root: Path) -> Layout:
    (root / "recipe").mkdir()
    return Layout(root=root)


def make_recipe(root: Path) -> None:
    path = root / "recipe/demo/mainline/recipe.yaml"
    path.parent.mkdir(parents=True)
    path.write_text(RECIPE, encoding="utf-8")


def fetch(root: Path) -> int:
    return main(["-r", str(root), "--color", "never", "fetch", "demo/mainline"])


class RecordingUi(Ui):
    """把 warn 的输出收进列表，跨线程断言时不受 capsys 的影响。"""

    def __init__(self) -> None:
        super().__init__(color="never")
        self.messages: list[str] = []

    def warn(self, message: str) -> None:
        self.messages.append(message)


def recording_ui() -> tuple[Ui, list[str]]:
    ui = RecordingUi()
    return ui, ui.messages


def test_构建锁写入持有者(tmp_path: Path) -> None:
    layout = make_layout(tmp_path)
    with build_lock(layout):
        text = (layout.oven / ".kbuild.lock").read_text(encoding="utf-8")
    assert re.search(r"pid=\d+", text)
    assert "命令=" in text


def test_重复加设备锁时终止(tmp_path: Path) -> None:
    layout = make_layout(tmp_path)
    # 同一进程两次加设备锁：第二次进入时抛出，pytest.raises 捕获
    with (
        device_lock(layout),
        pytest.raises(LockError, match="设备锁被占用"),
        device_lock(layout),
    ):
        pass


def test_构建锁等待持有者释放(tmp_path: Path) -> None:
    layout = make_layout(tmp_path)
    ui, messages = recording_ui()
    acquired = threading.Event()
    done = threading.Event()

    def waiter() -> None:
        with build_lock(layout, ui):
            acquired.set()
        done.set()

    with build_lock(layout):
        thread = threading.Thread(target=waiter)
        thread.start()
        deadline = time.monotonic() + 5
        while not messages and time.monotonic() < deadline:
            time.sleep(0.01)
        assert messages and "构建锁被占用" in messages[0]
        assert not acquired.is_set(), "持有者尚未释放时拿到了构建锁"
    assert done.wait(5), "持有者释放后未能拿到构建锁"
    thread.join()
    assert acquired.is_set()


def test_两把锁互不影响(tmp_path: Path) -> None:
    layout = make_layout(tmp_path)
    with build_lock(layout), device_lock(layout):
        assert (layout.oven / ".kbuild.lock").is_file()
        assert (layout.run / "system-hold.lock").is_file()


def test_fetch_等待烘烤结束后继续(tmp_path: Path, capsys) -> None:
    layout = make_layout(tmp_path)
    make_recipe(tmp_path)
    codes: list[int] = []
    done = threading.Event()

    def task() -> None:
        codes.append(fetch(tmp_path))
        done.set()

    with build_lock(layout):
        thread = threading.Thread(target=task)
        thread.start()
        assert not done.wait(0.5), "烘烤持锁期间 fetch 完成了"
    assert done.wait(10), "烘烤释放后 fetch 未完成"
    thread.join()
    assert codes == [0]
    assert "构建锁被占用" in capsys.readouterr().err


def test_锁释放后_fetch_照常执行(tmp_path: Path) -> None:
    layout = make_layout(tmp_path)
    make_recipe(tmp_path)
    with build_lock(layout):
        pass
    assert fetch(tmp_path) == 0
